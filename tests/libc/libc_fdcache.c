/*
 * libc_fdcache.c - Phase 5E musl test: FD-owner cache in libfastix_sys.
 * Runs >2,700 pipe/eventfd read/write/readv/writev calls (direct to procd, 0 vfsd detours),
 * dup/dup2/dup3/F_DUPFD, fork inheritance, vfork stale-hint self-healing in both directions
 * (exercising syscall_cp.s .Lstale_fd and vec_rw), and pthread_cancel on a cached pipe FD.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks, failures;

static void check(int ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL %s (errno %d)\n", what, errno);
    }
}

static void test_pipe_direct(void)
{
    int p[2] = { -1, -1 };
    check(pipe2(p, 0) == 0, "pipe2");
    if (p[0] < 0) {
        return;
    }
    int ok = 1;
    for (int i = 0; i < 1000; i++) {
        uint32_t w = (uint32_t)(0x12340000u + (uint32_t)i), r = 0;
        ok &= write(p[1], &w, sizeof(w)) == (ssize_t)sizeof(w) &&
              read(p[0], &r, sizeof(r)) == (ssize_t)sizeof(r) && r == w;
    }
    check(ok, "1000 pipe write+read round-trips");
    int vok = 1;
    for (int i = 0; i < 250; i++) {
        char a = (char)('A' + (i % 26)), b = (char)('a' + (i % 26));
        char ra = 0, rb = 0;
        struct iovec wv[2] = { { &a, 1 }, { &b, 1 } };
        struct iovec rv[2] = { { &ra, 1 }, { &rb, 1 } };
        vok &= writev(p[1], wv, 2) == 2 && readv(p[0], rv, 2) == 2 && ra == a && rb == b;
    }
    check(vok, "250 pipe writev+readv round-trips");
    int d1 = dup(p[1]), d2 = fcntl(p[0], F_DUPFD_CLOEXEC, 20), d3 = dup3(p[1], 25, O_CLOEXEC);
    int dok = d1 >= 0 && d2 >= 20 && d3 == 25;
    for (int i = 0; dok && i < 100; i++) {
        uint8_t x = (uint8_t)i, y = 0;
        int wfd = (i & 1) ? d1 : d3;
        dok &= write(wfd, &x, 1) == 1 && read(d2, &y, 1) == 1 && y == x;
    }
    check(dok, "dup/dup3/F_DUPFD propagate cached owner");
    close(d1);
    close(d2);
    close(d3);
    close(p[0]);
    close(p[1]);
}

static void test_eventfd_direct(void)
{
    int efd = eventfd(0, EFD_CLOEXEC);
    check(efd >= 0, "eventfd");
    if (efd < 0) {
        return;
    }
    int ok = 1;
    for (uint64_t i = 1; i <= 200; i++) {
        uint64_t v = 0;
        ok &= write(efd, &i, sizeof(i)) == (ssize_t)sizeof(i) &&
              read(efd, &v, sizeof(v)) == (ssize_t)sizeof(v) && v == i;
    }
    check(ok, "200 eventfd write+read round-trips");
    close(efd);
}

static void test_fd_reuse_both_directions(void)
{
    int p[2] = { -1, -1 };
    check(pipe(p) == 0, "reuse pipe");
    int rfd = p[0];
    close(rfd);
    int ffd = open("/tmp/fdc_reuse", O_CREAT | O_RDWR | O_TRUNC, 0644);
    check(ffd == rfd, "open reuses closed pipe fd");
    char buf[8] = { 0 };
    check(write(ffd, "abc", 3) == 3 && lseek(ffd, 0, SEEK_SET) == 0 && read(ffd, buf, 3) == 3 &&
              memcmp(buf, "abc", 3) == 0,
          "reused fd reads/writes file");
    int p2[2] = { -1, -1 };
    check(pipe(p2) == 0 && dup2(p2[1], ffd) == ffd, "dup2 pipe over file fd");
    check(write(ffd, "XYZ", 3) == 3 && read(p2[0], buf, 3) == 3 && memcmp(buf, "XYZ", 3) == 0,
          "overwritten fd routes to pipe");
    close(ffd);
    close(p[1]);
    close(p2[0]);
    close(p2[1]);
    unlink("/tmp/fdc_reuse");
}

static int vfork_dup(int src, int dst)
{
    pid_t pid = vfork();
    if (pid == 0) {
        (void)dup2(src, dst);
        _exit(0);
    }
    int st = 0;
    return pid > 0 && waitpid(pid, &st, 0) == pid;
}

static void test_vfork_stale_self_heal(void)
{
    int f = open("/tmp/fdc_vf", O_CREAT | O_RDWR | O_TRUNC, 0644);
    int p[2] = { -1, -1 };
    check(f >= 0 && write(f, "file-ok", 7) == 7 && pipe(p) == 0, "vfork stale setup");
    if (f < 0 || p[0] < 0) {
        return;
    }
    char buf[8] = { 0 };
    /* Direction 1: vfork child poisons fd_owners[f] = PROCD while parent's f is still a file. */
    check(vfork_dup(p[0], f) && lseek(f, 0, SEEK_SET) == 0 && read(f, buf, 7) == 7 &&
              memcmp(buf, "file-ok", 7) == 0,
          "vfork stale PROCD->VFSD read heals");
    memset(buf, 0, sizeof(buf));
    struct iovec iv = { buf, 7 };
    check(vfork_dup(p[0], f) && lseek(f, 0, SEEK_SET) == 0 && readv(f, &iv, 1) == 7 &&
              memcmp(buf, "file-ok", 7) == 0,
          "vfork stale PROCD->VFSD readv heals");
    /* Direction 2: vfork child poisons fd_owners[p[0]] = VFSD while parent's p[0] is a pipe. */
    memset(buf, 0, sizeof(buf));
    check(write(p[1], "pipe-ok", 7) == 7 && vfork_dup(f, p[0]) && read(p[0], buf, 7) == 7 &&
              memcmp(buf, "pipe-ok", 7) == 0,
          "vfork stale VFSD->PROCD read heals");
    /* Direction 3: vfork child poisons closed fd 40 as PROCD; parent must get EBADF. */
    errno = 0;
    check(vfork_dup(p[0], 40) && read(40, buf, 1) == -1 && errno == EBADF,
          "vfork stale PROCD->closed EBADF");
    close(f);
    close(p[0]);
    close(p[1]);
    unlink("/tmp/fdc_vf");
}

static void test_fork_warm_cache(void)
{
    int p[2] = { -1, -1 };
    check(pipe(p) == 0, "fork pipe");
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        for (int i = 0; i < 100; i++) {
            uint8_t b = (uint8_t)i;
            if (write(p[1], &b, 1) != 1) {
                _exit(1);
            }
        }
        close(p[1]);
        _exit(0);
    }
    close(p[1]);
    int ok = pid > 0;
    for (int i = 0; ok && i < 100; i++) {
        uint8_t b = 0;
        ok &= read(p[0], &b, 1) == 1 && b == (uint8_t)i;
    }
    int st = 0;
    check(ok && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "fork inherits warm pipe cache");
    close(p[0]);
}

static void *cancel_reader(void *arg)
{
    int fd = *(int *)arg;
    char c = 0;
    (void)read(fd, &c, 1); /* blocks directly in procd inside [__cp_begin, __cp_end) */
    return NULL;
}

static void test_cancel_cached_pipe(void)
{
    int p[2] = { -1, -1 };
    pthread_t th = 0;
    int started = pipe(p) == 0 && pthread_create(&th, NULL, cancel_reader, &p[0]) == 0;
    check(started, "cancel cached pipe setup");
    if (!started) {
        return;
    }
    struct timespec ts = { 0, 5000000 };
    nanosleep(&ts, NULL);
    void *res = NULL;
    check(pthread_cancel(th) == 0 && pthread_join(th, &res) == 0 && res == PTHREAD_CANCELED,
          "pthread_cancel on cached procd pipe");
    close(p[0]);
    close(p[1]);
}

struct race_ctx {
    int target, p_rd, f_fd;
    _Atomic int stop;
    _Atomic int bad;
};

static void *race_reader(void *arg)
{
    struct race_ctx *rc = arg;
    while (!atomic_load(&rc->stop)) {
        char ch = 0;
        errno = 0;
        ssize_t n = read(rc->target, &ch, 1);
        if (n < 0 && errno != EAGAIN) {
            atomic_store(&rc->bad, errno);
            break;
        }
    }
    return NULL;
}

static void test_mt_fd_reuse_race(void)
{
    int p[2] = { -1, -1 };
    int f = open("/tmp/fdc_race", O_CREAT | O_RDWR | O_TRUNC, 0644);
    check(f >= 0 && write(f, "R", 1) == 1 && pipe2(p, O_NONBLOCK) == 0, "mt race setup");
    if (f < 0 || p[0] < 0) {
        return;
    }
    int tgt = dup(f);
    struct race_ctx rc = { .target = tgt, .p_rd = p[0], .f_fd = f };
    pthread_t th = 0;
    int started = tgt >= 0 && pthread_create(&th, NULL, race_reader, &rc) == 0;
    for (int i = 0; started && i < 100; i++) {
        (void)dup2((i & 1) ? rc.p_rd : rc.f_fd, rc.target);
        sched_yield();
    }
    atomic_store(&rc.stop, 1);
    if (started) {
        (void)pthread_join(th, NULL);
    }
    check(started && atomic_load(&rc.bad) == 0, "MT dup2 pipe<->file race never leaks ESTALEFD");
    close(tgt);
    close(f);
    close(p[0]);
    close(p[1]);
    unlink("/tmp/fdc_race");
}

int main(void)
{
    test_pipe_direct();
    test_eventfd_direct();
    test_fd_reuse_both_directions();
    test_vfork_stale_self_heal();
    test_fork_warm_cache();
    test_cancel_cached_pipe();
    test_mt_fd_reuse_race();
    printf("libc_fdcache: %d checks, %d failed\n", checks, failures);
    return failures;
}
