/*
 * epoll.c - unified readiness multiplexing engine (see epoll.h).
 * Handles epoll_create1, epoll_ctl (ADD/MOD/DEL), epoll_pwait (LT, EPOLLET, EPOLLONESHOT,
 * EPOLLRDHUP), and ppoll across sockets, pipes, PTYs, eventfd, timerfd, signalfd, and files.
 */
#include <stddef.h>
#include <stdint.h>

#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/net_proto.h>
#include <fastix/vfs_proto.h>
#include <libos/mem.h>

#include "epoll.h"

#define ALWAYS_EVENTS (FASTIX_POLLERR | FASTIX_POLLHUP)
#define WATCH_MASK    (0xFFFFu & ~FASTIX_POLLNVAL)
#define IN_EVENTS     (FASTIX_POLLIN | FASTIX_POLLRDNORM | FASTIX_POLLRDHUP | FASTIX_POLLHUP)
#define OUT_EVENTS    (FASTIX_POLLOUT | FASTIX_POLLWRNORM)

struct epoll_watch {
    bool used;
    bool enabled; /* cleared by EPOLLONESHOT after delivery until MOD */
    int32_t fd;
    uint32_t owner;
    uint32_t obj;
    uint32_t events;       /* requested mask + EPOLLET/EPOLLONESHOT */
    uint32_t last_revents; /* edge-triggered state: events, data and space counts last reported */
    uint32_t last_in;
    uint32_t last_out;
    uint64_t data;
};

struct epoll_inst {
    bool active;
    uint32_t idx;
    uint32_t gen;
    uint32_t count;
    uint32_t cursor;
};

static struct epoll_inst ep_insts[FASTIX_NETD_MAX_EPOLLS];
static struct epoll_watch ep_watches[FASTIX_NETD_MAX_EPOLLS][FASTIX_EPOLL_MAX_WATCH];
static const struct epoll_ops *e_ops;
static void *e_ctx;
static uint32_t active_epolls;
static uint32_t total_watches;

void epoll_init(const struct epoll_ops *ops, void *ctx)
{
    memset(ep_insts, 0, sizeof(ep_insts));
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_EPOLLS; i++) {
        ep_insts[i].idx = i;
        ep_insts[i].gen = 1u;
    }
    e_ops = ops;
    e_ctx = ctx;
    active_epolls = 0;
    total_watches = 0;
}

static uint32_t ep_obj_make(uint32_t idx, uint32_t gen)
{
    return fastix_net_obj_make(idx | FASTIX_NET_OBJ_EPOLL_BIT, gen);
}

static struct epoll_inst *ep_lookup(uint32_t obj)
{
    if (!net_obj_is_epoll(obj)) {
        return NULL;
    }
    uint32_t idx = fastix_net_obj_slot(obj) & ~FASTIX_NET_OBJ_EPOLL_BIT;
    uint32_t gen = fastix_net_obj_gen(obj);
    if (idx >= FASTIX_NETD_MAX_EPOLLS) {
        return NULL;
    }
    struct epoll_inst *ep = &ep_insts[idx];
    return (ep->active && ep->gen == gen) ? ep : NULL;
}

static uint64_t nested_ready(uint32_t slot, uint32_t pid, uint32_t ep_obj);

/* Queries non-procd readiness directly (zero IPC for vfsd, netd, ttyd). */
static uint64_t poll_local_owner(uint32_t slot, uint32_t pid, uint32_t owner, uint32_t obj,
                                 bool nested)
{
    if (owner == FASTIX_OWNER_VFSD) {
        return FASTIX_POLLIN | FASTIX_POLLOUT | FASTIX_POLLRDNORM | FASTIX_POLLWRNORM;
    }
    if (owner == FASTIX_OWNER_NETD) {
        if (net_obj_is_epoll(obj)) {
            return nested ? 0u : nested_ready(slot, pid, obj);
        }
        return e_ops->poll_net(e_ctx, obj);
    }
    if (owner == FASTIX_OWNER_TTYD) {
        return e_ops->poll_tty(e_ctx, obj);
    }
    return FASTIX_POLLNVAL;
}

/* Resolves up to 4 batched procd object queries in a single downward IPC. */
struct procd_batch {
    uint32_t objs[4];
    uint32_t idx[4];
    unsigned len;
};

static void flush_procd_batch(struct procd_batch *b, uint32_t pid, uint64_t *words)
{
    if (b->len == 0) {
        return;
    }
    uint32_t objs[4] = { 0 };
    uint64_t out[4] = { 0 };
    for (unsigned i = 0; i < b->len; i++) {
        objs[i] = b->objs[i];
    }
    e_ops->poll_procd_batch(e_ctx, pid, objs, out);
    for (unsigned i = 0; i < b->len; i++) {
        uint64_t ev = out[i];
        if ((ev & FASTIX_POLLIN) != 0) {
            ev |= FASTIX_POLLRDNORM;
        }
        if ((ev & FASTIX_POLLOUT) != 0) {
            ev |= FASTIX_POLLWRNORM;
        }
        words[b->idx[i]] = ev;
    }
    b->len = 0;
}

static void add_procd_query(struct procd_batch *b, uint32_t pid, uint32_t obj, uint32_t idx,
                            uint64_t *words)
{
    b->objs[b->len] = obj;
    b->idx[b->len] = idx;
    b->len++;
    if (b->len == 4u) {
        flush_procd_batch(b, pid, words);
    }
}

/* ---- epoll_create1 / epoll_ctl / release ---- */

int64_t epoll_create1_op(uint32_t slot, uint32_t pid, uint32_t flags)
{
    if ((flags & ~FASTIX_O_CLOEXEC) != 0) {
        return -FASTIX_EINVAL;
    }
    struct epoll_inst *ep = NULL;
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_EPOLLS; i++) {
        if (!ep_insts[i].active) {
            ep = &ep_insts[i];
            break;
        }
    }
    if (ep == NULL) {
        return -FASTIX_ENFILE;
    }
    memset(ep_watches[ep->idx], 0, sizeof(ep_watches[ep->idx]));
    ep->active = true;
    ep->count = 0;
    active_epolls++;
    uint32_t obj = ep_obj_make(ep->idx, ep->gen);
    int64_t fd = e_ops->install_fd(e_ctx, slot, pid, obj, FASTIX_O_RDWR | flags);
    if (fd < 0) {
        ep->active = false;
        active_epolls--;
    }
    return fd;
}

void epoll_on_release(uint32_t ep_obj)
{
    struct epoll_inst *ep = ep_lookup(ep_obj);
    if (ep == NULL) {
        return;
    }
    if (total_watches >= ep->count) {
        total_watches -= ep->count;
    }
    ep->count = 0;
    ep->active = false;
    ep->gen = (ep->gen + 1u) & FASTIX_NET_OBJ_GEN_MASK;
    if (ep->gen == 0) {
        ep->gen = 1u;
    }
    if (active_epolls > 0) {
        active_epolls--;
    }
}

static void drop_watch(struct epoll_inst *ep, struct epoll_watch *w)
{
    w->used = false;
    ep->count--;
    total_watches--;
}

/* True if the watch's FD number still names the object it was added for. */
static bool watch_is_current(const struct epoll_watch *w, uint32_t entry)
{
    return entry != 0 && fastix_fdexp_owner(entry) == w->owner &&
           fastix_fdexp_index(entry) == w->obj;
}

/* The watch for `fd`, whose FD table entry is `entry`. A watch left from a closed FD that had the
 * same number is removed first, as close() does on Linux. */
static struct epoll_watch *find_watch(struct epoll_inst *ep, int32_t fd, uint32_t entry)
{
    struct epoll_watch *tab = ep_watches[ep->idx];
    for (uint32_t i = 0; i < FASTIX_EPOLL_MAX_WATCH; i++) {
        if (tab[i].used && tab[i].fd == fd) {
            if (watch_is_current(&tab[i], entry)) {
                return &tab[i];
            }
            drop_watch(ep, &tab[i]);
            return NULL;
        }
    }
    return NULL;
}

/* True if `ep` watches the epoll object `obj` (0 = any epoll object). */
static bool watches_epoll(const struct epoll_inst *ep, uint32_t obj)
{
    const struct epoll_watch *tab = ep_watches[ep->idx];
    for (uint32_t i = 0; ep->count > 0 && i < FASTIX_EPOLL_MAX_WATCH; i++) {
        if (tab[i].used && tab[i].owner == FASTIX_OWNER_NETD && net_obj_is_epoll(tab[i].obj) &&
            (obj == 0 || tab[i].obj == obj)) {
            return true;
        }
    }
    return false;
}

/* One level of nesting only, so a readiness check never recurses or loops. */
static int64_t check_nesting(const struct epoll_inst *ep, uint32_t target_obj)
{
    const struct epoll_inst *t = ep_lookup(target_obj);
    if (t == NULL || t == ep) {
        return -FASTIX_EINVAL;
    }
    if (watches_epoll(t, 0)) {
        return -FASTIX_ELOOP;
    }
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_EPOLLS; i++) {
        if (ep_insts[i].active && watches_epoll(&ep_insts[i], ep_obj_make(ep->idx, ep->gen))) {
            return -FASTIX_ELOOP;
        }
    }
    return 0;
}

static int64_t ctl_add(struct epoll_inst *ep, int32_t fd, uint32_t entry,
                       const struct fastix_epoll_event *ev)
{
    if (find_watch(ep, fd, entry) != NULL) {
        return -FASTIX_EEXIST;
    }
    if (fastix_fdexp_owner(entry) == FASTIX_OWNER_NETD &&
        net_obj_is_epoll(fastix_fdexp_index(entry))) {
        int64_t err = check_nesting(ep, fastix_fdexp_index(entry));
        if (err != 0) {
            return err;
        }
    }
    struct epoll_watch *tab = ep_watches[ep->idx];
    for (uint32_t i = 0; i < FASTIX_EPOLL_MAX_WATCH; i++) {
        if (!tab[i].used) {
            tab[i] = (struct epoll_watch){
                .used = true,
                .enabled = true,
                .fd = fd,
                .owner = fastix_fdexp_owner(entry),
                .obj = fastix_fdexp_index(entry),
                .events = ev->events | ALWAYS_EVENTS,
                .last_revents = 0,
                .data = ev->data,
            };
            ep->count++;
            total_watches++;
            return 0;
        }
    }
    return -FASTIX_ENOSPC;
}

int64_t epoll_ctl_op(uint32_t slot, uint32_t ep_obj, int32_t epfd, int32_t op, int32_t fd,
                     const struct fastix_epoll_event *ev)
{
    struct epoll_inst *ep = ep_lookup(ep_obj);
    if (ep == NULL) {
        return -FASTIX_EINVAL;
    }
    if (fd == epfd || fd < 0) {
        return fd < 0 ? -FASTIX_EBADF : -FASTIX_EINVAL;
    }
    uint32_t entry = e_ops->read_fdexp(e_ctx, slot, fd);
    if (entry == 0) {
        return -FASTIX_EBADF;
    }
    if (op == FASTIX_EPOLL_CTL_DEL) {
        struct epoll_watch *w = find_watch(ep, fd, entry);
        if (w == NULL) {
            return -FASTIX_ENOENT;
        }
        drop_watch(ep, w);
        return 0;
    }
    if (ev == NULL) {
        return -FASTIX_EFAULT;
    }
    if (op == FASTIX_EPOLL_CTL_ADD) {
        return ctl_add(ep, fd, entry, ev);
    }
    if (op == FASTIX_EPOLL_CTL_MOD) {
        struct epoll_watch *w = find_watch(ep, fd, entry);
        if (w == NULL) {
            return -FASTIX_ENOENT;
        }
        w->events = ev->events | ALWAYS_EVENTS;
        w->data = ev->data;
        w->enabled = true;
        w->last_revents = 0; /* re-arm edge-triggered / oneshot */
        return 0;
    }
    return -FASTIX_EINVAL;
}

/* ---- epoll_wait & ppoll scans ---- */

static uint64_t scan_buf[FASTIX_POLL_MAX_FDS];
static uint64_t nested_buf[FASTIX_EPOLL_MAX_WATCH];

/* Fills words[i] with the ready word of every armed watch (0 for the others). */
static void query_watches(uint32_t slot, uint32_t pid, struct epoll_inst *ep, uint64_t *words,
                          bool nested)
{
    struct epoll_watch *tab = ep_watches[ep->idx];
    struct procd_batch batch = { .len = 0 };
    for (uint32_t i = 0; i < FASTIX_EPOLL_MAX_WATCH; i++) {
        words[i] = 0;
        struct epoll_watch *w = &tab[i];
        if (!w->used) {
            continue;
        }
        if (!watch_is_current(w, e_ops->read_fdexp(e_ctx, slot, w->fd))) {
            drop_watch(ep, w); /* the FD was closed or replaced */
            continue;
        }
        if (!w->enabled) {
            continue;
        }
        if (w->owner == FASTIX_OWNER_PROCD) {
            add_procd_query(&batch, pid, w->obj, i, words);
        } else {
            words[i] = poll_local_owner(slot, pid, w->owner, w->obj, nested);
        }
    }
    flush_procd_batch(&batch, pid, words);
}

static uint32_t watch_revents(const struct epoll_watch *w, uint64_t word)
{
    return fastix_ready_events(word) & ((w->events & WATCH_MASK) | ALWAYS_EVENTS);
}

/*
 * Events to report now (0 = none). An EPOLLET watch reports when an event is newly on, and also
 * when data or space arrived since the last report while the event never looked off to us.
 */
static uint32_t watch_report(const struct epoll_watch *w, uint64_t word)
{
    if (!w->used || !w->enabled) {
        return 0;
    }
    uint32_t rev = watch_revents(w, word);
    if ((w->events & FASTIX_EPOLLET) == 0) {
        return rev;
    }
    bool fresh = (rev & ~w->last_revents) != 0 ||
                 ((rev & IN_EVENTS) != 0 && fastix_ready_in_seq(word) != w->last_in) ||
                 ((rev & OUT_EVENTS) != 0 && fastix_ready_out_seq(word) != w->last_out);
    return fresh ? rev : 0;
}

static void watch_delivered(struct epoll_watch *w, uint32_t rev, uint64_t word)
{
    if ((w->events & FASTIX_EPOLLONESHOT) != 0) {
        w->enabled = false;
    }
    w->last_revents = rev;
    w->last_in = fastix_ready_in_seq(word);
    w->last_out = fastix_ready_out_seq(word);
}

/* An epoll FD is readable while epoll_wait() on it would return an event. The sum of the inner
 * counters changes with every new event, so an outer EPOLLET watch sees it too. */
static uint64_t nested_ready(uint32_t slot, uint32_t pid, uint32_t ep_obj)
{
    struct epoll_inst *ep = ep_lookup(ep_obj);
    if (ep == NULL) {
        return FASTIX_POLLERR;
    }
    query_watches(slot, pid, ep, nested_buf, true);
    uint32_t seq = 0, mask = 0;
    for (uint32_t i = 0; i < FASTIX_EPOLL_MAX_WATCH; i++) {
        seq += fastix_ready_in_seq(nested_buf[i]) + fastix_ready_out_seq(nested_buf[i]);
        if (watch_report(&ep_watches[ep->idx][i], nested_buf[i]) != 0) {
            mask = FASTIX_POLLIN | FASTIX_POLLRDNORM;
        }
    }
    return fastix_ready_make(mask, seq, 0);
}

int64_t epoll_wait_op(uint32_t slot, uint32_t pid, uint32_t ep_obj, struct fastix_epoll_event *out,
                      uint32_t maxevents)
{
    struct epoll_inst *ep = ep_lookup(ep_obj);
    if (ep == NULL || maxevents == 0) {
        return -FASTIX_EINVAL;
    }
    query_watches(slot, pid, ep, scan_buf, false);
    struct epoll_watch *tab = ep_watches[ep->idx];
    uint32_t n = 0;
    uint32_t start = ep->cursor % FASTIX_EPOLL_MAX_WATCH;
    for (uint32_t step = 0; step < FASTIX_EPOLL_MAX_WATCH; step++) {
        uint32_t i = (start + step) % FASTIX_EPOLL_MAX_WATCH;
        struct epoll_watch *w = &tab[i];
        uint32_t report = watch_report(w, scan_buf[i]);
        if (report == 0) {
            /* Events that went off must fire again when they come back on. */
            w->last_revents &= watch_revents(w, scan_buf[i]);
            continue;
        }
        if (n >= maxevents) {
            ep->cursor = i;
            return (int64_t)n;
        }
        out[n++] = (struct fastix_epoll_event){ .events = report, .data = w->data };
        watch_delivered(w, report, scan_buf[i]);
    }
    ep->cursor = 0;
    return (int64_t)n;
}

int64_t poll_scan_op(uint32_t slot, uint32_t pid, struct fastix_pollfd *fds, uint32_t nfds)
{
    if (nfds > FASTIX_POLL_MAX_FDS) {
        return -FASTIX_EINVAL;
    }
    struct procd_batch batch = { .len = 0 };
    for (uint32_t i = 0; i < nfds; i++) {
        scan_buf[i] = 0;
        fds[i].revents = 0;
        if (fds[i].fd < 0) {
            continue;
        }
        uint32_t entry = e_ops->read_fdexp(e_ctx, slot, fds[i].fd);
        if (entry == 0) {
            scan_buf[i] = FASTIX_POLLNVAL;
            continue;
        }
        uint32_t own = fastix_fdexp_owner(entry);
        uint32_t obj = fastix_fdexp_index(entry);
        if (own == FASTIX_OWNER_PROCD) {
            add_procd_query(&batch, pid, obj, i, scan_buf);
        } else {
            scan_buf[i] = poll_local_owner(slot, pid, own, obj, false);
        }
    }
    flush_procd_batch(&batch, pid, scan_buf);
    uint32_t ready = 0;
    for (uint32_t i = 0; i < nfds; i++) {
        if (fds[i].fd < 0) {
            continue;
        }
        uint32_t mask =
            ((uint32_t)(uint16_t)fds[i].events & WATCH_MASK) | ALWAYS_EVENTS | FASTIX_POLLNVAL;
        uint32_t rev = fastix_ready_events(scan_buf[i]) & mask;
        fds[i].revents = (int16_t)rev;
        if (rev != 0) {
            ready++;
        }
    }
    return (int64_t)ready;
}

struct epoll_stats epoll_get_stats(void)
{
    return (struct epoll_stats){ .active_epolls = active_epolls, .total_watches = total_watches };
}
