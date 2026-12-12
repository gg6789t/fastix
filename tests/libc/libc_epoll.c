/*
 * libc_epoll.c - the hard cases of poll/epoll, part of the libc_poll test (Step 7C): no lost
 * edge-triggered event, no lost signal in ppoll, epoll_ctl waking a blocked epoll_wait, nested
 * epoll, reused FD numbers, more blocked callers than netd has waiter slots, and a process that
 * exits with every socket open.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "libc_poll.h"

#define SIGNAL_ROUNDS 200
#define BLOCKED_PROCS 40  /* netd has 32 waiter slots */
#define MANY_PAIRS    125 /* 250 sockets + 8 epolls: more objects than 256 */
#define MANY_EPOLLS   8

static volatile sig_atomic_t n_usr1;

static void on_usr1(int sig)
{
    (void)sig;
    n_usr1++;
}

static void sleep_us(long us)
{
    struct timespec ts = { us / 1000000, (us % 1000000) * 1000 };
    (void)nanosleep(&ts, NULL);
}

static int add(int ep, int fd, uint32_t events)
{
    struct epoll_event ev = { .events = events, .data.fd = fd };
    return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
}

/*
 * Data that arrives after the reader emptied the FD, but before it waits again, must be reported.
 * `wfd` feeds `rfd`; every message is `len` bytes.
 */
static void check_edge(int rfd, int wfd, size_t len, const char *what)
{
    uint64_t one = 1, in = 0;
    struct epoll_event out;
    int ep = epoll_create1(EPOLL_CLOEXEC);
    int ok = add(ep, rfd, EPOLLIN | EPOLLET) == 0 && epoll_wait(ep, &out, 1, 0) == 0;
    for (int i = 0; i < 5; i++) {
        ok &= write(wfd, &one, len) == (ssize_t)len;
        ok &= epoll_wait(ep, &out, 1, 500) == 1 && out.data.fd == rfd;
        ok &= epoll_wait(ep, &out, 1, 0) == 0; /* no new data: no second report */
        ok &= read(rfd, &in, len) == (ssize_t)len;
    }
    ok &= write(wfd, &one, len) == (ssize_t)len;
    ok &= epoll_wait(ep, &out, 1, 500) == 1;
    ok &= write(wfd, &one, len) == (ssize_t)len; /* more data while some is still unread */
    ok &= epoll_wait(ep, &out, 1, 500) == 1;
    check(ok, what);
    close(ep);
}

static int open_raw_pty(int *m, int *s)
{
    int unlock = 0, n = -1;
    char path[32];
    *m = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (*m < 0 || ioctl(*m, TIOCSPTLCK, &unlock) != 0 || ioctl(*m, TIOCGPTN, &n) != 0) {
        return -1;
    }
    snprintf(path, sizeof(path), "/dev/pts/%d", n);
    *s = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    struct termios tio;
    if (*s < 0 || tcgetattr(*s, &tio) != 0) {
        return -1;
    }
    cfmakeraw(&tio);
    return tcsetattr(*s, TCSANOW, &tio);
}

static void test_edges(void)
{
    int sp[2], pf[2], m = -1, s = -1;
    int efd = eventfd(0, EFD_NONBLOCK);
    check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sp) == 0 &&
              pipe2(pf, O_NONBLOCK) == 0 && efd >= 0 && open_raw_pty(&m, &s) == 0,
          "open edge FDs");
    check_edge(sp[1], sp[0], 1, "edge: socket");
    check_edge(pf[0], pf[1], 1, "edge: pipe");
    check_edge(efd, efd, 8, "edge: eventfd");
    check_edge(m, s, 1, "edge: PTY output");
    check_edge(s, m, 1, "edge: PTY input");
    int fds[] = { sp[0], sp[1], pf[0], pf[1], efd, m, s };
    for (size_t i = 0; i < sizeof(fds) / sizeof(fds[0]); i++) {
        close(fds[i]);
    }

    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    int ep = epoll_create1(0), ok = add(ep, tfd, EPOLLIN | EPOLLET) == 0;
    struct itimerspec its = { .it_interval = { 0, 5000000 }, .it_value = { 0, 5000000 } };
    ok &= timerfd_settime(tfd, 0, &its, NULL) == 0;
    for (int i = 0; i < 5; i++) { /* never read: each expiry is a new edge */
        struct epoll_event out;
        ok &= epoll_wait(ep, &out, 1, 500) == 1;
    }
    check(ok, "edge: timerfd");
    close(ep);
    close(tfd);
}

/*
 * The classic ppoll() use: SIGUSR1 is blocked except inside the call. Whenever the child sends it,
 * the call must end with EINTR. A signal lost in between leaves ppoll() waiting 3 s.
 */
static void test_signal_race(void)
{
    sigset_t blk, orig, open_mask;
    struct sigaction sa = { .sa_handler = on_usr1 };
    sigaction(SIGUSR1, &sa, NULL);
    sigemptyset(&blk);
    sigaddset(&blk, SIGUSR1);
    sigprocmask(SIG_BLOCK, &blk, &orig);
    sigemptyset(&open_mask);
    int go[2], ep = epoll_create1(0), good = 0;
    check(pipe(go) == 0, "signal race pipe");
    n_usr1 = 0;
    pid_t pid = fork();
    if (pid == 0) {
        char c;
        for (int i = 0; read(go[0], &c, 1) == 1; i++) {
            for (volatile int spin = 0; spin < (i * 37) % 4000; spin++) {
            }
            kill(getppid(), SIGUSR1);
            if (i == SIGNAL_ROUNDS - 1) {
                break;
            }
        }
        _exit(0);
    }
    for (int i = 0; i < SIGNAL_ROUNDS; i++) {
        struct timespec ts = { 3, 0 };
        struct epoll_event out;
        (void)write(go[1], "g", 1);
        for (volatile int spin = 0; spin < (i * 53) % 4000; spin++) {
        }
        int r = i % 3 == 0   ? ppoll(NULL, 0, &ts, &open_mask)
                : i % 3 == 1 ? pselect(0, NULL, NULL, NULL, &ts, &open_mask)
                             : epoll_pwait(ep, &out, 1, 3000, &open_mask);
        good += r == -1 && errno == EINTR && n_usr1 == i + 1;
    }
    check(good == SIGNAL_ROUNDS, "no signal lost by ppoll/pselect/epoll_pwait");
    sigset_t now;
    sigprocmask(SIG_SETMASK, &orig, &now);
    check(sigismember(&now, SIGUSR1) == 1, "old signal mask restored");
    check(waitpid(pid, NULL, 0) == pid, "signal race child");
    close(go[0]);
    close(go[1]);
    close(ep);
}

static void test_pause_and_long_timeout(void)
{
    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid == 0) {
        sleep_us(50000);
        kill(parent, SIGUSR1);
        _exit(0);
    }
    check(pause() == -1 && errno == EINTR, "pause ends with EINTR");
    check(waitpid(pid, NULL, 0) == pid, "pause child");

    int pf[2];
    check(pipe(pf) == 0, "long timeout pipe");
    pid = fork();
    if (pid == 0) {
        sleep_us(20000);
        _exit(write(pf[1], "x", 1) == 1 ? 0 : 1);
    }
    struct pollfd p = { .fd = pf[0], .events = POLLIN };
    struct timespec huge = { LONG_MAX, 0 };
    check(ppoll(&p, 1, &huge, NULL) == 1, "huge timeout does not overflow to a short one");
    check(waitpid(pid, NULL, 0) == pid, "long timeout child");
    close(pf[0]);
    close(pf[1]);
}

struct ctl_job {
    int ep;
    int fd;
};

static void *ctl_thread(void *arg)
{
    const struct ctl_job *j = arg;
    sleep_us(30000);
    return (void *)(intptr_t)add(j->ep, j->fd, EPOLLIN);
}

/* Adding a ready FD must wake a thread already blocked in epoll_wait on the same epoll. */
static void test_ctl_wakes_waiter(void)
{
    struct ctl_job j = { .ep = epoll_create1(0), .fd = eventfd(1, EFD_NONBLOCK) };
    pthread_t t;
    void *rc = (void *)1;
    struct epoll_event out;
    check(pthread_create(&t, NULL, ctl_thread, &j) == 0, "ctl thread");
    check(epoll_wait(j.ep, &out, 1, 3000) == 1, "epoll_ctl wakes a blocked epoll_wait");
    check(pthread_join(t, &rc) == 0 && rc == NULL, "ctl thread result");
    close(j.ep);
    close(j.fd);
}

static void test_nested_and_reuse(void)
{
    int outer = epoll_create1(0), inner = epoll_create1(0), efd = eventfd(0, EFD_NONBLOCK);
    struct epoll_event out;
    uint64_t one = 1;
    check(add(inner, efd, EPOLLIN) == 0 && add(outer, inner, EPOLLIN) == 0, "nested epoll add");
    check(add(inner, outer, EPOLLIN) == -1 && errno == ELOOP, "epoll loop refused");
    check(epoll_wait(outer, &out, 1, 0) == 0, "nested epoll idle");
    check(write(efd, &one, 8) == 8, "nested trigger");
    struct pollfd p = { .fd = inner, .events = POLLIN };
    check(poll(&p, 1, 500) == 1 && p.revents == POLLIN, "poll on an epoll FD");
    check(epoll_wait(outer, &out, 1, 500) == 1 && out.data.fd == inner, "nested epoll ready");

    close(efd);
    int again = eventfd(1, EFD_NONBLOCK);
    check(again == efd, "FD number reused");
    check(add(inner, again, EPOLLIN) == 0, "add after close of the same FD number");
    check(epoll_wait(inner, &out, 1, 0) == 1, "reused FD reports");
    close(again);
    close(inner);
    close(outer);
}

/* poll() says a pipe is writable only if a PIPE_BUF write would not block. */
static void test_pipe_pollout(void)
{
    static char buf[PIPE_BUF];
    int pf[2];
    check(pipe2(pf, O_NONBLOCK) == 0, "pollout pipe");
    while (write(pf[1], buf, sizeof(buf)) > 0) {
    }
    struct pollfd p = { .fd = pf[1], .events = POLLOUT };
    check(read(pf[0], buf, 100) == 100 && poll(&p, 1, 0) == 0, "100 free bytes: not writable");
    check(read(pf[0], buf, sizeof(buf)) == (ssize_t)sizeof(buf) && poll(&p, 1, 0) == 1 &&
              write(pf[1], buf, sizeof(buf)) == (ssize_t)sizeof(buf),
          "PIPE_BUF free: writable");
    close(pf[0]);
    close(pf[1]);
}

/* More processes blocked in poll() than netd has waiter slots: none may return early. */
static void test_many_blocked(void)
{
    int pf[2], good = 0;
    pid_t pid[BLOCKED_PROCS];
    check(pipe(pf) == 0, "blocked pipe");
    for (int i = 0; i < BLOCKED_PROCS; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            close(pf[1]);
            struct pollfd p = { .fd = pf[0], .events = POLLIN };
            _exit(poll(&p, 1, -1) == 1 && (p.revents & POLLHUP) != 0 ? 0 : 1);
        }
    }
    sleep_us(100000);
    int early = waitpid(-1, NULL, WNOHANG) != 0;
    close(pf[1]);
    for (int i = 0; i < BLOCKED_PROCS; i++) {
        int st = 1;
        good += pid[i] > 0 && waitpid(pid[i], &st, 0) == pid[i] && st == 0;
    }
    check(!early && good == BLOCKED_PROCS, "40 blocked poll() callers all wait, then all wake");
    close(pf[0]);
}

/* Opens nearly every socket netd has. Returns 1 if all opened; the caller's exit closes them. */
static int open_many(void)
{
    int sp[2], ok = 1;
    for (int i = 0; i < MANY_PAIRS; i++) {
        ok &= socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0;
    }
    for (int i = 0; i < MANY_EPOLLS; i++) {
        ok &= epoll_create1(0) >= 0;
    }
    return ok;
}

static void test_exit_with_all_open(void)
{
    int good = 0;
    for (int i = 0; i < 3; i++) {
        int st = 1;
        pid_t pid = fork();
        if (pid == 0) {
            _exit(open_many() ? 0 : 1);
        }
        good += waitpid(pid, &st, 0) == pid && st == 0;
    }
    check(good == 3, "exit with 250 sockets and 8 epolls open frees all of them");
}

void run_epoll_tests(void)
{
    /* First, because it makes netd touch all its socket memory, which then stays: the many-process
     * peak below must come on top of that in the first run too, or the second run's higher peak
     * (one more page of procd's VM records, kept for reuse) would look like a leak. */
    test_exit_with_all_open();
    test_edges();
    test_signal_race();
    test_pause_and_long_timeout();
    test_ctl_wakes_waiter();
    test_nested_and_reuse();
    test_pipe_pollout();
    test_many_blocked();
}
