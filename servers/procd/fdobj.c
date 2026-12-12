/*
 * fdobj.c - timerfd_* and signalfd4 implementation in procd (see fdobj.h).
 * Shares procd's FD object table with pipe.c and signals netd on readiness transitions.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/poll_abi.h>
#include <fastix/signal_abi.h>
#include <fastix/time_abi.h>
#include <fastix/vfs_proto.h>
#include <libos/list.h>
#include <libos/mem.h>
#include <libos/slab.h>

#include "fdobj.h"
#include "heap.h"
#include "netlink.h"
#include "pipe.h"
#include "sig_internal.h"
#include "signal.h"
#include "timer.h"
#include "vdso.h"
#include "vfslink.h"
#include "vmspace.h"

struct timerfd_obj {
    struct list_node active_link;
    bool armed;
    int clockid;
    uint64_t deadline_ns;
    uint64_t interval_ns;
    uint64_t expirations;
    uint32_t in_seq; /* expirations seen so far (ready word, fastix/poll_abi.h) */
    struct list_node rd_waiters;
};

struct signalfd_obj {
    struct list_node active_link;
    uint64_t mask;
    uint32_t in_seq; /* matching signals seen so far */
    struct list_node rd_waiters;
};

static struct slab_cache tfd_cache, sfd_cache;
static struct list_node active_tfds;
static struct list_node active_sfds;

void fdobj_module_init(void)
{
    slab_init(&tfd_cache, "timerfd_obj", sizeof(struct timerfd_obj), heap_provider());
    slab_init(&sfd_cache, "signalfd_obj", sizeof(struct signalfd_obj), heap_provider());
    list_init(&active_tfds);
    list_init(&active_sfds);
}

static uint64_t clock_now(int clockid)
{
    uint64_t mono = vdso_mono_ns();
    return clockid == FASTIX_CLOCK_REALTIME ? (mono + vdso_realtime_offset_ns()) : mono;
}

static bool ts_valid(const struct fastix_timespec *ts)
{
    return ts->tv_sec >= 0 && ts->tv_nsec >= 0 && ts->tv_nsec < (int64_t)FASTIX_NSEC_PER_SEC;
}

/* Saturates at INT64_MAX (292 years), so adding the current time to it cannot wrap around. */
static uint64_t ts_to_ns(const struct fastix_timespec *ts)
{
    if (ts->tv_sec >= INT64_MAX / (int64_t)FASTIX_NSEC_PER_SEC) {
        return (uint64_t)INT64_MAX;
    }
    return (uint64_t)ts->tv_sec * FASTIX_NSEC_PER_SEC + (uint64_t)ts->tv_nsec;
}

static struct fastix_timespec ns_to_ts(uint64_t ns)
{
    return (struct fastix_timespec){
        .tv_sec = (int64_t)(ns / FASTIX_NSEC_PER_SEC),
        .tv_nsec = (int64_t)(ns % FASTIX_NSEC_PER_SEC),
    };
}

static void tfd_fill_cur(const struct timerfd_obj *tf, struct fastix_itimerspec *out)
{
    memset(out, 0, sizeof(*out));
    out->it_interval = ns_to_ts(tf->interval_ns);
    if (tf->armed) {
        uint64_t now = clock_now(tf->clockid);
        uint64_t rem = tf->deadline_ns > now ? tf->deadline_ns - now : 1ULL;
        out->it_value = ns_to_ts(rem);
    }
}

static void tfd_wake_readers(struct timerfd_obj *tf)
{
    while (tf->expirations > 0 && !list_empty(&tf->rd_waiters)) {
        struct list_node *n = list_pop(&tf->rd_waiters);
        struct thread *t = LIST_ENTRY(n, struct thread, io_link);
        uint64_t val = tf->expirations;
        tf->expirations = 0;
        int err = vms_write_user(t->proc->vs, t->io_buf_u, &val, sizeof(val));
        pipe_reply_io(t, err != 0 ? err : (int64_t)sizeof(val));
    }
}

static void fill_sfd_info(const struct fastix_siginfo *si, struct fastix_signalfd_siginfo *out)
{
    memset(out, 0, sizeof(*out));
    out->ssi_signo = (uint32_t)si->si_signo;
    out->ssi_errno = si->si_errno;
    out->ssi_code = si->si_code;
    out->ssi_pid = si->si_pid;
    out->ssi_uid = si->si_uid;
    out->ssi_status = si->si_status;
    out->ssi_int = (int32_t)si->si_value;
    out->ssi_ptr = si->si_value;
    out->ssi_addr = si->si_addr;
}

static int64_t sfd_drain_to_user(struct thread *t, const struct signalfd_obj *sf, uint64_t buf_u,
                                 uint64_t len)
{
    size_t nmax = (size_t)(len / sizeof(struct fastix_signalfd_siginfo));
    size_t done = 0;
    for (size_t i = 0; i < nmax; i++) {
        struct fastix_siginfo si;
        if (!sig_dequeue_set(t, sf->mask, &si)) {
            break;
        }
        struct fastix_signalfd_siginfo out;
        fill_sfd_info(&si, &out);
        int err = vms_write_user(t->proc->vs, buf_u + done, &out, sizeof(out));
        if (err != 0) {
            return done > 0 ? (int64_t)done : err;
        }
        done += sizeof(out);
    }
    return (int64_t)done;
}

/* ---- syscalls ---- */

int fdobj_sys_timerfd_create(struct thread *t, int clockid, uint32_t flags)
{
    if (clockid != FASTIX_CLOCK_REALTIME && clockid != FASTIX_CLOCK_MONOTONIC) {
        return -FASTIX_EINVAL;
    }
    if ((flags & ~(FASTIX_TFD_NONBLOCK | FASTIX_TFD_CLOEXEC)) != 0) {
        return -FASTIX_EINVAL;
    }
    struct timerfd_obj *tf = slab_alloc(&tfd_cache);
    if (tf == NULL) {
        return -FASTIX_ENOMEM;
    }
    memset(tf, 0, sizeof(*tf));
    tf->clockid = clockid;
    list_init(&tf->rd_waiters);
    list_push_back(&active_tfds, &tf->active_link);
    uint32_t stfl = (flags & FASTIX_TFD_NONBLOCK) ? FASTIX_O_NONBLOCK : 0u;
    uint32_t idx = pipe_ext_register(FASTIX_OBJ_TIMERFD, stfl, tf);
    if (idx == 0) {
        list_remove(&tf->active_link);
        slab_free(&tfd_cache, tf);
        return -FASTIX_ENFILE;
    }
    uint32_t vfl = FASTIX_O_RDONLY | stfl | ((flags & FASTIX_TFD_CLOEXEC) ? FASTIX_O_CLOEXEC : 0u) |
                   (FASTIX_OBJ_TIMERFD << FASTIX_VFS_KIND_SHIFT);
    uint32_t objs[2] = { idx, 0 }, fls[2] = { vfl, 0 };
    int err = vfslink_install(t, 1, objs, fls, 0);
    if (err != 0) {
        pipe_obj_release(idx);
    }
    return err;
}

int fdobj_sys_timerfd_settime(struct proc *p, int32_t fd, uint32_t flags, uint64_t new_u,
                              uint64_t old_u)
{
    if ((flags & ~FASTIX_TFD_TIMER_ABSTIME) != 0) {
        return -FASTIX_EINVAL;
    }
    int64_t err = 0;
    struct timerfd_obj *tf = pipe_ext_lookup(p, fd, FASTIX_OBJ_TIMERFD, &err);
    if (tf == NULL) {
        return (int)err;
    }
    struct fastix_itimerspec nts;
    if (vms_read(p->vs, new_u, &nts, sizeof(nts)) != 0) {
        return -FASTIX_EFAULT;
    }
    if (!ts_valid(&nts.it_value) || !ts_valid(&nts.it_interval)) {
        return -FASTIX_EINVAL;
    }
    if (old_u != 0) {
        struct fastix_itimerspec ots;
        tfd_fill_cur(tf, &ots);
        if (vms_write_user(p->vs, old_u, &ots, sizeof(ots)) != 0) {
            return -FASTIX_EFAULT;
        }
    }
    bool was_armed = tf->armed;
    tf->expirations = 0;
    tf->interval_ns = ts_to_ns(&nts.it_interval);
    uint64_t val_ns = ts_to_ns(&nts.it_value);
    if (val_ns == 0) {
        tf->armed = false;
        tf->deadline_ns = 0;
    } else {
        tf->armed = true;
        tf->deadline_ns =
            (flags & FASTIX_TFD_TIMER_ABSTIME) != 0 ? val_ns : (clock_now(tf->clockid) + val_ns);
    }
    if (!was_armed && tf->armed) {
        timer_external_inc();
    } else if (was_armed && !tf->armed) {
        timer_external_dec();
    }
    return 0;
}

int fdobj_sys_timerfd_gettime(struct proc *p, int32_t fd, uint64_t curr_u)
{
    int64_t err = 0;
    struct timerfd_obj *tf = pipe_ext_lookup(p, fd, FASTIX_OBJ_TIMERFD, &err);
    if (tf == NULL) {
        return (int)err;
    }
    struct fastix_itimerspec ots;
    tfd_fill_cur(tf, &ots);
    return vms_write_user(p->vs, curr_u, &ots, sizeof(ots));
}

int64_t fdobj_sys_signalfd4(struct thread *t, int32_t fd, uint64_t mask_u, uint64_t sigsetsize,
                            uint32_t flags, bool *parked)
{
    *parked = false;
    if (sigsetsize != sizeof(uint64_t) ||
        (flags & ~(FASTIX_SFD_NONBLOCK | FASTIX_SFD_CLOEXEC)) != 0) {
        return -FASTIX_EINVAL;
    }
    uint64_t mask = 0;
    if (vms_read(t->proc->vs, mask_u, &mask, sizeof(mask)) != 0) {
        return -FASTIX_EFAULT;
    }
    mask &= ~UNCATCHABLE_MASK;
    if (fd >= 0) {
        int64_t err = 0;
        struct signalfd_obj *sf = pipe_ext_lookup(t->proc, fd, FASTIX_OBJ_SIGNALFD, &err);
        if (sf == NULL) {
            return err;
        }
        sf->mask = mask;
        sf->in_seq++;
        netlink_signal_procd_wake(); /* a pending signal may match the new mask */
        return fd;
    }
    if (fd != -1) {
        return -FASTIX_EBADF;
    }
    struct signalfd_obj *sf = slab_alloc(&sfd_cache);
    if (sf == NULL) {
        return -FASTIX_ENOMEM;
    }
    memset(sf, 0, sizeof(*sf));
    sf->mask = mask;
    list_init(&sf->rd_waiters);
    list_push_back(&active_sfds, &sf->active_link);
    uint32_t stfl = (flags & FASTIX_SFD_NONBLOCK) ? FASTIX_O_NONBLOCK : 0u;
    uint32_t idx = pipe_ext_register(FASTIX_OBJ_SIGNALFD, stfl, sf);
    if (idx == 0) {
        list_remove(&sf->active_link);
        slab_free(&sfd_cache, sf);
        return -FASTIX_ENFILE;
    }
    uint32_t vfl = FASTIX_O_RDONLY | stfl | ((flags & FASTIX_SFD_CLOEXEC) ? FASTIX_O_CLOEXEC : 0u) |
                   (FASTIX_OBJ_SIGNALFD << FASTIX_VFS_KIND_SHIFT);
    uint32_t objs[2] = { idx, 0 }, fls[2] = { vfl, 0 };
    int err = vfslink_install(t, 1, objs, fls, 0);
    if (err != 0) {
        pipe_obj_release(idx);
        return err;
    }
    *parked = true;
    return 0;
}

/* ---- pipe.c callbacks & tick/signal hooks ---- */

int64_t fdobj_read(struct thread *t, struct fd_obj *o, uint32_t obj_kind, void *priv,
                   uint32_t status_flags, uint64_t buf_u, uint64_t len, enum park_kind *park_out)
{
    if (obj_kind == FASTIX_OBJ_TIMERFD) {
        struct timerfd_obj *tf = priv;
        if (len < sizeof(uint64_t)) {
            return -FASTIX_EINVAL;
        }
        if (tf->expirations == 0) {
            if ((status_flags & FASTIX_O_NONBLOCK) != 0) {
                return -FASTIX_EAGAIN;
            }
            t->io_buf_u = buf_u;
            t->io_len = len;
            pipe_wait_on(t, o, &tf->rd_waiters);
            *park_out = PARK_TIMERFD_READ;
            return 0;
        }
        uint64_t val = tf->expirations;
        tf->expirations = 0;
        int err = vms_write_user(t->proc->vs, buf_u, &val, sizeof(val));
        return err != 0 ? err : (int64_t)sizeof(val);
    }
    struct signalfd_obj *sf = priv;
    if (len < sizeof(struct fastix_signalfd_siginfo)) {
        return -FASTIX_EINVAL;
    }
    int64_t n = sfd_drain_to_user(t, sf, buf_u, len);
    if (n != 0) {
        return n;
    }
    if ((status_flags & FASTIX_O_NONBLOCK) != 0) {
        return -FASTIX_EAGAIN;
    }
    t->io_buf_u = buf_u;
    t->io_len = len;
    pipe_wait_on(t, o, &sf->rd_waiters);
    *park_out = PARK_SIGNALFD_READ;
    return 0;
}

uint64_t fdobj_poll(struct proc *p, uint32_t obj_kind, void *priv)
{
    if (obj_kind == FASTIX_OBJ_TIMERFD) {
        const struct timerfd_obj *tf = priv;
        return fastix_ready_make(tf->expirations > 0 ? FASTIX_POLLIN : 0u, tf->in_seq, 0);
    }
    const struct signalfd_obj *sf = priv;
    if (p == NULL || p->zombie) {
        return 0u;
    }
    uint64_t pend = p->pending_mask;
    struct list_node *n;
    LIST_FOREACH(n, &p->threads)
    {
        const struct thread *t = LIST_ENTRY(n, struct thread, link);
        if (!t->exited) {
            pend |= t->pending_mask;
        }
    }
    return fastix_ready_make((pend & sf->mask) != 0 ? FASTIX_POLLIN : 0u, sf->in_seq, 0);
}

void fdobj_destroy(uint32_t obj_kind, void *priv)
{
    if (obj_kind == FASTIX_OBJ_TIMERFD) {
        struct timerfd_obj *tf = priv;
        if (tf->armed) {
            tf->armed = false;
            timer_external_dec();
        }
        list_remove(&tf->active_link);
        slab_free(&tfd_cache, tf);
        return;
    }
    struct signalfd_obj *sf = priv;
    list_remove(&sf->active_link);
    slab_free(&sfd_cache, sf);
}

void fdobj_tick(void)
{
    struct list_node *n;
    bool woke_any = false;
    LIST_FOREACH(n, &active_tfds)
    {
        struct timerfd_obj *tf = LIST_ENTRY(n, struct timerfd_obj, active_link);
        if (!tf->armed) {
            continue;
        }
        uint64_t now = clock_now(tf->clockid);
        if (now < tf->deadline_ns) {
            continue;
        }
        if (tf->interval_ns > 0) {
            uint64_t steps = 1ULL + (now - tf->deadline_ns) / tf->interval_ns;
            tf->expirations += steps;
            tf->deadline_ns += steps * tf->interval_ns;
        } else {
            tf->expirations += 1ULL;
            tf->armed = false;
            tf->deadline_ns = 0;
            timer_external_dec();
        }
        tf->in_seq++;
        tfd_wake_readers(tf);
        woke_any = true;
    }
    if (woke_any) {
        netlink_signal_procd_wake();
    }
}

void fdobj_note_signal(struct proc *p, int sig)
{
    if (p == NULL || p->zombie || sig <= 0 || sig >= FASTIX_NSIG) {
        return;
    }
    uint64_t bit = fastix_sig_bit(sig);
    bool match = false;
    struct list_node *n;
    LIST_FOREACH(n, &active_sfds)
    {
        struct signalfd_obj *sf = LIST_ENTRY(n, struct signalfd_obj, active_link);
        if ((sf->mask & bit) == 0) {
            continue;
        }
        match = true;
        sf->in_seq++;
        struct list_node *wn, *tmp;
        LIST_FOREACH_SAFE(wn, tmp, &sf->rd_waiters)
        {
            struct thread *t = LIST_ENTRY(wn, struct thread, io_link);
            if (t->proc != p) {
                continue;
            }
            int64_t r = sfd_drain_to_user(t, sf, t->io_buf_u, t->io_len);
            if (r != 0) {
                list_remove(wn);
                pipe_reply_io(t, r);
            }
        }
    }
    if (match) {
        netlink_signal_procd_wake();
    }
}
