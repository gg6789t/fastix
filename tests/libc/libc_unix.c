/*
 * libc_unix.c - real musl end-to-end test for Phase 7 Step 7B (netd + AF_UNIX + SCM_RIGHTS +
 * SCM_CREDENTIALS + SO_PEERCRED + SO_RCVTIMEO + cycle GC). Runs under QEMU inside /bin/vmtest.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks, failed;
static volatile sig_atomic_t got_sigpipe;

static void check(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failed++;
        printf("FAIL: %s (errno=%d)\n", what, errno);
    }
}

static void on_sigpipe(int sig)
{
    (void)sig;
    got_sigpipe = 1;
}

static void check_stream_server_meta(int srv, const char *path)
{
    struct stat st;
    check(stat(path, &st) == 0 && S_ISSOCK(st.st_mode), "stat S_ISSOCK");
    check(open(path, O_RDWR) < 0 && errno == ENXIO, "open sock ENXIO");
    check(fstat(srv, &st) == 0 && S_ISSOCK(st.st_mode), "fstat S_ISSOCK");
    struct statfs sfs;
    check(fstatfs(srv, &sfs) == 0 && sfs.f_type == 0x534F434BULL, "fstatfs SOCKFS_MAGIC");
    char linkbuf[64] = { 0 }, fdpath[32];
    snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", srv);
    ssize_t rl = readlink(fdpath, linkbuf, sizeof(linkbuf) - 1);
    check(rl > 0 && strncmp(linkbuf, "socket:[", 8) == 0, "proc fd socket link");
}

static void check_stream_accepted(int acc, pid_t pid, const char *path)
{
    struct ucred uc = { 0 };
    socklen_t ucl = sizeof(uc);
    check(getsockopt(acc, SOL_SOCKET, SO_PEERCRED, &uc, &ucl) == 0 && uc.pid == pid &&
              uc.uid == geteuid(),
          "SO_PEERCRED");
    struct sockaddr_un gn = { 0 };
    socklen_t gnl = sizeof(gn);
    check(getsockname(acc, (struct sockaddr *)&gn, &gnl) == 0 && strcmp(gn.sun_path, path) == 0,
          "getsockname");
    char b1[3] = { 0 }, b2[8] = { 0 };
    check(recv(acc, b1, 3, MSG_PEEK) == 3 && memcmp(b1, "hel", 3) == 0, "MSG_PEEK");
    int avail = 0;
    check(ioctl(acc, FIONREAD, &avail) == 0 && avail >= 3, "FIONREAD");
    struct iovec riov[2] = { { b1, 3 }, { b2, 3 } };
    check(readv(acc, riov, 2) == 6 && memcmp(b1, "hel", 3) == 0 && memcmp(b2, "lo!", 3) == 0,
          "readv stream");
    check(read(acc, b2, sizeof(b2)) == 0, "stream EOF after peer SHUT_WR");
    check(write(acc, "ok", 2) == 2, "stream write reply");
    int status = 0;
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "stream child exit");
    got_sigpipe = 0;
    signal(SIGPIPE, on_sigpipe);
    check(send(acc, "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE && got_sigpipe == 0,
          "MSG_NOSIGNAL suppresses SIGPIPE");
    check(write(acc, "x", 1) == -1 && errno == EPIPE && got_sigpipe == 1, "write EPIPE + SIGPIPE");
    signal(SIGPIPE, SIG_DFL);
}

static void test_stream_cross_proc(void)
{
    const char *path = "/tmp/fastix_unix_stream.sock";
    unlink(path);
    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    check(srv >= 0, "stream socket");
    struct sockaddr_un sa = { 0 };
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, path);
    check(bind(srv, (struct sockaddr *)&sa, sizeof(sa)) == 0, "stream bind");
    check_stream_server_meta(srv, path);
    check(listen(srv, 4) == 0, "stream listen");

    pid_t pid = fork();
    if (pid == 0) {
        int c = socket(AF_UNIX, SOCK_STREAM, 0);
        if (c < 0 || connect(c, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
            _exit(2);
        }
        struct iovec iov[2] = { { "hel", 3 }, { "lo!", 3 } };
        if (writev(c, iov, 2) != 6) {
            _exit(3);
        }
        shutdown(c, SHUT_WR);
        char reply[16] = { 0 };
        ssize_t n = read(c, reply, sizeof(reply));
        close(c);
        _exit(n == 2 && memcmp(reply, "ok", 2) == 0 ? 0 : 4);
    }
    int acc = accept(srv, NULL, NULL);
    check(acc >= 0, "stream accept");
    check_stream_accepted(acc, pid, path);
    close(acc);
    close(srv);
    unlink(path);
}

static void test_seqpacket_and_timeo(void)
{
    char buf[16] = { 0 };
    int sp[2] = { -1, -1 };
    check(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sp) == 0, "seqpacket socketpair");
    check(send(sp[0], "first", 5, 0) == 5 && send(sp[0], "second", 6, 0) == 6, "seqpacket send");
    struct iovec siov = { buf, sizeof(buf) };
    struct msghdr smsg = { .msg_iov = &siov, .msg_iovlen = 1 };
    check(recvmsg(sp[1], &smsg, 0) == 5 && memcmp(buf, "first", 5) == 0 &&
              (smsg.msg_flags & MSG_EOR) != 0,
          "seqpacket msg1");
    check(recvmsg(sp[1], &smsg, 0) == 6 && memcmp(buf, "second", 6) == 0, "seqpacket msg2");
    struct timeval tv = { .tv_sec = 0, .tv_usec = 50000 };
    check(setsockopt(sp[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0, "SO_RCVTIMEO");
    check(recv(sp[1], buf, sizeof(buf), 0) == -1 && (errno == EAGAIN || errno == EWOULDBLOCK),
          "SO_RCVTIMEO expires");
    close(sp[0]);
    close(sp[1]);
}

static void test_dgram_and_seqpacket(void)
{
    int s1 = socket(AF_UNIX, SOCK_DGRAM, 0);
    int s2 = socket(AF_UNIX, SOCK_DGRAM, 0);
    check(s1 >= 0 && s2 >= 0, "dgram sockets");
    int on = 1;
    check(setsockopt(s1, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) == 0, "SO_PASSCRED");
    struct sockaddr_un a1 = { 0 }, a2 = { 0 };
    a1.sun_family = AF_UNIX;
    a1.sun_path[0] = '\0';
    memcpy(a1.sun_path + 1, "fx-dg-1", 7);
    a2.sun_family = AF_UNIX;
    a2.sun_path[0] = '\0';
    memcpy(a2.sun_path + 1, "fx-dg-2", 7);
    socklen_t al = (socklen_t)(2u + 8u);
    check(bind(s1, (struct sockaddr *)&a1, al) == 0, "abstract bind s1");
    check(bind(s2, (struct sockaddr *)&a2, al) == 0, "abstract bind s2");
    check(sendto(s2, "dgram-msg", 9, 0, (struct sockaddr *)&a1, al) == 9, "dgram sendto");

    char buf[16] = { 0 };
    struct sockaddr_un from = { 0 };
    union {
        char buf[CMSG_SPACE(sizeof(struct ucred))];
        struct cmsghdr align;
    } cmsg_u;
    struct iovec iov = { buf, 5 };
    struct msghdr msg = { .msg_name = &from,
                          .msg_namelen = sizeof(from),
                          .msg_iov = &iov,
                          .msg_iovlen = 1,
                          .msg_control = cmsg_u.buf,
                          .msg_controllen = sizeof(cmsg_u.buf) };
    ssize_t n = recvmsg(s1, &msg, 0);
    check(n == 5 && memcmp(buf, "dgram", 5) == 0 && (msg.msg_flags & MSG_TRUNC) != 0,
          "dgram recvmsg trunc");
    check(msg.msg_namelen == al && from.sun_path[0] == '\0' &&
              memcmp(from.sun_path + 1, "fx-dg-2", 7) == 0,
          "dgram from addr");
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    struct ucred uc = { 0 };
    if (cm != NULL && cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_CREDENTIALS) {
        memcpy(&uc, CMSG_DATA(cm), sizeof(uc));
    }
    check(uc.pid == getpid() && uc.uid == geteuid(), "SCM_CREDENTIALS");
    close(s1);
    close(s2);
    test_seqpacket_and_timeo();
}

static int send_fd(int sock, int fd)
{
    char tag = 'F';
    struct iovec iov = { &tag, 1 };
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } u;
    memset(&u, 0, sizeof(u));
    struct msghdr msg = {
        .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf)
    };
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &fd, sizeof(int));
    return sendmsg(sock, &msg, 0) == 1 ? 0 : -1;
}

static int recv_fd(int sock, int flags)
{
    char tag = 0;
    struct iovec iov = { &tag, 1 };
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } u;
    struct msghdr msg = {
        .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf)
    };
    if (recvmsg(sock, &msg, flags) != 1 || tag != 'F') {
        return -1;
    }
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    if (cm == NULL || cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) {
        return -1;
    }
    int fd = -1;
    memcpy(&fd, CMSG_DATA(cm), sizeof(int));
    return fd;
}

static void test_scm_rights_and_cycle_gc(void)
{
    const char *fpath = "/tmp/fastix_scm_file";
    int sp[2], pfd[2];
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "scm socketpair");
    check(pipe(pfd) == 0, "scm pipe");
    int f = open(fpath, O_CREAT | O_RDWR | O_TRUNC, 0600);
    check(f >= 0 && write(f, "fastix-scm-offset", 17) == 17 && lseek(f, 7, SEEK_SET) == 7,
          "scm file prep");
    pid_t pid = fork();
    if (pid == 0) {
        close(sp[0]);
        close(f);
        close(pfd[0]);
        close(pfd[1]);
        int rf = recv_fd(sp[1], MSG_CMSG_CLOEXEC);
        int rp = recv_fd(sp[1], 0);
        char buf[16] = { 0 };
        int ok = rf >= 0 && rp >= 0 && (fcntl(rf, F_GETFD) & FD_CLOEXEC) != 0 &&
                 read(rf, buf, sizeof(buf)) == 10 && memcmp(buf, "scm-offset", 10) == 0 &&
                 write(rp, "pipe-ok", 7) == 7;
        if (rf >= 0) {
            close(rf);
        }
        if (rp >= 0) {
            close(rp);
        }
        close(sp[1]);
        _exit(ok ? 0 : 5);
    }
    close(sp[1]);
    check(send_fd(sp[0], f) == 0, "send_fd file");
    close(f);
    check(send_fd(sp[0], pfd[1]) == 0, "send_fd pipe");
    close(pfd[1]);
    char pbuf[16] = { 0 };
    check(read(pfd[0], pbuf, sizeof(pbuf)) == 7 && memcmp(pbuf, "pipe-ok", 7) == 0,
          "pipe passed via SCM_RIGHTS");
    close(pfd[0]);
    close(sp[0]);
    int st = 0;
    check(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0, "scm child exit");
    unlink(fpath);

    /* 2-socket mutual SCM_RIGHTS cycle: netd GC must reclaim both after close. */
    int cyc[2];
    check(socketpair(AF_UNIX, SOCK_DGRAM, 0, cyc) == 0, "cycle socketpair");
    check(send_fd(cyc[0], cyc[1]) == 0 && send_fd(cyc[1], cyc[0]) == 0, "cycle send_fd both");
    close(cyc[0]);
    close(cyc[1]);
}

int main(void)
{
    test_stream_cross_proc();
    test_dgram_and_seqpacket();
    test_scm_rights_and_cycle_gc();
    printf("libc_unix: %d checks, %d failed\n", checks, failed);
    return failed == 0 ? 0 : 1;
}
