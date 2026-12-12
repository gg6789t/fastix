/*
 * main.c - netd entry, downward IPC wrappers (vfsd/procd), MCS waiter pool,
 * async wake loop, and socket syscall dispatch (Rank 40; AGENTS.md 6.3 F, 14.5).
 */
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix/cspace.h>
#include <fastix/errno.h>
#include <fastix/net_proto.h>
#include <fastix/poll_abi.h>
#include <fastix/tty_proto.h>
#include <fastix/vdso.h>
#include <fastix/vfs_proto.h>
#include <fastix_sys/sys.h>
#include <libos/mem.h>
#include <sel4/sel4.h>

#include "epoll.h"
#include "netd_internal.h"
#include "unix.h"

struct net_waiter {
    bool used;
    bool is_poll;
    uint32_t sock_idx;
    uint32_t want_events;
    uint32_t pid;
    uint32_t tid;
    uint64_t deadline_ns;
    seL4_CPtr reply_cap;
};

static struct net_waiter waiters[FASTIX_NETD_MAX_WAITERS];
static seL4_CPtr free_replies[FASTIX_NETD_MAX_WAITERS];
static uint32_t n_free_replies;
static seL4_CPtr cur_reply;
static uint64_t armed_timer_ns;

/* ---- client shared-memory views (same layout as vfsd / ttyd) ---- */

void *netd_uptr(uint32_t slot, uint64_t uaddr, size_t len)
{
    if (slot >= FASTIX_VFS_MAX_CLIENTS || uaddr < FASTIX_IOWIN_BASE || len > FASTIX_IOWIN_REGION ||
        uaddr - FASTIX_IOWIN_BASE > FASTIX_IOWIN_REGION - len) {
        return NULL;
    }
    return (void *)(uintptr_t)(fastix_vfsd_client_addr(slot, FASTIX_VFSD_WIN_OFF) +
                               (uaddr - FASTIX_IOWIN_BASE));
}

struct fastix_net_win *netd_win(uint32_t slot)
{
    return (struct fastix_net_win *)netd_uptr(slot, FASTIX_IOWIN_BASE,
                                              sizeof(struct fastix_net_win));
}

uint8_t *netd_win_data(uint32_t slot)
{
    return (uint8_t *)netd_uptr(slot, FASTIX_IOWIN_BASE + FASTIX_NET_WIN_DATA_OFF,
                                FASTIX_NET_DATA_MAX);
}

static void read_caller_ids(uint32_t slot, struct unix_caller *c)
{
    const struct fastix_procinfo *pi =
        (const struct fastix_procinfo *)(uintptr_t)fastix_vfsd_client_addr(slot,
                                                                           FASTIX_VFSD_INFO_OFF);
    for (;;) {
        uint32_t s1 = atomic_load_explicit(&pi->seq, memory_order_acquire);
        uint32_t euid = pi->euid;
        uint32_t egid = pi->egid;
        atomic_thread_fence(memory_order_acquire);
        if ((s1 & 1u) == 0 && atomic_load_explicit(&pi->seq, memory_order_relaxed) == s1) {
            c->uid = euid;
            c->gid = egid;
            return;
        }
    }
}

uint32_t netd_read_fdexp(uint32_t slot, int64_t fd)
{
    if (slot >= FASTIX_VFS_MAX_CLIENTS || fd < 0 || fd >= FASTIX_DEFAULT_NOFILE) {
        return 0;
    }
    const uint32_t *tab =
        (const uint32_t *)(uintptr_t)fastix_vfsd_client_addr(slot, FASTIX_VFSD_FDEXP_OFF);
    return __atomic_load_n(&tab[fd], __ATOMIC_ACQUIRE);
}

/* ---- downward IPC (Rank 40 -> Rank 30 vfsd, Rank 10 procd) ---- */

static int64_t procd_call(uint64_t label, unsigned n, const uint64_t *mr)
{
    for (unsigned i = 0; i < n; i++) {
        seL4_SetMR((int)i, mr[i]);
    }
    (void)seL4_Call(fastix_cptr_l1(FASTIX_CAP_SERVER_PROCD), seL4_MessageInfo_new(label, 0, 0, n));
    return (int64_t)seL4_GetMR(0);
}

static int64_t vfsd_call(uint64_t label, unsigned n, const uint64_t *mr)
{
    for (unsigned i = 0; i < n; i++) {
        seL4_SetMR((int)i, mr[i]);
    }
    (void)seL4_Call(fastix_cptr_l1(FASTIX_CAP_VFSD_EP), seL4_MessageInfo_new(label, 0, 0, n));
    return (int64_t)seL4_GetMR(0);
}

/* ---- unix_ops callbacks ---- */

static int64_t op_install_fd(void *ctx, uint32_t slot, uint32_t pid, uint32_t obj, uint32_t flags)
{
    (void)ctx;
    uint64_t mr[4] = { slot, pid, obj, flags };
    return vfsd_call(FASTIX_VFS_NETD_INSTALL, 4, mr);
}

static int64_t op_vfs_path(uint64_t label, uint32_t slot, uint32_t pid, const char *path,
                           uint64_t *key)
{
    struct fastix_net_win *w = netd_win(slot);
    if (w == NULL) {
        return -FASTIX_EFAULT;
    }
    size_t i = 0;
    while (i < FASTIX_UNIX_PATH_MAX && path[i] != '\0') {
        w->unix_path[i] = path[i];
        i++;
    }
    w->unix_path[i] = '\0';
    uint64_t path_u = FASTIX_IOWIN_BASE + offsetof(struct fastix_net_win, unix_path);
    uint64_t mr[3] = { slot, pid, path_u };
    int64_t r = vfsd_call(label, 3, mr);
    if (r == 0) {
        *key = seL4_GetMR(1);
    }
    return r;
}

static int64_t op_bind_path(void *ctx, uint32_t slot, uint32_t pid, const char *path, uint64_t *key)
{
    (void)ctx;
    return op_vfs_path(FASTIX_VFS_NETD_BIND_SOCK, slot, pid, path, key);
}

static int64_t op_resolve_path(void *ctx, uint32_t slot, uint32_t pid, const char *path,
                               uint64_t *key)
{
    (void)ctx;
    return op_vfs_path(FASTIX_VFS_NETD_RESOLVE_SOCK, slot, pid, path, key);
}

static int64_t op_pin_fd(void *ctx, uint32_t slot, uint32_t pid, int32_t fd, uint32_t *owner,
                         uint32_t *obj)
{
    (void)ctx;
    uint64_t mr[3] = { slot, pid, (uint64_t)(int64_t)fd };
    int64_t r = vfsd_call(FASTIX_VFS_NETD_PIN_FD, 3, mr);
    if (r > 0) {
        *owner = (uint32_t)seL4_GetMR(1);
        *obj = (uint32_t)seL4_GetMR(2);
    }
    return r;
}

static int64_t op_install_pinned(void *ctx, uint32_t slot, uint32_t pid, uint32_t pin, bool cloexec)
{
    (void)ctx;
    uint64_t mr[4] = { slot, pid, pin, cloexec ? 1u : 0u };
    return vfsd_call(FASTIX_VFS_NETD_INSTALL_PINNED, 4, mr);
}

static void op_unpin_fds(void *ctx, const uint32_t *pins, unsigned count)
{
    (void)ctx;
    unsigned pos = 0;
    while (pos < count) {
        uint64_t mr[4] = { 0 };
        unsigned batch = count - pos;
        if (batch > 4u) {
            batch = 4u;
        }
        for (unsigned i = 0; i < batch; i++) {
            mr[i] = pins[pos + i];
        }
        (void)vfsd_call(FASTIX_VFS_NETD_UNPIN, batch, mr);
        pos += batch;
    }
}

static uint32_t op_pin_refs(void *ctx, uint32_t pin)
{
    (void)ctx;
    uint64_t mr = pin;
    return (uint32_t)vfsd_call(FASTIX_VFS_NETD_PIN_REFS, 1, &mr);
}

static void op_signal_pid(void *ctx, uint32_t pid, uint32_t tid, int sig)
{
    (void)ctx;
    uint64_t mr[3] = { pid, (uint64_t)(int64_t)sig, tid };
    (void)procd_call(FASTIX_SRV_NET_SIGNAL_PID, 3, mr);
}

static uint64_t op_now_ns(void *ctx)
{
    (void)ctx;
    return fastix_clock_mono_ns();
}

/* ---- MCS waiter pool ---- */

static void waiter_init(void)
{
    cur_reply = fastix_cptr_l1(FASTIX_CAP_SERVER_REPLY);
    n_free_replies = FASTIX_NETD_MAX_WAITERS;
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_WAITERS; i++) {
        free_replies[i] = fastix_cptr_l1(FASTIX_CAP_RINGS_L1_FIRST + i);
    }
}

static void refresh_timer(void)
{
    uint64_t soonest = 0;
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_WAITERS; i++) {
        if (waiters[i].used && waiters[i].deadline_ns != 0) {
            if (soonest == 0 || waiters[i].deadline_ns < soonest) {
                soonest = waiters[i].deadline_ns;
            }
        }
    }
    if (soonest != armed_timer_ns) {
        armed_timer_ns = soonest;
        uint64_t mr = soonest;
        (void)procd_call(FASTIX_SRV_NET_SET_TIMER, 1, &mr);
    }
}

static void finish_waiter(struct net_waiter *w, int64_t rc, uint64_t mr1)
{
    seL4_CPtr rep = w->reply_cap;
    w->used = false;
    w->reply_cap = seL4_CapNull;
    seL4_SetMR(0, (seL4_Word)rc);
    unsigned len = 1;
    if (mr1 != 0) {
        seL4_SetMR(1, mr1);
        len = 2;
    }
    seL4_Send(rep, seL4_MessageInfo_new(0, 0, 0, len));
    free_replies[n_free_replies++] = rep;
}

static bool park_current(const struct unix_park *pk, bool is_poll, uint32_t pid, uint32_t tid)
{
    if (n_free_replies == 0) {
        return false;
    }
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_WAITERS; i++) {
        if (!waiters[i].used) {
            seL4_CPtr fresh = free_replies[--n_free_replies];
            waiters[i] = (struct net_waiter){
                .used = true,
                .is_poll = is_poll,
                .sock_idx = pk->sock_idx,
                .want_events = pk->want_events,
                .pid = pid,
                .tid = tid,
                .deadline_ns = pk->deadline_ns,
                .reply_cap = cur_reply,
            };
            cur_reply = fresh;
            if (pk->deadline_ns != 0) {
                refresh_timer();
            }
            return true;
        }
    }
    return false;
}

/* Makes every parked poll/epoll caller (or, with `all`, every caller) check again. */
static void wake_poll_waiters(bool all)
{
    bool changed_timer = false;
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_WAITERS; i++) {
        struct net_waiter *w = &waiters[i];
        if (w->used && (all || w->is_poll)) {
            if (w->deadline_ns != 0) {
                changed_timer = true;
            }
            finish_waiter(w, -FASTIX_EAGAIN, FASTIX_NET_RETRY);
        }
    }
    if (changed_timer) {
        refresh_timer();
    }
}

static void op_wake_sock(void *ctx, uint32_t sock_idx, uint32_t events)
{
    (void)ctx;
    bool changed_timer = false;
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_WAITERS; i++) {
        struct net_waiter *w = &waiters[i];
        if (!w->used) {
            continue;
        }
        bool match = w->is_poll ||
                     (w->sock_idx == sock_idx && ((w->want_events & events) != 0 ||
                                                  (events & (UNIX_EV_HUP | UNIX_EV_ERR)) != 0));
        if (match) {
            if (w->deadline_ns != 0) {
                changed_timer = true;
            }
            finish_waiter(w, -FASTIX_EAGAIN, FASTIX_NET_RETRY);
        }
    }
    if (changed_timer) {
        refresh_timer();
    }
}

/* ---- async notification handlers ---- */

static void drain_cancels(void)
{
    bool changed_timer = false;
    for (;;) {
        int64_t n = procd_call(FASTIX_SRV_NET_POLL_CANCEL, 0, NULL);
        if (n <= 0) {
            break;
        }
        uint64_t keys[4];
        unsigned cnt = n > 4 ? 4u : (unsigned)n;
        for (unsigned i = 0; i < cnt; i++) {
            keys[i] = seL4_GetMR((int)(1u + i));
        }
        for (unsigned k = 0; k < cnt; k++) {
            if (keys[k] == 0) { /* procd's queue overflowed: let all callers check for signals */
                wake_poll_waiters(true);
                continue;
            }
            uint32_t pid = (uint32_t)(keys[k] >> 32);
            uint32_t tid = (uint32_t)(keys[k] & 0xFFFFFFFFu);
            for (uint32_t i = 0; i < FASTIX_NETD_MAX_WAITERS; i++) {
                struct net_waiter *w = &waiters[i];
                if (w->used && w->pid == pid && (tid == 0 || w->tid == tid)) {
                    if (w->deadline_ns != 0) {
                        changed_timer = true;
                    }
                    finish_waiter(w, -FASTIX_EINTR, 0);
                }
            }
        }
    }
    if (changed_timer) {
        refresh_timer();
    }
}

static void drain_vfs_releases(void)
{
    for (unsigned pass = 0; pass < 4u; pass++) {
        bool any = false;
        for (;;) {
            int64_t n = vfsd_call(FASTIX_VFS_NETD_POLL_REL, 0, NULL);
            if (n <= 0) {
                break;
            }
            any = true;
            uint32_t objs[4];
            unsigned cnt = n > 4 ? 4u : (unsigned)n;
            for (unsigned i = 0; i < cnt; i++) {
                objs[i] = (uint32_t)seL4_GetMR((int)(1u + i));
            }
            for (unsigned i = 0; i < cnt; i++) {
                if (net_obj_is_epoll(objs[i])) {
                    epoll_on_release(objs[i]);
                } else {
                    unix_on_release(objs[i]);
                }
            }
        }
        uint32_t before = unix_get_stats().gc_broken;
        unix_gc();
        if (unix_get_stats().gc_broken == before && !any) {
            break;
        }
    }
}

static void expire_timers(void)
{
    uint64_t now = fastix_clock_mono_ns();
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_WAITERS; i++) {
        struct net_waiter *w = &waiters[i];
        if (w->used && w->deadline_ns != 0 && now >= w->deadline_ns) {
            finish_waiter(w, w->is_poll ? 0 : -FASTIX_EAGAIN, 0);
        }
    }
    armed_timer_ns = 0;
    refresh_timer();
}

static void handle_notify(uint64_t badge)
{
    if ((badge & FASTIX_NETD_WAKE_BIT_CAN) != 0) {
        drain_cancels();
    }
    if ((badge & FASTIX_NETD_WAKE_BIT_VFS) != 0) {
        drain_vfs_releases();
    }
    if ((badge & FASTIX_NETD_WAKE_BIT_TMR) != 0) {
        expire_timers();
    }
    if ((badge &
         (FASTIX_NETD_WAKE_BIT_PROCD | FASTIX_NETD_WAKE_BIT_TTY | FASTIX_NETD_WAKE_BIT_NET)) != 0) {
        wake_poll_waiters(false);
    }
}

/* ---- client dispatch ---- */

static uint32_t active_waiter_count(void)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_WAITERS; i++) {
        if (waiters[i].used) {
            n++;
        }
    }
    return n;
}

static uint32_t ep_read_fdexp_cb(void *ctx, uint32_t slot, int32_t fd)
{
    (void)ctx;
    return netd_read_fdexp(slot, fd);
}

static uint64_t ep_poll_net_cb(void *ctx, uint32_t obj)
{
    (void)ctx;
    uint32_t u = unix_poll_events(obj);
    uint32_t r = 0;
    if ((u & UNIX_EV_IN) != 0) {
        r |= FASTIX_POLLIN | FASTIX_POLLRDNORM;
    }
    if ((u & UNIX_EV_OUT) != 0) {
        r |= FASTIX_POLLOUT | FASTIX_POLLWRNORM;
    }
    if ((u & UNIX_EV_HUP) != 0) {
        r |= FASTIX_POLLHUP;
    }
    if ((u & UNIX_EV_ERR) != 0) {
        r |= FASTIX_POLLERR;
    }
    if ((u & UNIX_EV_RDHUP) != 0) {
        r |= FASTIX_POLLRDHUP;
    }
    uint32_t in_seq = 0, out_seq = 0;
    unix_poll_seqs(obj, &in_seq, &out_seq);
    return fastix_ready_make(r, in_seq, out_seq);
}

static uint64_t ep_poll_tty_cb(void *ctx, uint32_t obj)
{
    (void)ctx;
    uint32_t ep_slot = fastix_tty_obj_slot(obj);
    if (ep_slot >= FASTIX_TTY_READY_SLOTS) {
        return 0;
    }
    const struct fastix_tty_ready_page *pg =
        (const struct fastix_tty_ready_page *)(uintptr_t)FASTIX_TTY_READY_VADDR;
    uint64_t ev = __atomic_load_n(&pg->ready[ep_slot], __ATOMIC_ACQUIRE);
    if ((ev & FASTIX_POLLIN) != 0) {
        ev |= FASTIX_POLLRDNORM;
    }
    if ((ev & FASTIX_POLLOUT) != 0) {
        ev |= FASTIX_POLLWRNORM;
    }
    return ev;
}

static void ep_poll_procd_cb(void *ctx, uint32_t pid, const uint32_t objs[4], uint64_t out[4])
{
    (void)ctx;
    uint64_t mr[5] = { pid, objs[0], objs[1], objs[2], objs[3] };
    for (unsigned i = 0; i < 5u; i++) {
        seL4_SetMR((int)i, mr[i]);
    }
    (void)seL4_Call(fastix_cptr_l1(FASTIX_CAP_SERVER_PROCD),
                    seL4_MessageInfo_new(FASTIX_SRV_NET_POLL_PROCD, 0, 0, 5));
    for (unsigned i = 0; i < 4u; i++) {
        out[i] = seL4_GetMR((int)i);
    }
}

static void set_reply(uint64_t label, int64_t r, uint32_t owner, const int32_t pair[2],
                      unsigned *nret)
{
    seL4_SetMR(0, (uint64_t)r);
    if (r == -FASTIX_ESTALEFD) {
        seL4_SetMR(1, owner);
        *nret = 2;
        return;
    }
    if (label == FASTIX_SYS_socketpair && r == 0) {
        seL4_SetMR(1, (uint64_t)(int64_t)pair[0]);
        seL4_SetMR(2, (uint64_t)(int64_t)pair[1]);
        *nret = 3;
        return;
    }
    *nret = 1;
}

/*
 * Parks the caller (returns true), or sets *r for an immediate answer: -EINTR if a signal is
 * waiting for the thread. With every waiter slot taken the library repeats the call; only a
 * socket call with a timeout gives up, because its timeout would start over each time.
 */
static bool park_or_answer(const struct unix_park *pk, bool is_poll, const struct unix_caller *c,
                           int64_t *r, uint64_t *retry)
{
    uint64_t mr[2] = { c->pid, c->tid };
    if (procd_call(FASTIX_SRV_NET_SIG_PENDING, 2, mr) != 0) {
        *r = -FASTIX_EINTR;
        return false;
    }
    if (park_current(pk, is_poll, c->pid, c->tid)) {
        return true;
    }
    *r = -FASTIX_EAGAIN;
    *retry = is_poll || pk->deadline_ns == 0 ? FASTIX_NET_RETRY : 0u;
    return false;
}

static bool handle_call(uint64_t badge, seL4_MessageInfo_t info, unsigned *nret)
{
    uint64_t a[6] = { 0 };
    unsigned n = (unsigned)seL4_MessageInfo_get_length(info);
    for (unsigned i = 0; i < n && i < 6; i++) {
        a[i] = seL4_GetMR((int)i);
    }
    uint64_t label = seL4_MessageInfo_get_label(info);
    if (label == FASTIX_NET_TEST_STATS) {
        drain_vfs_releases();
        struct unix_stats st = unix_get_stats();
        struct epoll_stats ep = epoll_get_stats();
        seL4_SetMR(0, 0);
        seL4_SetMR(1, st.active_socks + ep.active_epolls);
        seL4_SetMR(2, active_waiter_count());
        seL4_SetMR(3, st.inflight_pins);
        seL4_SetMR(4, st.gc_broken);
        *nret = 5;
        return true;
    }
    uint32_t slot = fastix_badge_tid_slot(badge);
    uint32_t pid = fastix_badge_pid(badge);
    if (fastix_badge_type(badge) != FASTIX_BADGE_SYSCALL || slot >= FASTIX_VFS_MAX_CLIENTS) {
        seL4_SetMR(0, (uint64_t)(int64_t)-FASTIX_ESRCH);
        *nret = 1;
        return true;
    }
    struct unix_caller c = { .slot = slot, .pid = pid, .tid = a[4] != 0 ? (uint32_t)a[4] : 1u };
    read_caller_ids(slot, &c);
    uint32_t owner = 0;
    int32_t pair[2] = { -1, -1 };
    struct unix_park pk = { 0 };
    bool is_poll = false;
    int64_t r = netd_dispatch_call(label, &c, a, &pk, &is_poll, &owner, pair);
    uint64_t retry = 0;
    if (pk.park && park_or_answer(&pk, is_poll, &c, &r, &retry)) {
        return false;
    }
    if (label == FASTIX_SYS_epoll_ctl && r == 0) {
        wake_poll_waiters(false); /* the FD just added may already be ready */
    }
    set_reply(label, r, owner, pair, nret);
    if (retry != 0) {
        seL4_SetMR(1, retry);
        *nret = 2;
    }
    return true;
}

_Noreturn void netd_main(void);

_Noreturn void netd_main(void)
{
    static const struct unix_ops ops = {
        .install_fd = op_install_fd,
        .bind_path = op_bind_path,
        .resolve_path = op_resolve_path,
        .pin_fd = op_pin_fd,
        .install_pinned = op_install_pinned,
        .unpin_fds = op_unpin_fds,
        .pin_refs = op_pin_refs,
        .signal_pid = op_signal_pid,
        .wake_sock = op_wake_sock,
        .now_ns = op_now_ns,
    };
    static const struct epoll_ops eops = {
        .install_fd = op_install_fd,
        .read_fdexp = ep_read_fdexp_cb,
        .poll_net = ep_poll_net_cb,
        .poll_tty = ep_poll_tty_cb,
        .poll_procd_batch = ep_poll_procd_cb,
    };
    fastix_sys_init();
    unix_init(&ops, NULL);
    epoll_init(&eops, NULL);
    waiter_init();

    seL4_CPtr ep = fastix_cptr_l1(FASTIX_CAP_SERVER_EP);
    seL4_Word badge = 0;
    seL4_MessageInfo_t info = seL4_Recv(ep, &badge, cur_reply);
    for (;;) {
        if (fastix_badge_type(badge) == FASTIX_BADGE_NOTIFY) {
            handle_notify(badge);
            info = seL4_Recv(ep, &badge, cur_reply);
            continue;
        }
        unsigned nret = 1;
        if (handle_call(badge, info, &nret)) {
            info = seL4_ReplyRecv(ep, seL4_MessageInfo_new(0, 0, 0, nret), &badge, cur_reply);
        } else {
            info = seL4_Recv(ep, &badge, cur_reply);
        }
    }
}
