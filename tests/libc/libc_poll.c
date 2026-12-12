/*
 * libc_poll.c - real musl end-to-end test for Phase 7 Step 7C:
 * poll, ppoll (sigmask + EINTR), select, pselect, epoll (LT, EPOLLET, EPOLLONESHOT, EPOLLRDHUP),
 * timerfd_*, signalfd4, and the 256 sockets + 64 pipes + 16 PTYs + 2 timers epoll stress test.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

#include "libc_poll.h"

static int checks, failed;
static volatile sig_atomic_t got_usr2;

void check(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failed++;
        printf("FAIL: %s (errno=%d)\n", what, errno);
    }
}

static void on_usr2(int sig)
{
    (void)sig;
    got_usr2 = 1;
}

static void test_timerfd_and_signalfd(void)
{
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    check(tfd >= 0, "timerfd_create");
    uint64_t exp = 0;
    check(read(tfd, &exp, sizeof(exp)) == -1 && errno == EAGAIN, "timerfd nonblock EAGAIN");
    struct itimerspec its = {
        .it_interval = { 0, 20000000L },
        .it_value = { 0, 20000000L },
    };
    check(timerfd_settime(tfd, 0, &its, NULL) == 0, "timerfd_settime");
    struct itimerspec cur = { 0 };
    check(timerfd_gettime(tfd, &cur) == 0 && cur.it_interval.tv_nsec == 20000000L,
          "timerfd_gettime");
    struct pollfd pfd = { .fd = tfd, .events = POLLIN };
    check(poll(&pfd, 1, 500) == 1 && (pfd.revents & POLLIN) != 0, "poll waits for timerfd");
    check(read(tfd, &exp, sizeof(exp)) == 8 && exp >= 1, "timerfd read expirations");
    close(tfd);

    sigset_t mask, oldmask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    check(sigprocmask(SIG_BLOCK, &mask, &oldmask) == 0, "block SIGUSR1");
    int sfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    check(sfd >= 0, "signalfd create");
    pid_t pid = fork();
    if (pid == 0) {
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    pfd = (struct pollfd){ .fd = sfd, .events = POLLIN };
    check(poll(&pfd, 1, 500) == 1 && (pfd.revents & POLLIN) != 0, "poll waits for signalfd");
    struct signalfd_siginfo ssi = { 0 };
    check(read(sfd, &ssi, sizeof(ssi)) == (ssize_t)sizeof(ssi) && ssi.ssi_signo == SIGUSR1 &&
              (pid_t)ssi.ssi_pid == pid,
          "signalfd siginfo");
    int st = 0;
    check(waitpid(pid, &st, 0) == pid, "signalfd child wait");
    close(sfd);
    sigprocmask(SIG_SETMASK, &oldmask, NULL);
}

static int open_pty_pair(int *master_out, int *slave_out)
{
    int m = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (m < 0) {
        return -1;
    }
    int unlock = 0, ptn = -1;
    if (ioctl(m, TIOCSPTLCK, &unlock) != 0 || ioctl(m, TIOCGPTN, &ptn) != 0) {
        close(m);
        return -1;
    }
    char path[32];
    snprintf(path, sizeof(path), "/dev/pts/%d", ptn);
    int s = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (s < 0) {
        close(m);
        return -1;
    }
    *master_out = m;
    *slave_out = s;
    return 0;
}

static void check_select_and_ppoll(int efd)
{
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(efd, &rfds);
    struct timeval tv = { 0, 50000 };
    check(select(efd + 1, &rfds, NULL, NULL, &tv) == 1 && FD_ISSET(efd, &rfds), "select ready");
    uint64_t tmp = 0;
    (void)read(efd, &tmp, 8);
    FD_ZERO(&rfds);
    FD_SET(efd, &rfds);
    tv = (struct timeval){ 0, 25000 };
    check(select(efd + 1, &rfds, NULL, NULL, &tv) == 0, "select timeout");

    got_usr2 = 0;
    signal(SIGUSR2, on_usr2);
    sigset_t blk, unblk, orig;
    sigemptyset(&blk);
    sigaddset(&blk, SIGUSR2);
    sigprocmask(SIG_BLOCK, &blk, &orig);
    sigemptyset(&unblk);
    kill(getpid(), SIGUSR2);
    struct pollfd zp = { .fd = efd, .events = POLLIN };
    struct timespec ts = { 0, 50000000L };
    check(ppoll(&zp, 1, &ts, &unblk) == -1 && errno == EINTR && got_usr2 == 1,
          "ppoll atomic sigmask EINTR");
    sigprocmask(SIG_SETMASK, &orig, NULL);
    signal(SIGUSR2, SIG_DFL);
}

static void test_mixed_epoll_select_ppoll(void)
{
    int sp[2], pfd[2], pty_m = -1, pty_s = -1;
    check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sp) == 0, "mixed socketpair");
    check(pipe2(pfd, O_NONBLOCK) == 0, "mixed pipe2");
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    check(efd >= 0, "mixed eventfd");
    check(open_pty_pair(&pty_m, &pty_s) == 0, "mixed pty pair");
    int ep = epoll_create1(EPOLL_CLOEXEC);
    check(ep >= 0, "epoll_create1");

    struct epoll_event ev = { .events = EPOLLIN | EPOLLET | EPOLLRDHUP, .data.u64 = 1 };
    check(epoll_ctl(ep, EPOLL_CTL_ADD, sp[1], &ev) == 0, "epoll add sock ET");
    ev = (struct epoll_event){ .events = EPOLLIN | EPOLLONESHOT, .data.u64 = 2 };
    check(epoll_ctl(ep, EPOLL_CTL_ADD, pfd[0], &ev) == 0, "epoll add pipe ONESHOT");
    ev = (struct epoll_event){ .events = EPOLLIN, .data.u64 = 3 };
    check(epoll_ctl(ep, EPOLL_CTL_ADD, pty_m, &ev) == 0, "epoll add pty master");
    ev = (struct epoll_event){ .events = EPOLLIN, .data.u64 = 4 };
    check(epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev) == 0, "epoll add eventfd");

    struct epoll_event out[8];
    check(epoll_wait(ep, out, 8, 0) == 0, "epoll_wait empty");
    check(write(sp[0], "A", 1) == 1 && write(pfd[1], "B", 1) == 1 && write(pty_s, "C", 1) == 1,
          "trigger sock+pipe+pty");
    uint64_t one = 1;
    check(write(efd, &one, 8) == 8, "trigger eventfd");
    check(epoll_wait(ep, out, 8, 200) == 4, "epoll_wait wakes all 4 mixed sources");
    check(epoll_wait(ep, out, 8, 0) == 2, "ET + ONESHOT suppress repeat");
    check(shutdown(sp[0], SHUT_WR) == 0, "shutdown SHUT_WR for EPOLLRDHUP");
    int n = epoll_wait(ep, out, 8, 100), saw_rdhup = 0;
    for (int i = 0; i < n; i++) {
        if (out[i].data.u64 == 1 && (out[i].events & EPOLLRDHUP) != 0) {
            saw_rdhup = 1;
        }
    }
    check(saw_rdhup, "EPOLLRDHUP delivered");
    check_select_and_ppoll(efd);
    close(ep);
    close(pty_s);
    close(pty_m);
    close(efd);
    close(pfd[0]);
    close(pfd[1]);
    close(sp[0]);
    close(sp[1]);
}

enum {
    PAIRS = 128,
    PIPES = 64,
    PTYS = 16,
    TIMERS = 2,
    PIPE_BASE = 2 * PAIRS,
    PTY_BASE = PIPE_BASE + PIPES,
    TIMER_BASE = PTY_BASE + PTYS,
    WATCHES = TIMER_BASE + TIMERS,
};

struct stress_fds {
    int ep;
    int sp[PAIRS][2];
    int pf[PIPES][2];
    int pty[PTYS][2];
    int tfd[TIMERS];
};

static int stress_open_all(struct stress_fds *s)
{
    int ok = 1;
    for (int i = 0; i < PAIRS; i++) {
        if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, s->sp[i]) != 0) {
            ok = 0;
            s->sp[i][0] = s->sp[i][1] = -1;
        }
    }
    for (int i = 0; i < PIPES; i++) {
        if (pipe2(s->pf[i], O_NONBLOCK) != 0) {
            ok = 0;
            s->pf[i][0] = s->pf[i][1] = -1;
        }
    }
    for (int i = 0; i < PTYS; i++) {
        if (open_pty_pair(&s->pty[i][0], &s->pty[i][1]) != 0) {
            ok = 0;
            s->pty[i][0] = s->pty[i][1] = -1;
        }
    }
    for (int i = 0; i < TIMERS; i++) {
        s->tfd[i] = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (s->tfd[i] < 0) {
            ok = 0;
        }
    }
    return ok;
}

/* Each watch has a reader and a peer. Socket pairs are watched in both directions. */
static int stress_fd(const struct stress_fds *s, unsigned id, int peer)
{
    if (id < PIPE_BASE) {
        return s->sp[id / 2][(id & 1) ^ peer];
    }
    if (id < PTY_BASE) {
        return s->pf[id - PIPE_BASE][peer];
    }
    if (id < TIMER_BASE) {
        return s->pty[id - PTY_BASE][peer];
    }
    return s->tfd[id - TIMER_BASE];
}

static int stress_add_all(const struct stress_fds *s)
{
    for (unsigned id = 0; id < WATCHES; id++) {
        struct epoll_event ev = { .events = EPOLLIN, .data.u64 = id };
        if (epoll_ctl(s->ep, EPOLL_CTL_ADD, stress_fd(s, id, 0), &ev) != 0) {
            return 0;
        }
    }
    return 1;
}

static int stress_trigger(const struct stress_fds *s, int both)
{
    for (unsigned id = 0; id < TIMER_BASE; id++) {
        if (!both && id < PIPE_BASE && (id & 1) == 0) {
            continue;
        }
        unsigned char byte = (unsigned char)id;
        if (write(stress_fd(s, id, 1), &byte, 1) != 1) {
            return 0;
        }
    }
    struct itimerspec its = { .it_value = { 0, 15000000L } };
    for (int i = 0; i < TIMERS; i++) {
        if (timerfd_settime(s->tfd[i], 0, &its, NULL) != 0) {
            return 0;
        }
    }
    return 1;
}

static int stress_read(const struct stress_fds *s, unsigned id)
{
    int fd = stress_fd(s, id, 0);
    if (id >= TIMER_BASE) {
        uint64_t expirations;
        return read(fd, &expirations, sizeof(expirations)) == sizeof(expirations) &&
               expirations == 1;
    }
    unsigned char byte;
    return read(fd, &byte, 1) == 1 && byte == (unsigned char)id;
}

static int stress_trigger_and_drain(const struct stress_fds *s, int both)
{
    int seen[WATCHES] = { 0 }, got = 0;
    int want = both ? WATCHES : WATCHES - PAIRS;
    struct epoll_event evs[32];
    if (!stress_trigger(s, both)) {
        return 0;
    }
    for (int round = 0; round < 20 && got < want; round++) {
        int n = epoll_wait(s->ep, evs, 32, 200);
        if (n < 0) {
            return 0;
        }
        for (int j = 0; j < n; j++) {
            uint64_t id = evs[j].data.u64;
            if (id >= WATCHES || seen[id] || evs[j].events != EPOLLIN ||
                !stress_read(s, (unsigned)id)) {
                return 0;
            }
            seen[id] = 1;
            got++;
        }
    }
    return got == want && epoll_wait(s->ep, evs, 32, 0) == 0;
}

static void stress_close_all(const struct stress_fds *s)
{
    close(s->ep);
    for (int i = 0; i < TIMERS; i++) {
        if (s->tfd[i] >= 0) {
            close(s->tfd[i]);
        }
    }
    for (int i = 0; i < PTYS; i++) {
        if (s->pty[i][1] >= 0) {
            close(s->pty[i][1]);
        }
        if (s->pty[i][0] >= 0) {
            close(s->pty[i][0]);
        }
    }
    for (int i = 0; i < PIPES; i++) {
        if (s->pf[i][0] >= 0) {
            close(s->pf[i][0]);
        }
        if (s->pf[i][1] >= 0) {
            close(s->pf[i][1]);
        }
    }
    for (int i = 0; i < PAIRS; i++) {
        if (s->sp[i][0] >= 0) {
            close(s->sp[i][0]);
        }
        if (s->sp[i][1] >= 0) {
            close(s->sp[i][1]);
        }
    }
}

/* Stress test: 256 sockets (128 pairs) + 64 pipes + 16 PTYs + 2 timerfds in one epoll! */
static void test_epoll_stress_338_fds(void)
{
    static struct stress_fds s;
    s.ep = epoll_create1(EPOLL_CLOEXEC);
    check(s.ep >= 0, "stress epoll_create1");
    check(stress_open_all(&s), "stress open 256 socks + 64 pipes + 16 PTYs + 2 timerfds");
    check(stress_add_all(&s), "stress epoll_ctl ADD all 338 FDs");
    check(stress_trigger_and_drain(&s, 0), "stress drained all 210 events across 338 FDs");
    check(stress_trigger_and_drain(&s, 1), "stress rearmed and drained all 338 FDs");
    stress_close_all(&s);
}

int main(void)
{
    test_timerfd_and_signalfd();
    test_mixed_epoll_select_ppoll();
    test_epoll_stress_338_fds();
    run_epoll_tests();
    printf("libc_poll: %d checks, %d failed\n", checks, failed);
    return failed == 0 ? 0 : 1;
}
