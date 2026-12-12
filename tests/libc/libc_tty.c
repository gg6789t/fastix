/*
 * libc_tty.c - end-to-end musl POSIX TTY/PTY & job-control test (Phase 6 Step 6A).
 * Exercises /dev/console, /dev/ptmx, /dev/pts/N, /dev/tty, termios canonical editing,
 * UTF-8 erase, OPOST/ONLCR/TAB3, all 4 VMIN/VTIME modes, ISIG, job control (SIGTTIN/
 * SIGTTOU/SIGWINCH/SIGHUP), EINTR on blocking reads, PTY reuse, and zero leaks.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int checks;
static int failed;

static void check(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failed++;
        fprintf(stderr, "FAIL: %s (errno=%d)\n", what, errno);
    }
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int open_pty_pair(int *mfd_out, int *sfd_out, char name[32])
{
    int mfd = posix_openpt(O_RDWR | O_NOCTTY);
    if (mfd < 0 || grantpt(mfd) != 0 || unlockpt(mfd) != 0) {
        return -1;
    }
    if (ptsname_r(mfd, name, 32) != 0) {
        close(mfd);
        return -1;
    }
    int sfd = open(name, O_RDWR | O_NOCTTY);
    if (sfd < 0) {
        close(mfd);
        return -1;
    }
    *mfd_out = mfd;
    *sfd_out = sfd;
    return 0;
}

static bool dir_contains(const char *path, const char *entry)
{
    DIR *d = opendir(path);
    if (d == NULL) {
        return false;
    }
    bool found = false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, entry) == 0) {
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

static void t_console(void)
{
    int cfd = open("/dev/console", O_RDWR | O_NOCTTY);
    struct termios tio;
    struct winsize ws;
    struct stat st1, st2;
    char tname[64];

    check(cfd >= 0, "open /dev/console");
    check(isatty(cfd) == 1, "isatty(/dev/console)");
    check(ttyname_r(cfd, tname, sizeof(tname)) == 0 && strcmp(tname, "/dev/console") == 0,
          "ttyname_r(/dev/console)");
    check(tcgetattr(cfd, &tio) == 0 && (tio.c_lflag & ICANON) != 0, "tcgetattr console");
    check(ioctl(cfd, TIOCGWINSZ, &ws) == 0 && ws.ws_col == 80 && ws.ws_row == 24,
          "TIOCGWINSZ console");
    check(stat("/dev/console", &st1) == 0 && fstat(cfd, &st2) == 0 && st1.st_dev == st2.st_dev &&
              st1.st_ino == st2.st_ino && S_ISCHR(st2.st_mode),
          "fstat matches stat /dev/console");
    check(lseek(cfd, 0, SEEK_CUR) == -1 && errno == ESPIPE, "lseek console ESPIPE");
    close(cfd);
    int vt = open("/dev/tty1", O_RDWR | O_NOCTTY);
    check(vt >= 0 && isatty(vt) && stat("/dev/tty1", &st1) == 0 && fstat(vt, &st2) == 0 &&
              st1.st_ino == st2.st_ino && st1.st_rdev == st2.st_rdev,
          "tty1 is an alias of console");
    if (vt >= 0) {
        close(vt);
    }
    vt = open("/dev/tty2", O_RDWR | O_NOCTTY);
    check(vt == -1 && errno == ENODEV, "serial-only boot has no second console");
    if (vt >= 0) {
        close(vt);
    }
}

static void t_pts_lifecycle(void)
{
    struct stat st1, st2;
    char tname[64];
    int mfd = posix_openpt(O_RDWR | O_NOCTTY);
    check(mfd >= 0, "posix_openpt");
    char pty_path[32] = { 0 };
    check(ptsname_r(mfd, pty_path, sizeof(pty_path)) == 0 && strncmp(pty_path, "/dev/pts/", 9) == 0,
          "ptsname_r");
    int lock = -1;
    check(ioctl(mfd, TIOCGPTLCK, &lock) == 0 && lock == 1, "pty starts locked");
    check(open(pty_path, O_RDWR | O_NOCTTY) == -1 && errno == EIO, "locked slave fails EIO");
    check(dir_contains("/dev/pts", pty_path + 9), "/dev/pts lists active pty");
    check(unlockpt(mfd) == 0 && ioctl(mfd, TIOCGPTLCK, &lock) == 0 && lock == 0, "unlockpt");

    int sfd = open(pty_path, O_RDWR | O_NOCTTY);
    check(sfd >= 0 && isatty(sfd) == 1, "open unlocked slave + isatty");
    check(ttyname_r(sfd, tname, sizeof(tname)) == 0 && strcmp(tname, pty_path) == 0,
          "ttyname_r slave");
    check(stat(pty_path, &st1) == 0 && fstat(sfd, &st2) == 0 && st1.st_dev == st2.st_dev &&
              st1.st_ino == st2.st_ino,
          "fstat matches stat slave");
    close(sfd);
    close(mfd);
}

static void t_canon_utf8_opost_flow(void)
{
    int mfd = -1, sfd = -1;
    char pty_path[32], buf[64];
    check(open_pty_pair(&mfd, &sfd, pty_path) == 0, "open pty for ldisc");

    const char *in1 = "he\x7fllo \x17world\n";
    check(write(mfd, in1, strlen(in1)) == (ssize_t)strlen(in1), "master write canon");
    int avail = 0;
    check(ioctl(sfd, FIONREAD, &avail) == 0 && avail == 6, "FIONREAD slave == 6");
    ssize_t n = read(sfd, buf, sizeof(buf));
    check(n == 6 && memcmp(buf, "world\n", 6) == 0, "canon VERASE + VWERASE");

    const char *utf8 = "a\xc3\xa9\x7f"
                       "b\n";
    check(write(mfd, utf8, strlen(utf8)) == (ssize_t)strlen(utf8), "master write utf8");
    n = read(sfd, buf, sizeof(buf));
    check(n == 3 && memcmp(buf, "ab\n", 3) == 0, "IUTF8 multi-byte erase");

    check(write(mfd, "hi\x04", 3) == 3, "write VEOF non-empty");
    n = read(sfd, buf, sizeof(buf));
    check(n == 2 && memcmp(buf, "hi", 2) == 0, "VEOF flushes partial");
    check(write(mfd, "\x04", 1) == 1 && read(sfd, buf, sizeof(buf)) == 0, "VEOF empty -> 0");

    fcntl(mfd, F_SETFL, O_NONBLOCK);
    (void)write(sfd, "\r", 1); /* reset column to 0 after earlier echo */
    while (read(mfd, buf, sizeof(buf)) > 0) {
    }
    struct termios tio;
    check(tcgetattr(sfd, &tio) == 0, "tcgetattr for OPOST");
    tio.c_oflag |= OPOST | ONLCR | TAB3;
    check(tcsetattr(sfd, TCSANOW, &tio) == 0 && tcflow(sfd, TCOOFF) == 0, "OPOST + TCOOFF");
    check(write(sfd, "x\ty\n", 4) == 4, "slave write tab+nl");
    check(read(mfd, buf, sizeof(buf)) == -1 && errno == EAGAIN, "TCOOFF pauses master read");
    check(tcflow(sfd, TCOON) == 0, "tcflow TCOON");
    n = read(mfd, buf, sizeof(buf));
    check(n == 11 && memcmp(buf, "x       y\r\n", 11) == 0, "OPOST ONLCR+TAB3 output");

    check(write(mfd, "discard\n", 8) == 8 && tcflush(sfd, TCIFLUSH) == 0, "TCIFLUSH");
    check(ioctl(sfd, FIONREAD, &avail) == 0 && avail == 0, "FIONREAD 0 after TCIFLUSH");
    close(sfd);
    close(mfd);
}

static void set_raw_vmin_vtime(int fd, cc_t vmin, cc_t vtime)
{
    struct termios tio;
    tcgetattr(fd, &tio);
    tio.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG);
    tio.c_cc[VMIN] = vmin;
    tio.c_cc[VTIME] = vtime;
    tcsetattr(fd, TCSANOW, &tio);
}

static void t_vmin_zero_and_pure_timer(int mfd, int sfd)
{
    char buf[32];
    set_raw_vmin_vtime(sfd, 0, 0);
    check(read(sfd, buf, sizeof(buf)) == 0, "VMIN=0 VTIME=0 empty -> 0");
    check(write(mfd, "xy", 2) == 2 && read(sfd, buf, sizeof(buf)) == 2 && memcmp(buf, "xy", 2) == 0,
          "VMIN=0 VTIME=0 non-empty");

    set_raw_vmin_vtime(sfd, 0, 2);
    uint64_t t0 = now_ms();
    ssize_t n = read(sfd, buf, sizeof(buf));
    uint64_t dt = now_ms() - t0;
    check(n == 0 && dt >= 140 && dt < 2000, "VMIN=0 VTIME=2 timed out to 0");
}

static void t_vmin_blocking_and_interbyte(int mfd, int sfd)
{
    char buf[32], c = 0;
    struct timespec ts = { 0, 30000000 };
    int syncp[2], st = 0;

    set_raw_vmin_vtime(sfd, 3, 0);
    check(pipe(syncp) == 0, "pipe for vmin=3");
    pid_t pid = fork();
    if (pid == 0) {
        close(syncp[0]);
        c = 'r';
        (void)write(syncp[1], &c, 1);
        ssize_t r = read(sfd, buf, sizeof(buf));
        _exit((r == 3 && memcmp(buf, "abc", 3) == 0) ? 0 : 1);
    }
    close(syncp[1]);
    check(read(syncp[0], &c, 1) == 1, "sync vmin=3");
    close(syncp[0]);
    nanosleep(&ts, NULL);
    check(write(mfd, "ab", 2) == 2, "write 2 of 3 bytes");
    nanosleep(&ts, NULL);
    check(waitpid(pid, &st, WNOHANG) == 0, "VMIN=3 still blocked at 2 bytes");
    check(write(mfd, "c", 1) == 1, "write 3rd byte");
    check(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "VMIN=3 woke with 3 bytes");

    set_raw_vmin_vtime(sfd, 4, 2);
    pid = fork();
    if (pid == 0) {
        uint64_t start = now_ms();
        ssize_t r = read(sfd, buf, sizeof(buf));
        uint64_t elapsed = now_ms() - start;
        _exit((r == 2 && memcmp(buf, "pq", 2) == 0 && elapsed >= 140) ? 0 : 1);
    }
    nanosleep(&ts, NULL);
    check(write(mfd, "pq", 2) == 2, "write 2 of 4 bytes for inter-byte VTIME");
    check(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "VMIN=4 VTIME=2 inter-byte timeout returned 2 bytes");
}

static volatile sig_atomic_t got_sigint;
static volatile sig_atomic_t got_sigquit;
static volatile sig_atomic_t got_sigwinch;
static volatile sig_atomic_t got_sighup;

static void sig_handler(int sig)
{
    if (sig == SIGINT) {
        got_sigint = 1;
    } else if (sig == SIGQUIT) {
        got_sigquit = 1;
    } else if (sig == SIGWINCH) {
        got_sigwinch = 1;
    } else if (sig == SIGHUP) {
        got_sighup = 1;
    }
}

static int test_bg_sigttin_sigttou(int sfd)
{
    struct termios tio;
    tcgetattr(sfd, &tio);
    tio.c_lflag |= TOSTOP;
    tcsetattr(sfd, TCSANOW, &tio);

    /* Background read -> SIGTTIN, then foreground write works. */
    pid_t gc = fork();
    if (gc == 0) {
        setpgid(0, 0);
        char b[8];
        if (read(sfd, b, sizeof(b)) >= 0) {
            _exit(20);
        }
        _exit(write(sfd, "ok", 2) == 2 ? 0 : 21);
    }
    setpgid(gc, gc);
    int gst = 0;
    if (waitpid(gc, &gst, WUNTRACED) != gc || !WIFSTOPPED(gst) || WSTOPSIG(gst) != SIGTTIN) {
        return 15;
    }
    if (tcsetpgrp(sfd, gc) != 0 || kill(-gc, SIGCONT) != 0) {
        return 16;
    }
    if (waitpid(gc, &gst, 0) != gc || !WIFEXITED(gst) || WEXITSTATUS(gst) != 0) {
        return 17;
    }
    if (tcsetpgrp(sfd, getpid()) != 0) {
        return 18;
    }

    /* Background write with TOSTOP -> SIGTTOU, then foreground write works. */
    gc = fork();
    if (gc == 0) {
        setpgid(0, 0);
        if (write(sfd, "bg", 2) >= 0) {
            _exit(22);
        }
        _exit(write(sfd, "fg", 2) == 2 ? 0 : 23);
    }
    setpgid(gc, gc);
    if (waitpid(gc, &gst, WUNTRACED) != gc || !WIFSTOPPED(gst) || WSTOPSIG(gst) != SIGTTOU) {
        return 24;
    }
    if (tcsetpgrp(sfd, gc) != 0 || kill(-gc, SIGCONT) != 0) {
        return 25;
    }
    if (waitpid(gc, &gst, 0) != gc || !WIFEXITED(gst) || WEXITSTATUS(gst) != 0) {
        return 26;
    }
    return tcsetpgrp(sfd, getpid()) == 0 ? 0 : 27;
}

static void install_job_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sig_handler;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
    sigaction(SIGWINCH, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

static void run_job_child(const char *pty_path, int mfd, int sync_wr, int cmd_rd)
{
    close(mfd);
    install_job_handlers();
    if (setsid() != getpid()) {
        _exit(10);
    }
    int sfd = open(pty_path, O_RDWR);
    if (sfd < 0) {
        _exit(11);
    }
    int ctty = open("/dev/tty", O_RDWR);
    if (ctty < 0 || tcgetpgrp(ctty) != getpid() || tcgetsid(ctty) != getpid()) {
        _exit(12);
    }
    close(ctty);

    char ch = '1', buf[16];
    (void)write(sync_wr, &ch, 1);
    ssize_t r = read(sfd, buf, sizeof(buf));
    if (!(r == -1 && errno == EINTR && got_sigint)) {
        _exit(13);
    }

    ch = '2';
    (void)write(sync_wr, &ch, 1);
    while (read(cmd_rd, &ch, 1) < 0 && errno == EINTR) {
    }
    struct winsize ws;
    if (!got_sigquit || !got_sigwinch || ioctl(sfd, TIOCGWINSZ, &ws) != 0 || ws.ws_row != 40 ||
        ws.ws_col != 120) {
        _exit(14);
    }

    int bgrc = test_bg_sigttin_sigttou(sfd);
    if (bgrc != 0) {
        _exit(bgrc);
    }

    ch = '4';
    (void)write(sync_wr, &ch, 1);
    r = read(sfd, buf, sizeof(buf));
    if (r < 0 && errno == EINTR) {
        r = read(sfd, buf, sizeof(buf));
    }
    if (!(r == 0 && got_sighup)) {
        _exit(19);
    }
    close(sfd);
    _exit(0);
}

static void t_isig_job_control_and_hangup(void)
{
    int mfd = posix_openpt(O_RDWR | O_NOCTTY);
    char pty_path[32] = { 0 };
    check(mfd >= 0 && unlockpt(mfd) == 0 && ptsname_r(mfd, pty_path, sizeof(pty_path)) == 0,
          "open pty for job control");
    int syncp[2], cmdp[2];
    check(pipe(syncp) == 0 && pipe(cmdp) == 0, "pipes for job control");

    pid_t pid = fork();
    if (pid == 0) {
        close(syncp[0]);
        close(cmdp[1]);
        run_job_child(pty_path, mfd, syncp[1], cmdp[0]);
    }
    close(syncp[1]);
    close(cmdp[0]);
    struct timespec nap = { 0, 30000000 };
    char ch = 0;
    check(read(syncp[0], &ch, 1) == 1 && ch == '1', "job child phase 1 ready");
    nanosleep(&nap, NULL);
    check(write(mfd, "\x03", 1) == 1, "send Ctrl-C (SIGINT)");
    check(read(syncp[0], &ch, 1) == 1 && ch == '2', "job child caught SIGINT+EINTR");

    check(write(mfd, "\x1c", 1) == 1, "send Ctrl-\\ (SIGQUIT)");
    nanosleep(&nap, NULL);
    check(write(mfd, "\x1a", 1) == 1, "send Ctrl-Z (SIGTSTP)");
    int st = 0;
    check(waitpid(pid, &st, WUNTRACED) == pid && WIFSTOPPED(st) && WSTOPSIG(st) == SIGTSTP,
          "Ctrl-Z stopped child with SIGTSTP");
    struct winsize ws = { .ws_row = 40, .ws_col = 120 };
    check(ioctl(mfd, TIOCSWINSZ, &ws) == 0 && kill(pid, SIGCONT) == 0, "TIOCSWINSZ + SIGCONT");
    ch = 'g';
    check(write(cmdp[1], &ch, 1) == 1, "unblock job child phase 2");

    check(read(syncp[0], &ch, 1) == 1 && ch == '4', "job child passed SIGWINCH/SIGTTIN/SIGTTOU");
    nanosleep(&nap, NULL);
    close(mfd);
    check(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "job child exited cleanly after SIGHUP+EOF");
    close(syncp[0]);
    close(cmdp[1]);
}

static void t_master_eio_and_reuse(void)
{
    int mfd = -1, sfd = -1;
    char pty_path[32], buf[16];
    check(open_pty_pair(&mfd, &sfd, pty_path) == 0, "open pty for slave close EIO");
    close(sfd);
    check(read(mfd, buf, sizeof(buf)) == -1 && errno == EIO, "master read EIO after slave close");
    close(mfd);

    int ok = 1;
    for (int i = 0; i < 50; i++) {
        int m = -1, s = -1;
        if (open_pty_pair(&m, &s, pty_path) != 0) {
            ok = 0;
            break;
        }
        close(s);
        close(m);
    }
    check(ok, "50 sequential PTY open/close cycles (slot reuse)");
}

int main(void)
{
    t_console();
    t_pts_lifecycle();
    t_canon_utf8_opost_flow();
    int mfd = -1, sfd = -1;
    char pty_path[32];
    check(open_pty_pair(&mfd, &sfd, pty_path) == 0, "open pty for vmin/vtime");
    if (mfd >= 0 && sfd >= 0) {
        t_vmin_zero_and_pure_timer(mfd, sfd);
        t_vmin_blocking_and_interbyte(mfd, sfd);
        close(sfd);
        close(mfd);
    }
    t_isig_job_control_and_hangup();
    t_master_eio_and_reuse();
    printf("libc_tty: %d checks, %d failed\n", checks, failed);
    return failed == 0 ? 0 : 1;
}
