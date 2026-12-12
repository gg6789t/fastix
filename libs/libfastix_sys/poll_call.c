/*
 * poll_call.c - libfastix_sys: unified readiness syscalls (ppoll, pselect6, epoll_create1,
 * epoll_ctl, epoll_pwait) routed to netd with absolute VDSO deadlines and atomic sigmask swap.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/errno.h>
#include <fastix/net_proto.h>
#include <fastix/poll_abi.h>
#include <fastix/signal_abi.h>
#include <fastix/time_abi.h>
#include <fastix_sys/sys.h>

#include "sys_internal.h"

static uint64_t poll_tid(void)
{
    return (uint64_t)fastix_tid_slot() + 1u;
}

/* Longest wait (about 146 years): adding the current time to it cannot wrap around. */
#define POLL_WAIT_MAX_NS ((uint64_t)INT64_MAX / 2u)

/* One poll call: the window header, and what goes into and comes out of the window's data area. */
struct poll_req {
    uint32_t nr;
    struct fastix_poll_win hdr;
    void *buf;
    size_t in_len;     /* bytes of `buf` to send */
    size_t entry_size; /* bytes per result to copy back; 0 = copy in_len back */
};

/* A NULL `ts` waits forever. */
static int64_t set_timeout(struct fastix_poll_win *h, const struct fastix_timespec *ts)
{
    if (ts == NULL) {
        h->timeout_ns = UINT64_MAX;
        return 0;
    }
    if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= (int64_t)FASTIX_NSEC_PER_SEC) {
        return -FASTIX_EINVAL;
    }
    uint64_t sec = (uint64_t)ts->tv_sec;
    uint64_t ns = sec >= POLL_WAIT_MAX_NS / FASTIX_NSEC_PER_SEC
                      ? POLL_WAIT_MAX_NS
                      : sec * FASTIX_NSEC_PER_SEC + (uint64_t)ts->tv_nsec;
    h->timeout_ns = ns;
    if (ns != 0) {
        h->deadline_ns = fastix_clock_mono_ns() + ns;
        h->flags = 1u;
    }
    return 0;
}

/* Sends the request and repeats it while netd answers "check again". */
static int64_t poll_exchange(const struct poll_req *q)
{
    uint8_t *win = (uint8_t *)fastix_iowin();
    uint64_t m[5] = { 0, 0, 0, 0, poll_tid() };
    uint64_t more[FASTIX_CALL_MORE];
    int64_t r;
    do {
        __builtin_memcpy(win, &q->hdr, sizeof(q->hdr));
        if (q->in_len > 0) {
            __builtin_memcpy(win + FASTIX_POLL_WIN_DATA_OFF, q->buf, q->in_len);
        }
        r = fastix_net(q->nr, 5, m, more);
    } while (r == -FASTIX_EAGAIN && more[0] == FASTIX_NET_RETRY);
    size_t out = r < 0 ? 0 : (q->entry_size != 0 ? (size_t)r * q->entry_size : q->in_len);
    if (out > 0) {
        __builtin_memcpy(q->buf, win + FASTIX_POLL_WIN_DATA_OFF, out);
    }
    return r;
}

/*
 * Runs the whole call, with the caller's signal mask (if any), inside one window section. procd
 * holds every handler back until the section ends, so a signal cannot slip in between the mask
 * change and the wait: netd sees it as pending and answers -EINTR. The handler runs in
 * fastix_win_leave(), still under the call's mask, and only then is the old mask put back.
 */
static int64_t poll_run(const struct poll_req *q, uint64_t mask_u, uint64_t setsize)
{
    uint64_t old_mask = 0;
    if (mask_u != 0 && setsize != sizeof(old_mask)) {
        return -FASTIX_EINVAL;
    }
    fastix_win_enter();
    if (mask_u != 0) {
        int64_t err = fastix_sys3(FASTIX_SYS_rt_sigprocmask, FASTIX_SIG_SETMASK, mask_u,
                                  (uint64_t)(uintptr_t)&old_mask);
        if (err != 0) {
            fastix_win_leave();
            return err;
        }
    }
    int64_t r = poll_exchange(q);
    if (r == 0 && fastix_tflags()->sig_deferred != 0) {
        r = -FASTIX_EINTR; /* a signal came with the timeout: its handler is about to run */
    }
    fastix_win_leave();
    if (mask_u != 0) {
        (void)fastix_sys3(FASTIX_SYS_rt_sigprocmask, FASTIX_SIG_SETMASK,
                          (uint64_t)(uintptr_t)&old_mask, 0);
    }
    return r;
}

static int64_t run_ppoll(struct fastix_pollfd *fds, uint64_t nfds, const struct fastix_timespec *ts,
                         uint64_t mask_u, uint64_t setsize)
{
    if (nfds > FASTIX_POLL_MAX_FDS) {
        return -FASTIX_EINVAL;
    }
    if (nfds > 0 && fds == NULL) {
        return -FASTIX_EFAULT;
    }
    struct poll_req q = {
        .nr = FASTIX_SYS_ppoll,
        .hdr = { .count = (uint32_t)nfds },
        .buf = fds,
        .in_len = (size_t)nfds * sizeof(*fds),
    };
    int64_t err = set_timeout(&q.hdr, ts);
    return err != 0 ? err : poll_run(&q, mask_u, setsize);
}

static uint32_t build_select_fds(int32_t nfds, const uint64_t *rf, const uint64_t *wf,
                                 const uint64_t *ef, struct fastix_pollfd *pfds)
{
    uint32_t n = 0;
    for (int32_t fd = 0; fd < nfds; fd++) {
        uint64_t bit = 1ULL << ((uint32_t)fd & 63u);
        uint32_t w = (uint32_t)fd >> 6;
        int16_t ev = 0;
        if (rf != NULL && (rf[w] & bit) != 0) {
            ev |= (int16_t)FASTIX_POLLIN;
        }
        if (wf != NULL && (wf[w] & bit) != 0) {
            ev |= (int16_t)FASTIX_POLLOUT;
        }
        if (ef != NULL && (ef[w] & bit) != 0) {
            ev |= (int16_t)FASTIX_POLLPRI;
        }
        if (ev != 0) {
            pfds[n++] = (struct fastix_pollfd){ .fd = fd, .events = ev, .revents = 0 };
        }
    }
    return n;
}

static int64_t write_select_out(int32_t nfds, uint64_t *rf, uint64_t *wf, uint64_t *ef,
                                const struct fastix_pollfd *pfds, uint32_t count)
{
    uint32_t nwords = ((uint32_t)nfds + 63u) / 64u;
    for (uint32_t i = 0; i < count; i++) {
        if ((pfds[i].revents & FASTIX_POLLNVAL) != 0) {
            return -FASTIX_EBADF;
        }
    }
    for (uint32_t w = 0; w < nwords; w++) {
        if (rf != NULL) {
            rf[w] = 0;
        }
        if (wf != NULL) {
            wf[w] = 0;
        }
        if (ef != NULL) {
            ef[w] = 0;
        }
    }
    int64_t total = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t fd = (uint32_t)pfds[i].fd;
        uint64_t bit = 1ULL << (fd & 63u);
        uint32_t w = fd >> 6;
        uint32_t rev = (uint32_t)(uint16_t)pfds[i].revents;
        if (rf != NULL && (pfds[i].events & FASTIX_POLLIN) != 0 &&
            (rev & (FASTIX_POLLIN | FASTIX_POLLHUP | FASTIX_POLLERR)) != 0) {
            rf[w] |= bit;
            total++;
        }
        if (wf != NULL && (pfds[i].events & FASTIX_POLLOUT) != 0 &&
            (rev & (FASTIX_POLLOUT | FASTIX_POLLERR)) != 0) {
            wf[w] |= bit;
            total++;
        }
        if (ef != NULL && (pfds[i].events & FASTIX_POLLPRI) != 0 &&
            (rev & (FASTIX_POLLPRI | FASTIX_POLLERR)) != 0) {
            ef[w] |= bit;
            total++;
        }
    }
    return total;
}

static int64_t sys_pselect6(const uint64_t a[6])
{
    int32_t nfds = (int32_t)a[0];
    if (nfds < 0 || nfds > (int32_t)FASTIX_POLL_MAX_FDS) {
        return -FASTIX_EINVAL;
    }
    uint64_t *rf = (uint64_t *)(uintptr_t)a[1];
    uint64_t *wf = (uint64_t *)(uintptr_t)a[2];
    uint64_t *ef = (uint64_t *)(uintptr_t)a[3];
    const struct fastix_timespec *ts = (const struct fastix_timespec *)(uintptr_t)a[4];
    const uint64_t *sigdata = (const uint64_t *)(uintptr_t)a[5];
    uint64_t sigmask_u = sigdata != NULL ? sigdata[0] : 0;
    uint64_t sigsize = sigdata != NULL ? sigdata[1] : 0;
    struct fastix_pollfd pfds[FASTIX_POLL_MAX_FDS];
    uint32_t cnt = build_select_fds(nfds, rf, wf, ef, pfds);
    int64_t r = run_ppoll(pfds, cnt, ts, sigmask_u, sigsize);
    if (r < 0) {
        return r;
    }
    return write_select_out(nfds, rf, wf, ef, pfds, cnt);
}

static int64_t sys_epoll_pwait(const uint64_t a[6])
{
    int32_t maxev = (int32_t)a[2];
    int32_t timeout_ms = (int32_t)a[3];
    if (maxev <= 0 || a[1] == 0) {
        return maxev <= 0 ? -FASTIX_EINVAL : -FASTIX_EFAULT;
    }
    uint32_t cap =
        (uint32_t)maxev > FASTIX_EPOLL_MAX_WATCH ? FASTIX_EPOLL_MAX_WATCH : (uint32_t)maxev;
    struct poll_req q = {
        .nr = FASTIX_SYS_epoll_pwait,
        .hdr = { .epfd = (int32_t)a[0], .count = cap },
        .buf = (void *)(uintptr_t)a[1],
        .entry_size = sizeof(struct fastix_epoll_event),
    };
    struct fastix_timespec ts = {
        .tv_sec = timeout_ms / 1000,
        .tv_nsec = (int64_t)(timeout_ms % 1000) * 1000000,
    };
    int64_t err = set_timeout(&q.hdr, timeout_ms < 0 ? NULL : &ts);
    return err != 0 ? err : poll_run(&q, a[4], a[5]);
}

int64_t sys_poll_call(uint32_t nr, const uint64_t a[6])
{
    if (nr == FASTIX_SYS_epoll_create1) {
        uint64_t m[5] = { a[0], 0, 0, 0, poll_tid() };
        int64_t fd = fastix_net(FASTIX_SYS_epoll_create1, 5, m, NULL);
        if (fd >= 0) {
            fdcache_set((int32_t)fd, FASTIX_OWNER_NETD);
        }
        return fd;
    }
    if (nr == FASTIX_SYS_epoll_ctl) {
        int32_t op = (int32_t)a[1];
        const struct fastix_epoll_event *ev = (const struct fastix_epoll_event *)(uintptr_t)a[3];
        if (op != FASTIX_EPOLL_CTL_DEL && ev == NULL) {
            return -FASTIX_EFAULT;
        }
        uint64_t m[5] = { a[0], a[1], a[2], ev != NULL ? ev->events : 0,
                          ev != NULL ? ev->data : 0 };
        return fastix_net(FASTIX_SYS_epoll_ctl, 5, m, NULL);
    }
    if (nr == FASTIX_SYS_epoll_pwait) {
        return sys_epoll_pwait(a);
    }
    if (nr == FASTIX_SYS_ppoll) {
        return run_ppoll((struct fastix_pollfd *)(uintptr_t)a[0], a[1],
                         (const struct fastix_timespec *)(uintptr_t)a[2], a[3], a[4]);
    }
    if (nr == FASTIX_SYS_pselect6) {
        return sys_pselect6(a);
    }
    return -FASTIX_ENOSYS;
}
