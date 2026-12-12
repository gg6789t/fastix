/*
 * unix.c - AF_UNIX socket lifecycle, bind/listen/accept/connect, getsockname/getpeername,
 * shutdown, sockopts, ioctl, readiness, and SCM_RIGHTS cycle GC (see unix.h).
 */
#include <stddef.h>
#include <stdint.h>

#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/time_abi.h>
#include <fastix/vfs_proto.h>
#include <libos/mem.h>

#include "unix_internal.h"

struct unix_sock u_socks[FASTIX_NETD_MAX_SOCKS];
struct unix_pkt u_pkts[FASTIX_NETD_MAX_SOCKS][UNIX_PKT_CAP];
uint8_t u_rx_bufs[FASTIX_NETD_MAX_SOCKS][UNIX_BUF_CAP];
const struct unix_ops *u_ops;
void *u_ctx;
uint32_t u_active_socks;
uint32_t u_inflight_pins;
uint32_t u_inflight_net_pins;
uint32_t u_gc_broken;

void unix_init(const struct unix_ops *ops, void *ctx)
{
    memset(u_socks, 0, sizeof(u_socks));
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_SOCKS; i++) {
        u_socks[i].idx = i;
        u_socks[i].gen = 1u;
        u_socks[i].peer = -1;
        u_socks[i].listener = -1;
    }
    u_ops = ops;
    u_ctx = ctx;
    u_active_socks = 0;
    u_inflight_pins = 0;
    u_inflight_net_pins = 0;
    u_gc_broken = 0;
}

static bool valid_type(uint32_t t)
{
    return t == FASTIX_SOCK_STREAM || t == FASTIX_SOCK_DGRAM || t == FASTIX_SOCK_SEQPACKET;
}

static uint32_t type_to_fdflags(uint32_t type_flags)
{
    uint32_t fl = FASTIX_O_RDWR;
    if ((type_flags & FASTIX_SOCK_NONBLOCK) != 0) {
        fl |= FASTIX_O_NONBLOCK;
    }
    if ((type_flags & FASTIX_SOCK_CLOEXEC) != 0) {
        fl |= FASTIX_O_CLOEXEC;
    }
    return fl;
}

static struct unix_sock *alloc_sock(uint32_t sock_type)
{
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_SOCKS; i++) {
        if (u_socks[i].state == UST_FREE) {
            uint32_t gen = u_socks[i].gen;
            memset(&u_socks[i], 0, sizeof(u_socks[i]));
            u_socks[i].idx = i;
            u_socks[i].gen = gen;
            u_socks[i].state = UST_UNBOUND;
            u_socks[i].sock_type = sock_type;
            u_socks[i].peer = -1;
            u_socks[i].listener = -1;
            u_socks[i].sndbuf = (int32_t)UNIX_BUF_CAP;
            u_socks[i].rcvbuf = (int32_t)UNIX_BUF_CAP;
            u_active_socks++;
            return &u_socks[i];
        }
    }
    return NULL;
}

struct unix_sock *unix_lookup(uint32_t obj)
{
    uint32_t idx = fastix_net_obj_slot(obj);
    uint32_t gen = fastix_net_obj_gen(obj);
    if (idx >= FASTIX_NETD_MAX_SOCKS) {
        return NULL;
    }
    struct unix_sock *s = &u_socks[idx];
    return (s->state != UST_FREE && s->gen == gen) ? s : NULL;
}

void unix_wake(uint32_t idx, uint32_t events)
{
    u_socks[idx].in_seq += (events & UNIX_EV_IN) != 0 ? 1u : 0u;
    u_socks[idx].out_seq += (events & UNIX_EV_OUT) != 0 ? 1u : 0u;
    unix_wake_waiters(idx, events);
}

void unix_wake_waiters(uint32_t idx, uint32_t events)
{
    if (u_ops != NULL && u_ops->wake_sock != NULL) {
        u_ops->wake_sock(u_ctx, idx, events);
    }
}

void unix_park_set(struct unix_park *pk, uint32_t idx, uint32_t ev, uint64_t timeout_ns)
{
    if (pk == NULL) {
        return;
    }
    pk->park = true;
    pk->sock_idx = idx;
    pk->want_events = ev;
    pk->deadline_ns = 0;
    if (timeout_ns != 0 && u_ops != NULL && u_ops->now_ns != NULL) {
        pk->deadline_ns = u_ops->now_ns(u_ctx) + timeout_ns;
    }
}

void unix_unpin_pkt(struct unix_pkt *p)
{
    if (p->n_rights == 0) {
        return;
    }
    uint32_t pins[UNIX_MAX_RIGHTS];
    unsigned n = p->n_rights;
    for (unsigned i = 0; i < n; i++) {
        pins[i] = p->rights[i].pin_id;
        if (p->rights[i].is_net_sock && u_inflight_net_pins > 0) {
            u_inflight_net_pins--;
        }
        if (u_inflight_pins > 0) {
            u_inflight_pins--;
        }
    }
    p->n_rights = 0;
    if (u_ops != NULL && u_ops->unpin_fds != NULL) {
        u_ops->unpin_fds(u_ctx, pins, n);
    }
}

void unix_drain_rx(struct unix_sock *s)
{
    while (s->pkt_len > 0) {
        struct unix_pkt *p = &u_pkts[s->idx][s->pkt_tail];
        s->pkt_tail = (s->pkt_tail + 1u) % UNIX_PKT_CAP;
        s->pkt_len--;
        unix_unpin_pkt(p);
    }
    s->rx_head = 0;
    s->rx_tail = 0;
    s->rx_used = 0;
}

void unix_reclaim_sock(struct unix_sock *s)
{
    if (s->state == UST_FREE) {
        return;
    }
    enum unix_state prev = s->state;
    s->state = UST_FREE;
    s->gen = (s->gen + 1u) & FASTIX_NET_OBJ_GEN_MASK;
    if (s->gen == 0) {
        s->gen = 1u;
    }
    if (u_active_socks > 0) {
        u_active_socks--;
    }
    if (prev == UST_LISTENING) {
        while (s->backlog_len > 0) {
            uint32_t ci = s->backlog[s->backlog_tail];
            s->backlog_tail = (s->backlog_tail + 1u) % UNIX_MAX_BACKLOG;
            s->backlog_len--;
            u_socks[ci].in_backlog = false;
            u_socks[ci].listener = -1;
            unix_reclaim_sock(&u_socks[ci]);
        }
    }
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_SOCKS; i++) {
        struct unix_sock *o = &u_socks[i];
        if (o->state != UST_FREE && o->peer == (int32_t)s->idx) {
            o->peer = -1;
            if (o->sock_type != FASTIX_SOCK_DGRAM && o->state == UST_CONNECTED) {
                o->state = UST_CLOSED;
            }
            unix_wake(o->idx, UNIX_EV_IN | UNIX_EV_OUT | UNIX_EV_HUP);
        }
    }
    unix_drain_rx(s);
    unix_wake(s->idx, UNIX_EV_IN | UNIX_EV_OUT | UNIX_EV_HUP);
}

void unix_on_release(uint32_t obj)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s != NULL) {
        s->released = true;
        unix_reclaim_sock(s);
    }
}

/* ---- SCM_RIGHTS cycle GC (Linux/BSD mark-and-sweep over in-flight socket pins) ---- */

static void gc_collect_counts(uint32_t inflight[FASTIX_NETD_MAX_SOCKS],
                              uint32_t sample_pin[FASTIX_NETD_MAX_SOCKS])
{
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_SOCKS; i++) {
        struct unix_sock *s = &u_socks[i];
        if (s->state == UST_FREE) {
            continue;
        }
        for (uint32_t k = 0; k < s->pkt_len; k++) {
            const struct unix_pkt *p = &u_pkts[i][(s->pkt_tail + k) % UNIX_PKT_CAP];
            for (unsigned r = 0; r < p->n_rights; r++) {
                if (p->rights[r].is_net_sock && p->rights[r].net_sock_idx < FASTIX_NETD_MAX_SOCKS) {
                    uint32_t ti = p->rights[r].net_sock_idx;
                    inflight[ti]++;
                    sample_pin[ti] = p->rights[r].pin_id;
                }
            }
        }
    }
}

static bool gc_propagate_step(bool reach[FASTIX_NETD_MAX_SOCKS])
{
    bool changed = false;
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_SOCKS; i++) {
        struct unix_sock *s = &u_socks[i];
        if (s->state == UST_FREE || !reach[i]) {
            continue;
        }
        for (uint32_t k = 0; k < s->pkt_len; k++) {
            const struct unix_pkt *p = &u_pkts[i][(s->pkt_tail + k) % UNIX_PKT_CAP];
            for (unsigned r = 0; r < p->n_rights; r++) {
                uint32_t ti = p->rights[r].net_sock_idx;
                if (p->rights[r].is_net_sock && ti < FASTIX_NETD_MAX_SOCKS && !reach[ti]) {
                    reach[ti] = true;
                    changed = true;
                }
            }
        }
        if (s->state == UST_LISTENING) {
            for (uint32_t k = 0; k < s->backlog_len; k++) {
                uint32_t ci = s->backlog[(s->backlog_tail + k) % UNIX_MAX_BACKLOG];
                if (!reach[ci]) {
                    reach[ci] = true;
                    changed = true;
                }
            }
        }
    }
    return changed;
}

void unix_gc(void)
{
    if (u_inflight_net_pins == 0 || u_ops == NULL || u_ops->pin_refs == NULL) {
        return;
    }
    uint32_t inflight[FASTIX_NETD_MAX_SOCKS] = { 0 };
    uint32_t sample_pin[FASTIX_NETD_MAX_SOCKS] = { 0 };
    bool reach[FASTIX_NETD_MAX_SOCKS] = { false };
    gc_collect_counts(inflight, sample_pin);
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_SOCKS; i++) {
        if (u_socks[i].state == UST_FREE || u_socks[i].in_backlog) {
            continue;
        }
        if (inflight[i] == 0 || u_ops->pin_refs(u_ctx, sample_pin[i]) > inflight[i]) {
            reach[i] = true;
        }
    }
    while (gc_propagate_step(reach)) {
    }
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_SOCKS; i++) {
        if (u_socks[i].state != UST_FREE && inflight[i] > 0 && !reach[i]) {
            u_gc_broken++;
            unix_drain_rx(&u_socks[i]);
        }
    }
}

/* ---- socket creation ---- */

int64_t unix_socket(const struct unix_caller *c, uint32_t type_flags, uint32_t proto)
{
    uint32_t stype = type_flags & FASTIX_SOCK_TYPE_MASK;
    uint32_t extra =
        type_flags & ~(FASTIX_SOCK_TYPE_MASK | FASTIX_SOCK_NONBLOCK | FASTIX_SOCK_CLOEXEC);
    if (!valid_type(stype) || extra != 0) {
        return -FASTIX_EINVAL;
    }
    if (proto != 0) {
        return -FASTIX_EPROTONOSUPPORT;
    }
    struct unix_sock *s = alloc_sock(stype);
    if (s == NULL) {
        return -FASTIX_ENFILE;
    }
    uint32_t obj = fastix_net_obj_make(s->idx, s->gen);
    int64_t fd = u_ops->install_fd(u_ctx, c->slot, c->pid, obj, type_to_fdflags(type_flags));
    if (fd < 0) {
        unix_reclaim_sock(s);
    }
    return fd;
}

int64_t unix_socketpair(const struct unix_caller *c, uint32_t type_flags, uint32_t proto,
                        int32_t out_fds[2])
{
    uint32_t stype = type_flags & FASTIX_SOCK_TYPE_MASK;
    uint32_t extra =
        type_flags & ~(FASTIX_SOCK_TYPE_MASK | FASTIX_SOCK_NONBLOCK | FASTIX_SOCK_CLOEXEC);
    if (!valid_type(stype) || extra != 0) {
        return -FASTIX_EINVAL;
    }
    if (proto != 0) {
        return -FASTIX_EPROTONOSUPPORT;
    }
    struct unix_sock *s0 = alloc_sock(stype);
    struct unix_sock *s1 = s0 != NULL ? alloc_sock(stype) : NULL;
    if (s0 == NULL || s1 == NULL) {
        if (s0 != NULL) {
            unix_reclaim_sock(s0);
        }
        return -FASTIX_ENFILE;
    }
    s0->state = UST_CONNECTED;
    s1->state = UST_CONNECTED;
    s0->peer = (int32_t)s1->idx;
    s1->peer = (int32_t)s0->idx;
    s0->peercred = (struct fastix_ucred){ (int32_t)c->pid, c->uid, c->gid };
    s1->peercred = s0->peercred;
    s0->has_peercred = true;
    s1->has_peercred = true;
    uint32_t fl = type_to_fdflags(type_flags);
    int64_t fd0 =
        u_ops->install_fd(u_ctx, c->slot, c->pid, fastix_net_obj_make(s0->idx, s0->gen), fl);
    if (fd0 < 0) {
        unix_reclaim_sock(s0);
        unix_reclaim_sock(s1);
        return fd0;
    }
    int64_t fd1 =
        u_ops->install_fd(u_ctx, c->slot, c->pid, fastix_net_obj_make(s1->idx, s1->gen), fl);
    if (fd1 < 0) {
        unix_reclaim_sock(s1);
        return fd1;
    }
    out_fds[0] = (int32_t)fd0;
    out_fds[1] = (int32_t)fd1;
    return 0;
}

/* ---- addressing helpers ---- */

static int parse_addr(const uint8_t *addr, uint32_t alen, enum unix_addr_kind *kind,
                      uint8_t out_path[FASTIX_UNIX_PATH_MAX + 1u], uint32_t *out_len)
{
    if (addr == NULL || alen < 2u || alen > FASTIX_NET_ADDR_MAX) {
        return -FASTIX_EINVAL;
    }
    uint16_t fam = 0;
    memcpy(&fam, addr, 2u);
    if (fam != FASTIX_AF_UNIX) {
        return -FASTIX_EAFNOSUPPORT;
    }
    uint32_t plen = alen - 2u;
    if (plen > FASTIX_UNIX_PATH_MAX) {
        plen = FASTIX_UNIX_PATH_MAX;
    }
    if (plen == 0) {
        *kind = UADDR_NONE;
        *out_len = 0;
        return 0;
    }
    if (addr[2] == 0) {
        *kind = UADDR_ABSTRACT;
        memcpy(out_path, addr + 2, plen);
        *out_len = plen;
        return 0;
    }
    uint32_t n = 0;
    while (n < plen && addr[2u + n] != 0) {
        out_path[n] = addr[2u + n];
        n++;
    }
    out_path[n] = 0;
    *kind = UADDR_FS;
    *out_len = n + 1u;
    return 0;
}

static struct unix_sock *find_abstract(const uint8_t *path, uint32_t len)
{
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_SOCKS; i++) {
        struct unix_sock *s = &u_socks[i];
        if (s->state != UST_FREE && s->addr_kind == UADDR_ABSTRACT && s->addr_len == len &&
            memcmp(s->addr_path, path, len) == 0) {
            return s;
        }
    }
    return NULL;
}

struct unix_sock *unix_find_bound(const struct unix_caller *c, const uint8_t *addr, uint32_t alen,
                                  int64_t *err_out)
{
    enum unix_addr_kind kind = UADDR_NONE;
    uint8_t path[FASTIX_UNIX_PATH_MAX + 1u];
    uint32_t plen = 0;
    int err = parse_addr(addr, alen, &kind, path, &plen);
    if (err != 0) {
        *err_out = err;
        return NULL;
    }
    if (kind == UADDR_NONE) {
        *err_out = -FASTIX_EINVAL;
        return NULL;
    }
    if (kind == UADDR_ABSTRACT) {
        struct unix_sock *t = find_abstract(path, plen);
        *err_out = t != NULL ? 0 : -FASTIX_ECONNREFUSED;
        return t;
    }
    uint64_t key = 0;
    int64_t r = u_ops->resolve_path(u_ctx, c->slot, c->pid, (const char *)path, &key);
    if (r < 0) {
        *err_out = r;
        return NULL;
    }
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_SOCKS; i++) {
        struct unix_sock *s = &u_socks[i];
        if (s->state != UST_FREE && s->addr_kind == UADDR_FS && s->fs_key == key) {
            *err_out = 0;
            return s;
        }
    }
    *err_out = -FASTIX_ECONNREFUSED;
    return NULL;
}

void unix_format_addr(const struct unix_sock *s, uint8_t *out, uint32_t *out_len)
{
    if (out == NULL || out_len == NULL) {
        return;
    }
    uint32_t cap = *out_len;
    if (s->addr_kind == UADDR_NONE) {
        uint16_t fam = FASTIX_AF_UNIX;
        if (cap >= 2u) {
            memcpy(out, &fam, 2u);
        }
        *out_len = 2u;
        return;
    }
    uint8_t tmp[FASTIX_NET_ADDR_MAX];
    uint16_t fam = FASTIX_AF_UNIX;
    memcpy(tmp, &fam, 2u);
    memcpy(tmp + 2u, s->addr_path, s->addr_len);
    uint32_t total = 2u + s->addr_len;
    uint32_t cp = total < cap ? total : cap;
    if (cp > 0) {
        memcpy(out, tmp, cp);
    }
    *out_len = total;
}

/* ---- bind / listen / accept / connect / names / shutdown ---- */

int64_t unix_bind(const struct unix_caller *c, uint32_t obj, const uint8_t *addr, uint32_t alen)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return -FASTIX_EBADF;
    }
    if (s->addr_kind != UADDR_NONE) {
        return -FASTIX_EINVAL;
    }
    enum unix_addr_kind kind = UADDR_NONE;
    uint8_t path[FASTIX_UNIX_PATH_MAX + 1u];
    uint32_t plen = 0;
    int err = parse_addr(addr, alen, &kind, path, &plen);
    if (err != 0) {
        return err;
    }
    if (kind == UADDR_NONE) {
        /* Autobind into abstract namespace. */
        static const char hex[] = "0123456789abcdef";
        uint32_t tag = (s->gen << 8) | s->idx;
        path[0] = 0;
        for (unsigned i = 0; i < 5u; i++) {
            path[1u + i] = (uint8_t)hex[(tag >> (i * 4u)) & 0xFu];
        }
        kind = UADDR_ABSTRACT;
        plen = 6u;
    }
    if (kind == UADDR_ABSTRACT) {
        if (find_abstract(path, plen) != NULL) {
            return -FASTIX_EADDRINUSE;
        }
    } else {
        uint64_t key = 0;
        int64_t r = u_ops->bind_path(u_ctx, c->slot, c->pid, (const char *)path, &key);
        if (r < 0) {
            return r;
        }
        s->fs_key = key;
    }
    s->addr_kind = kind;
    s->addr_len = plen;
    memcpy(s->addr_path, path, plen);
    s->bound_cred = (struct fastix_ucred){ (int32_t)c->pid, c->uid, c->gid };
    if (s->state == UST_UNBOUND) {
        s->state = UST_BOUND;
    }
    return 0;
}

int64_t unix_listen(const struct unix_caller *c, uint32_t obj, int32_t backlog)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return -FASTIX_EBADF;
    }
    if (s->sock_type == FASTIX_SOCK_DGRAM) {
        return -FASTIX_EOPNOTSUPP;
    }
    if (s->state != UST_BOUND && s->state != UST_LISTENING) {
        return -FASTIX_EINVAL;
    }
    uint32_t b = backlog <= 0 ? 1u : (uint32_t)backlog;
    s->backlog_max = b > UNIX_MAX_BACKLOG ? UNIX_MAX_BACKLOG : b;
    s->bound_cred = (struct fastix_ucred){ (int32_t)c->pid, c->uid, c->gid };
    s->state = UST_LISTENING;
    return 0;
}

int64_t unix_accept(const struct unix_caller *c, uint32_t obj, uint32_t flags, uint8_t *out_addr,
                    uint32_t *out_alen, struct unix_park *pk)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return -FASTIX_EBADF;
    }
    if ((flags & ~(FASTIX_SOCK_NONBLOCK | FASTIX_SOCK_CLOEXEC)) != 0 || s->state != UST_LISTENING) {
        return -FASTIX_EINVAL;
    }
    if (s->backlog_len == 0) {
        if (c->nonblock) {
            return -FASTIX_EAGAIN;
        }
        unix_park_set(pk, s->idx, UNIX_EV_IN, s->rcvtimeo_ns);
        return -FASTIX_EAGAIN;
    }
    uint32_t ci = s->backlog[s->backlog_tail];
    struct unix_sock *child = &u_socks[ci];
    uint32_t cobj = fastix_net_obj_make(child->idx, child->gen);
    int64_t fd = u_ops->install_fd(u_ctx, c->slot, c->pid, cobj, type_to_fdflags(flags));
    if (fd < 0) {
        return fd;
    }
    s->backlog_tail = (s->backlog_tail + 1u) % UNIX_MAX_BACKLOG;
    s->backlog_len--;
    child->in_backlog = false;
    child->listener = -1;
    if (child->peer >= 0) {
        unix_format_addr(&u_socks[child->peer], out_addr, out_alen);
    } else if (out_alen != NULL) {
        *out_alen = 0;
    }
    unix_wake(s->idx, UNIX_EV_OUT);
    return fd;
}

static int64_t connect_dgram(struct unix_sock *s, const struct unix_caller *c, const uint8_t *addr,
                             uint32_t alen)
{
    if (addr != NULL && alen >= 2u) {
        uint16_t fam = 0;
        memcpy(&fam, addr, 2u);
        if (fam == FASTIX_AF_UNSPEC) {
            s->peer = -1;
            s->state = s->addr_kind != UADDR_NONE ? UST_BOUND : UST_UNBOUND;
            return 0;
        }
    }
    int64_t err = 0;
    struct unix_sock *t = unix_find_bound(c, addr, alen, &err);
    if (t == NULL) {
        return err;
    }
    if (t->sock_type != FASTIX_SOCK_DGRAM) {
        return -FASTIX_EPROTOTYPE;
    }
    s->peer = (int32_t)t->idx;
    s->state = UST_CONNECTED;
    return 0;
}

static void pair_connect_child(struct unix_sock *s, struct unix_sock *t, struct unix_sock *child,
                               const struct unix_caller *c)
{
    child->state = UST_CONNECTED;
    child->in_backlog = true;
    child->listener = (int32_t)t->idx;
    child->peer = (int32_t)s->idx;
    child->addr_kind = t->addr_kind;
    child->fs_key = t->fs_key;
    child->addr_len = t->addr_len;
    memcpy(child->addr_path, t->addr_path, t->addr_len);
    child->peercred = (struct fastix_ucred){ (int32_t)c->pid, c->uid, c->gid };
    child->has_peercred = true;
    s->peer = (int32_t)child->idx;
    s->peercred = t->bound_cred;
    s->has_peercred = true;
    s->state = UST_CONNECTED;
    t->backlog[t->backlog_head] = child->idx;
    t->backlog_head = (t->backlog_head + 1u) % UNIX_MAX_BACKLOG;
    t->backlog_len++;
    unix_wake(t->idx, UNIX_EV_IN);
}

int64_t unix_connect(const struct unix_caller *c, uint32_t obj, const uint8_t *addr, uint32_t alen,
                     struct unix_park *pk)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return -FASTIX_EBADF;
    }
    if (s->sock_type == FASTIX_SOCK_DGRAM) {
        return connect_dgram(s, c, addr, alen);
    }
    if (s->state == UST_CONNECTED) {
        return -FASTIX_EISCONN;
    }
    if (s->state == UST_LISTENING) {
        return -FASTIX_EINVAL;
    }
    int64_t err = 0;
    struct unix_sock *t = unix_find_bound(c, addr, alen, &err);
    if (t == NULL) {
        return err;
    }
    if (t->sock_type != s->sock_type) {
        return -FASTIX_EPROTOTYPE;
    }
    if (t->state != UST_LISTENING) {
        return -FASTIX_ECONNREFUSED;
    }
    if (t->backlog_len >= t->backlog_max) {
        if (c->nonblock) {
            return -FASTIX_EAGAIN;
        }
        unix_park_set(pk, t->idx, UNIX_EV_OUT, s->sndtimeo_ns);
        return -FASTIX_EAGAIN;
    }
    struct unix_sock *child = alloc_sock(s->sock_type);
    if (child == NULL) {
        return -FASTIX_ENFILE;
    }
    pair_connect_child(s, t, child, c);
    return 0;
}

int64_t unix_getsockname(uint32_t obj, uint8_t *out_addr, uint32_t *out_alen)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return -FASTIX_EBADF;
    }
    unix_format_addr(s, out_addr, out_alen);
    return 0;
}

int64_t unix_getpeername(uint32_t obj, uint8_t *out_addr, uint32_t *out_alen)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return -FASTIX_EBADF;
    }
    if (s->peer < 0) {
        return -FASTIX_ENOTCONN;
    }
    unix_format_addr(&u_socks[s->peer], out_addr, out_alen);
    return 0;
}

int64_t unix_shutdown(uint32_t obj, int32_t how)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return -FASTIX_EBADF;
    }
    if (how != FASTIX_SHUT_RD && how != FASTIX_SHUT_WR && how != FASTIX_SHUT_RDWR) {
        return -FASTIX_EINVAL;
    }
    if (how == FASTIX_SHUT_RD || how == FASTIX_SHUT_RDWR) {
        s->shut_rd = true;
        unix_wake(s->idx, UNIX_EV_IN | UNIX_EV_HUP);
        if (s->peer >= 0) {
            unix_wake((uint32_t)s->peer, UNIX_EV_OUT | UNIX_EV_HUP);
        }
    }
    if (how == FASTIX_SHUT_WR || how == FASTIX_SHUT_RDWR) {
        s->shut_wr = true;
        unix_wake(s->idx, UNIX_EV_OUT);
        if (s->peer >= 0) {
            unix_wake((uint32_t)s->peer, UNIX_EV_IN | UNIX_EV_HUP);
        }
    }
    return 0;
}
