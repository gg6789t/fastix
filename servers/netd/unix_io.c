/*
 * unix_io.c - AF_UNIX data & ancillary message I/O (send/recv, SCM_RIGHTS, SCM_CREDENTIALS)
 * for SOCK_STREAM, SOCK_DGRAM, and SOCK_SEQPACKET (see unix.h, unix_internal.h).
 */
#include <stddef.h>
#include <stdint.h>

#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/signal_abi.h>
#include <fastix/time_abi.h>
#include <fastix/vfs_proto.h>
#include <libos/mem.h>

#include "unix_internal.h"

static void rx_push(struct unix_sock *dst, const uint8_t *src, size_t n)
{
    uint8_t *buf = u_rx_bufs[dst->idx];
    size_t first = UNIX_BUF_CAP - dst->rx_head;
    if (first > n) {
        first = n;
    }
    if (first > 0) {
        memcpy(buf + dst->rx_head, src, first);
    }
    if (n > first) {
        memcpy(buf, src + first, n - first);
    }
    dst->rx_head = (dst->rx_head + (uint32_t)n) % UNIX_BUF_CAP;
    dst->rx_used += (uint32_t)n;
}

static void rx_peek(const struct unix_sock *s, uint32_t off, uint8_t *dst, size_t n)
{
    const uint8_t *buf = u_rx_bufs[s->idx];
    uint32_t pos = (s->rx_tail + off) % UNIX_BUF_CAP;
    size_t first = UNIX_BUF_CAP - pos;
    if (first > n) {
        first = n;
    }
    if (first > 0) {
        memcpy(dst, buf + pos, first);
    }
    if (n > first) {
        memcpy(dst + first, buf, n - first);
    }
}

static void rx_drop(struct unix_sock *s, size_t n)
{
    s->rx_tail = (s->rx_tail + (uint32_t)n) % UNIX_BUF_CAP;
    s->rx_used -= (uint32_t)n;
}

/* ---- parse incoming cmsg (SCM_RIGHTS, SCM_CREDENTIALS) ---- */

struct parsed_cmsg {
    bool has_cred;
    struct fastix_ucred cred;
    uint8_t n_rights;
    struct unix_right rights[UNIX_MAX_RIGHTS];
};

static void unpin_list(const struct unix_right *rights, unsigned n)
{
    if (n == 0 || u_ops == NULL || u_ops->unpin_fds == NULL) {
        return;
    }
    uint32_t pins[UNIX_MAX_RIGHTS];
    for (unsigned i = 0; i < n; i++) {
        pins[i] = rights[i].pin_id;
    }
    u_ops->unpin_fds(u_ctx, pins, n);
}

static int64_t parse_rights(const struct unix_caller *c, const uint8_t *pay, uint32_t plen,
                            struct parsed_cmsg *pc)
{
    uint32_t nfds = plen / sizeof(int32_t);
    if (nfds == 0) {
        return 0;
    }
    if (pc->n_rights + nfds > UNIX_MAX_RIGHTS) {
        return -FASTIX_EINVAL;
    }
    for (uint32_t i = 0; i < nfds; i++) {
        int32_t fd = -1;
        memcpy(&fd, pay + i * sizeof(int32_t), sizeof(fd));
        uint32_t own = 0, obj = 0;
        int64_t pin = u_ops->pin_fd(u_ctx, c->slot, c->pid, fd, &own, &obj);
        if (pin < 0) {
            return pin;
        }
        struct unix_right *r = &pc->rights[pc->n_rights++];
        r->pin_id = (uint32_t)pin;
        r->is_net_sock = false;
        r->net_sock_idx = 0;
        if (own == FASTIX_OWNER_NETD) {
            struct unix_sock *ts = unix_lookup(obj);
            if (ts != NULL) {
                r->is_net_sock = true;
                r->net_sock_idx = ts->idx;
            }
        }
    }
    return 0;
}

static int64_t parse_creds(const struct unix_caller *c, const uint8_t *pay, uint32_t plen,
                           struct parsed_cmsg *pc)
{
    if (plen < sizeof(struct fastix_ucred)) {
        return -FASTIX_EINVAL;
    }
    struct fastix_ucred cr;
    memcpy(&cr, pay, sizeof(cr));
    if (c->uid != 0 && ((uint32_t)cr.pid != c->pid || cr.uid != c->uid || cr.gid != c->gid)) {
        return -FASTIX_EPERM;
    }
    pc->has_cred = true;
    pc->cred = cr;
    return 0;
}

static int64_t parse_cmsg(const struct unix_caller *c, const uint8_t *ctrl, uint32_t clen,
                          struct parsed_cmsg *pc)
{
    memset(pc, 0, sizeof(*pc));
    if (ctrl == NULL || clen == 0) {
        return 0;
    }
    uint32_t off = 0;
    while (off + sizeof(struct fastix_cmsghdr) <= clen) {
        struct fastix_cmsghdr hdr;
        memcpy(&hdr, ctrl + off, sizeof(hdr));
        if (hdr.cmsg_len < sizeof(hdr) || hdr.cmsg_len > clen - off) {
            unpin_list(pc->rights, pc->n_rights);
            return -FASTIX_EINVAL;
        }
        const uint8_t *pay = ctrl + off + sizeof(hdr);
        uint32_t plen = hdr.cmsg_len - (uint32_t)sizeof(hdr);
        int64_t err = 0;
        if (hdr.cmsg_level == FASTIX_SOL_SOCKET && hdr.cmsg_type == FASTIX_SCM_RIGHTS) {
            err = parse_rights(c, pay, plen, pc);
        } else if (hdr.cmsg_level == FASTIX_SOL_SOCKET && hdr.cmsg_type == FASTIX_SCM_CREDENTIALS) {
            err = parse_creds(c, pay, plen, pc);
        } else {
            err = -FASTIX_EINVAL;
        }
        if (err < 0) {
            unpin_list(pc->rights, pc->n_rights);
            return err;
        }
        uint32_t step = unix_cmsg_align(hdr.cmsg_len);
        if (step == 0 || step > clen - off) {
            break;
        }
        off += step;
    }
    return 0;
}

/* ---- send ---- */

static void send_sigpipe(const struct unix_caller *c, uint32_t flags)
{
    if ((flags & FASTIX_MSG_NOSIGNAL) == 0 && u_ops != NULL && u_ops->signal_pid != NULL) {
        u_ops->signal_pid(u_ctx, c->pid, c->tid, FASTIX_SIGPIPE);
    }
}

static struct unix_sock *resolve_send_dst(const struct unix_caller *c, struct unix_sock *s,
                                          uint32_t flags, const uint8_t *addr, uint32_t alen,
                                          int64_t *err_out)
{
    if (s->sock_type == FASTIX_SOCK_DGRAM) {
        if (addr != NULL && alen > 0) {
            struct unix_sock *t = unix_find_bound(c, addr, alen, err_out);
            if (t != NULL && t->sock_type != FASTIX_SOCK_DGRAM) {
                *err_out = -FASTIX_EPROTOTYPE;
                return NULL;
            }
            return t;
        }
        if (s->peer < 0) {
            *err_out = -FASTIX_EDESTADDRREQ;
            return NULL;
        }
        return &u_socks[s->peer];
    }
    if (addr != NULL && alen > 0) {
        *err_out = s->state == UST_CONNECTED ? -FASTIX_EISCONN : -FASTIX_EOPNOTSUPP;
        return NULL;
    }
    if (s->shut_wr || s->state == UST_CLOSED) {
        send_sigpipe(c, flags);
        *err_out = -FASTIX_EPIPE;
        return NULL;
    }
    if (s->state != UST_CONNECTED || s->peer < 0) {
        *err_out = -FASTIX_ENOTCONN;
        return NULL;
    }
    struct unix_sock *dst = &u_socks[s->peer];
    if (dst->shut_rd) {
        send_sigpipe(c, flags);
        *err_out = -FASTIX_EPIPE;
        return NULL;
    }
    return dst;
}

static void enqueue_pkt(struct unix_sock *src, struct unix_sock *dst, const struct unix_caller *c,
                        const void *data, size_t take, const struct parsed_cmsg *pc)
{
    bool need_cred = pc->has_cred || dst->passcred;
    bool plain = (src->sock_type == FASTIX_SOCK_STREAM) && !need_cred && pc->n_rights == 0;
    if (plain && dst->pkt_len > 0) {
        uint32_t last = (dst->pkt_head + UNIX_PKT_CAP - 1u) % UNIX_PKT_CAP;
        struct unix_pkt *tp = &u_pkts[dst->idx][last];
        if (!tp->has_cred && tp->n_rights == 0) {
            rx_push(dst, (const uint8_t *)data, take);
            tp->len += (uint32_t)take;
            tp->orig_len += (uint32_t)take;
            return;
        }
    }
    struct unix_pkt *p = &u_pkts[dst->idx][dst->pkt_head];
    memset(p, 0, sizeof(*p));
    p->len = (uint32_t)take;
    p->orig_len = (uint32_t)take;
    if (need_cred) {
        p->has_cred = true;
        p->cred =
            pc->has_cred ? pc->cred : (struct fastix_ucred){ (int32_t)c->pid, c->uid, c->gid };
    }
    if (src->sock_type == FASTIX_SOCK_DGRAM && src->addr_kind != UADDR_NONE) {
        uint32_t fl = FASTIX_NET_ADDR_MAX;
        unix_format_addr(src, p->from_addr, &fl);
        p->from_len = (uint16_t)fl;
    }
    p->n_rights = pc->n_rights;
    for (unsigned i = 0; i < pc->n_rights; i++) {
        p->rights[i] = pc->rights[i];
        u_inflight_pins++;
        if (pc->rights[i].is_net_sock) {
            u_inflight_net_pins++;
        }
    }
    if (take > 0) {
        rx_push(dst, (const uint8_t *)data, take);
    }
    dst->pkt_head = (dst->pkt_head + 1u) % UNIX_PKT_CAP;
    dst->pkt_len++;
}

int64_t unix_send(const struct unix_caller *c, uint32_t obj, const void *data, size_t len,
                  uint32_t flags, const uint8_t *addr, uint32_t alen, const uint8_t *ctrl,
                  uint32_t clen, struct unix_park *pk)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return -FASTIX_EBADF;
    }
    int64_t err = 0;
    struct unix_sock *dst = resolve_send_dst(c, s, flags, addr, alen, &err);
    if (dst == NULL) {
        return err;
    }
    if (s->sock_type != FASTIX_SOCK_STREAM && len > UNIX_BUF_CAP) {
        return -FASTIX_EMSGSIZE;
    }
    if (s->sock_type == FASTIX_SOCK_STREAM && len == 0 && clen == 0) {
        return 0;
    }
    size_t avail = UNIX_BUF_CAP - dst->rx_used;
    bool need_room = (s->sock_type == FASTIX_SOCK_STREAM)
                         ? (avail == 0 && len > 0) || (dst->pkt_len >= UNIX_PKT_CAP)
                         : (avail < len || dst->pkt_len >= UNIX_PKT_CAP);
    if (need_room) {
        if (c->nonblock || (flags & FASTIX_MSG_DONTWAIT) != 0) {
            return -FASTIX_EAGAIN;
        }
        unix_park_set(pk, dst->idx, UNIX_EV_OUT, s->sndtimeo_ns);
        return -FASTIX_EAGAIN;
    }
    struct parsed_cmsg pc;
    err = parse_cmsg(c, ctrl, clen, &pc);
    if (err < 0) {
        return err;
    }
    size_t take = (s->sock_type == FASTIX_SOCK_STREAM && len > avail) ? avail : len;
    enqueue_pkt(s, dst, c, data, take, &pc);
    unix_wake(dst->idx, UNIX_EV_IN);
    return (int64_t)take;
}

/* ---- recv & cmsg emission ---- */

static void emit_cmsg_cred(const struct fastix_ucred *cr, uint8_t *buf, uint32_t cap, uint32_t *pos,
                           uint32_t *out_flags)
{
    uint32_t need = (uint32_t)sizeof(struct fastix_cmsghdr) + (uint32_t)sizeof(*cr);
    if (*pos + need > cap) {
        *out_flags |= FASTIX_MSG_CTRUNC;
        return;
    }
    struct fastix_cmsghdr hdr = {
        .cmsg_len = need,
        .cmsg_level = FASTIX_SOL_SOCKET,
        .cmsg_type = FASTIX_SCM_CREDENTIALS,
    };
    memset(buf + *pos, 0, unix_cmsg_align(need) <= cap - *pos ? unix_cmsg_align(need) : cap - *pos);
    memcpy(buf + *pos, &hdr, sizeof(hdr));
    memcpy(buf + *pos + sizeof(hdr), cr, sizeof(*cr));
    uint32_t step = unix_cmsg_align(need);
    *pos = (*pos + step <= cap) ? (*pos + step) : (*pos + need);
}

static void emit_cmsg_rights(const struct unix_caller *c, const struct unix_pkt *p, uint32_t flags,
                             uint8_t *buf, uint32_t cap, uint32_t *pos, uint32_t *out_flags)
{
    if (p->n_rights == 0) {
        return;
    }
    if (*pos + sizeof(struct fastix_cmsghdr) + sizeof(int32_t) > cap) {
        *out_flags |= FASTIX_MSG_CTRUNC;
        return;
    }
    uint32_t max_fds = (cap - *pos - (uint32_t)sizeof(struct fastix_cmsghdr)) / sizeof(int32_t);
    uint32_t want = p->n_rights;
    if (want > max_fds) {
        want = max_fds;
        *out_flags |= FASTIX_MSG_CTRUNC;
    }
    bool cloexec = (flags & FASTIX_MSG_CMSG_CLOEXEC) != 0;
    int32_t fds[UNIX_MAX_RIGHTS];
    uint32_t got = 0;
    for (uint32_t i = 0; i < want; i++) {
        int64_t nfd = u_ops->install_pinned(u_ctx, c->slot, c->pid, p->rights[i].pin_id, cloexec);
        if (nfd < 0) {
            *out_flags |= FASTIX_MSG_CTRUNC;
            break;
        }
        fds[got++] = (int32_t)nfd;
    }
    if (got == 0) {
        return;
    }
    uint32_t need = (uint32_t)sizeof(struct fastix_cmsghdr) + got * (uint32_t)sizeof(int32_t);
    struct fastix_cmsghdr hdr = {
        .cmsg_len = need,
        .cmsg_level = FASTIX_SOL_SOCKET,
        .cmsg_type = FASTIX_SCM_RIGHTS,
    };
    uint32_t zlen = unix_cmsg_align(need) <= cap - *pos ? unix_cmsg_align(need) : cap - *pos;
    memset(buf + *pos, 0, zlen);
    memcpy(buf + *pos, &hdr, sizeof(hdr));
    memcpy(buf + *pos + sizeof(hdr), fds, got * sizeof(int32_t));
    uint32_t step = unix_cmsg_align(need);
    *pos = (*pos + step <= cap) ? (*pos + step) : (*pos + need);
}

static void emit_pkt_cmsg(const struct unix_caller *c, const struct unix_pkt *p, uint32_t flags,
                          uint8_t *ctrl, uint32_t *clen, uint32_t *out_flags)
{
    uint32_t cap = (ctrl != NULL && clen != NULL) ? *clen : 0;
    uint32_t pos = 0;
    if (p->has_cred) {
        emit_cmsg_cred(&p->cred, ctrl, cap, &pos, out_flags);
    }
    if (p->n_rights > 0) {
        emit_cmsg_rights(c, p, flags, ctrl, cap, &pos, out_flags);
    }
    if (clen != NULL) {
        *clen = pos;
    }
}

static bool stream_consume_pkt(struct unix_sock *s, struct unix_pkt *p, size_t take, bool first)
{
    if (take > 0) {
        rx_drop(s, take);
    }
    p->len -= (uint32_t)take;
    if (first) {
        p->has_cred = false;
        unix_unpin_pkt(p);
    }
    if (p->len == 0) {
        s->pkt_tail = (s->pkt_tail + 1u) % UNIX_PKT_CAP;
        s->pkt_len--;
        return true;
    }
    return false;
}

static int64_t recv_stream(const struct unix_caller *c, struct unix_sock *s, void *data, size_t len,
                           uint32_t flags, uint8_t *ctrl, uint32_t *clen, uint32_t *out_flags)
{
    bool peek = (flags & FASTIX_MSG_PEEK) != 0;
    struct unix_pkt *head = &u_pkts[s->idx][s->pkt_tail];
    emit_pkt_cmsg(c, head, flags, ctrl, clen, out_flags);
    size_t got = 0;
    uint32_t pk_off = 0, rx_off = 0;
    bool first = true;
    while (got < len && pk_off < s->pkt_len) {
        struct unix_pkt *p = &u_pkts[s->idx][(s->pkt_tail + pk_off) % UNIX_PKT_CAP];
        if (!first && (p->n_rights > 0 || p->has_cred)) {
            break; /* stop at next ancillary boundary */
        }
        size_t take = p->len < (len - got) ? p->len : (len - got);
        if (take > 0) {
            rx_peek(s, rx_off, (uint8_t *)data + got, take);
            got += take;
            rx_off += (uint32_t)take;
        }
        if (peek) {
            pk_off++;
            first = false;
            continue;
        }
        bool empty = stream_consume_pkt(s, p, take, first);
        rx_off = 0;
        first = false;
        if (!empty) {
            break;
        }
    }
    if (!peek && got == 0 && head->len == 0 && s->pkt_len > 0) {
        unix_unpin_pkt(head);
        s->pkt_tail = (s->pkt_tail + 1u) % UNIX_PKT_CAP;
        s->pkt_len--;
    }
    if (!peek) {
        unix_wake_waiters(s->idx, UNIX_EV_OUT); /* senders park on the receiver */
        if (s->peer >= 0) {
            unix_wake((uint32_t)s->peer, UNIX_EV_OUT);
        }
    }
    return (int64_t)got;
}

static int64_t recv_msg_boundary(const struct unix_caller *c, struct unix_sock *s, void *data,
                                 size_t len, uint32_t flags, uint8_t *out_addr, uint32_t *out_alen,
                                 uint8_t *ctrl, uint32_t *clen, uint32_t *out_flags)
{
    bool peek = (flags & FASTIX_MSG_PEEK) != 0;
    struct unix_pkt *p = &u_pkts[s->idx][s->pkt_tail];
    size_t take = p->len < len ? p->len : len;
    if (take > 0) {
        rx_peek(s, 0, (uint8_t *)data, take);
    }
    if (p->len > len) {
        *out_flags |= FASTIX_MSG_TRUNC;
    }
    if (s->sock_type == FASTIX_SOCK_SEQPACKET) {
        *out_flags |= FASTIX_MSG_EOR;
    }
    if (out_addr != NULL && out_alen != NULL) {
        uint32_t cp = p->from_len < *out_alen ? p->from_len : *out_alen;
        if (cp > 0) {
            memcpy(out_addr, p->from_addr, cp);
        }
        *out_alen = p->from_len;
    }
    emit_pkt_cmsg(c, p, flags, ctrl, clen, out_flags);
    int64_t ret = (flags & FASTIX_MSG_TRUNC) != 0 ? (int64_t)p->orig_len : (int64_t)take;
    if (!peek) {
        if (p->len > 0) {
            rx_drop(s, p->len);
        }
        unix_unpin_pkt(p);
        s->pkt_tail = (s->pkt_tail + 1u) % UNIX_PKT_CAP;
        s->pkt_len--;
        unix_wake_waiters(s->idx, UNIX_EV_OUT); /* senders park on the receiver */
        if (s->peer >= 0) {
            unix_wake((uint32_t)s->peer, UNIX_EV_OUT);
        }
    }
    return ret;
}

int64_t unix_recv(const struct unix_caller *c, uint32_t obj, void *data, size_t len, uint32_t flags,
                  uint8_t *out_addr, uint32_t *out_alen, uint8_t *out_ctrl, uint32_t *out_clen,
                  uint32_t *out_flags, struct unix_park *pk)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return -FASTIX_EBADF;
    }
    *out_flags = 0;
    if (s->sock_type != FASTIX_SOCK_DGRAM && s->state != UST_CONNECTED && s->state != UST_CLOSED) {
        return -FASTIX_EINVAL;
    }
    bool peer_eof =
        s->shut_rd || (s->sock_type != FASTIX_SOCK_DGRAM &&
                       (s->state == UST_CLOSED || s->peer < 0 || u_socks[s->peer].shut_wr));
    if (s->pkt_len == 0) {
        if (peer_eof) {
            if (out_clen != NULL) {
                *out_clen = 0;
            }
            if (out_alen != NULL) {
                *out_alen = 0;
            }
            return 0;
        }
        if (c->nonblock || (flags & FASTIX_MSG_DONTWAIT) != 0) {
            return -FASTIX_EAGAIN;
        }
        unix_park_set(pk, s->idx, UNIX_EV_IN, s->rcvtimeo_ns);
        return -FASTIX_EAGAIN;
    }
    if (s->sock_type == FASTIX_SOCK_STREAM) {
        if ((flags & FASTIX_MSG_WAITALL) != 0 && !peer_eof && s->rx_used < len && !c->nonblock &&
            (flags & FASTIX_MSG_DONTWAIT) == 0 && u_pkts[s->idx][s->pkt_tail].n_rights == 0 &&
            !u_pkts[s->idx][s->pkt_tail].has_cred) {
            unix_park_set(pk, s->idx, UNIX_EV_IN, s->rcvtimeo_ns);
            return -FASTIX_EAGAIN;
        }
        if (out_alen != NULL) {
            *out_alen = 0;
        }
        return recv_stream(c, s, data, len, flags, out_ctrl, out_clen, out_flags);
    }
    return recv_msg_boundary(c, s, data, len, flags, out_addr, out_alen, out_ctrl, out_clen,
                             out_flags);
}

/* ---- sockopts / ioctl / poll / stats ---- */

static int64_t parse_timeo(const uint8_t *val, uint32_t vlen, uint64_t *out_ns)
{
    if (vlen < sizeof(struct fastix_timeval)) {
        return -FASTIX_EINVAL;
    }
    struct fastix_timeval tv;
    memcpy(&tv, val, sizeof(tv));
    if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000L) {
        return -FASTIX_EDOM;
    }
    *out_ns = (uint64_t)tv.tv_sec * FASTIX_NSEC_PER_SEC + (uint64_t)tv.tv_usec * 1000ULL;
    return 0;
}

int64_t unix_setsockopt(uint32_t obj, int32_t level, int32_t optname, const uint8_t *val,
                        uint32_t vlen)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return -FASTIX_EBADF;
    }
    if (level != FASTIX_SOL_SOCKET) {
        return -FASTIX_ENOPROTOOPT;
    }
    if (optname == FASTIX_SO_RCVTIMEO) {
        return parse_timeo(val, vlen, &s->rcvtimeo_ns);
    }
    if (optname == FASTIX_SO_SNDTIMEO) {
        return parse_timeo(val, vlen, &s->sndtimeo_ns);
    }
    if (optname == FASTIX_SO_LINGER) {
        if (vlen < sizeof(s->linger)) {
            return -FASTIX_EINVAL;
        }
        memcpy(&s->linger, val, sizeof(s->linger));
        return 0;
    }
    if (vlen < sizeof(int32_t)) {
        return -FASTIX_EINVAL;
    }
    int32_t iv = 0;
    memcpy(&iv, val, sizeof(iv));
    switch (optname) {
    case FASTIX_SO_PASSCRED:
        s->passcred = iv != 0;
        return 0;
    case FASTIX_SO_REUSEADDR:
        s->reuseaddr = iv != 0;
        return 0;
    case FASTIX_SO_REUSEPORT:
        s->reuseport = iv != 0;
        return 0;
    case FASTIX_SO_KEEPALIVE:
        s->keepalive = iv != 0;
        return 0;
    case FASTIX_SO_BROADCAST:
        s->broadcast = iv != 0;
        return 0;
    case FASTIX_SO_SNDBUF:
        s->sndbuf = iv < 4096 ? 4096 : (iv > (int32_t)UNIX_BUF_CAP ? (int32_t)UNIX_BUF_CAP : iv);
        return 0;
    case FASTIX_SO_RCVBUF:
        s->rcvbuf = iv < 4096 ? 4096 : (iv > (int32_t)UNIX_BUF_CAP ? (int32_t)UNIX_BUF_CAP : iv);
        return 0;
    default:
        return -FASTIX_ENOPROTOOPT;
    }
}

static int64_t get_timeo(uint64_t ns, uint8_t *val, uint32_t *vlen)
{
    struct fastix_timeval tv = {
        .tv_sec = (int64_t)(ns / FASTIX_NSEC_PER_SEC),
        .tv_usec = (int64_t)((ns % FASTIX_NSEC_PER_SEC) / 1000ULL),
    };
    uint32_t cp = *vlen < sizeof(tv) ? *vlen : (uint32_t)sizeof(tv);
    memcpy(val, &tv, cp);
    *vlen = cp;
    return 0;
}

static int64_t get_int_opt(int32_t v, uint8_t *val, uint32_t *vlen)
{
    uint32_t cp = *vlen < sizeof(v) ? *vlen : (uint32_t)sizeof(v);
    memcpy(val, &v, cp);
    *vlen = cp;
    return 0;
}

static int64_t getsockopt_int(struct unix_sock *s, int32_t optname, uint8_t *val, uint32_t *vlen)
{
    int32_t iv = 0;
    switch (optname) {
    case FASTIX_SO_TYPE:
        iv = (int32_t)s->sock_type;
        break;
    case FASTIX_SO_DOMAIN:
        iv = (int32_t)FASTIX_AF_UNIX;
        break;
    case FASTIX_SO_PROTOCOL:
        iv = 0;
        break;
    case FASTIX_SO_ACCEPTCONN:
        iv = s->state == UST_LISTENING ? 1 : 0;
        break;
    case FASTIX_SO_ERROR:
        iv = s->so_error;
        s->so_error = 0;
        break;
    case FASTIX_SO_PASSCRED:
        iv = s->passcred ? 1 : 0;
        break;
    case FASTIX_SO_REUSEADDR:
        iv = s->reuseaddr ? 1 : 0;
        break;
    case FASTIX_SO_REUSEPORT:
        iv = s->reuseport ? 1 : 0;
        break;
    case FASTIX_SO_KEEPALIVE:
        iv = s->keepalive ? 1 : 0;
        break;
    case FASTIX_SO_BROADCAST:
        iv = s->broadcast ? 1 : 0;
        break;
    case FASTIX_SO_SNDBUF:
        iv = s->sndbuf;
        break;
    case FASTIX_SO_RCVBUF:
        iv = s->rcvbuf;
        break;
    default:
        return -FASTIX_ENOPROTOOPT;
    }
    return get_int_opt(iv, val, vlen);
}

int64_t unix_getsockopt(uint32_t obj, int32_t level, int32_t optname, uint8_t *val, uint32_t *vlen)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return -FASTIX_EBADF;
    }
    if (level != FASTIX_SOL_SOCKET) {
        return -FASTIX_ENOPROTOOPT;
    }
    if (optname == FASTIX_SO_PEERCRED) {
        struct fastix_ucred cr =
            s->has_peercred ? s->peercred : (struct fastix_ucred){ 0, (uint32_t)-1, (uint32_t)-1 };
        uint32_t cp = *vlen < sizeof(cr) ? *vlen : (uint32_t)sizeof(cr);
        memcpy(val, &cr, cp);
        *vlen = cp;
        return 0;
    }
    if (optname == FASTIX_SO_RCVTIMEO) {
        return get_timeo(s->rcvtimeo_ns, val, vlen);
    }
    if (optname == FASTIX_SO_SNDTIMEO) {
        return get_timeo(s->sndtimeo_ns, val, vlen);
    }
    if (optname == FASTIX_SO_LINGER) {
        uint32_t cp = *vlen < sizeof(s->linger) ? *vlen : (uint32_t)sizeof(s->linger);
        memcpy(val, &s->linger, cp);
        *vlen = cp;
        return 0;
    }
    return getsockopt_int(s, optname, val, vlen);
}

int64_t unix_ioctl(uint32_t obj, uint64_t req, int32_t *arg_io)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return -FASTIX_EBADF;
    }
    if (req == FASTIX_FIONREAD) {
        if (s->sock_type == FASTIX_SOCK_STREAM) {
            *arg_io = (int32_t)s->rx_used;
        } else {
            *arg_io = s->pkt_len > 0 ? (int32_t)u_pkts[s->idx][s->pkt_tail].len : 0;
        }
        return 0;
    }
    return -FASTIX_ENOTTY;
}

uint32_t unix_poll_events(uint32_t obj)
{
    struct unix_sock *s = unix_lookup(obj);
    if (s == NULL) {
        return UNIX_EV_ERR;
    }
    uint32_t ev = 0;
    if (s->state == UST_LISTENING) {
        return s->backlog_len > 0 ? UNIX_EV_IN : 0u;
    }
    if (s->pkt_len > 0 || s->shut_rd) {
        ev |= UNIX_EV_IN;
    }
    if (s->sock_type == FASTIX_SOCK_DGRAM) {
        return ev | UNIX_EV_OUT;
    }
    if (s->state == UST_CLOSED || s->peer < 0) {
        return ev | UNIX_EV_IN | UNIX_EV_OUT | UNIX_EV_HUP | UNIX_EV_RDHUP;
    }
    struct unix_sock *p = &u_socks[s->peer];
    if (p->shut_wr) {
        ev |= UNIX_EV_IN | UNIX_EV_RDHUP;
    }
    if (s->shut_wr || p->shut_rd || (p->rx_used < UNIX_BUF_CAP && p->pkt_len < UNIX_PKT_CAP)) {
        ev |= UNIX_EV_OUT;
    }
    return ev;
}

void unix_poll_seqs(uint32_t obj, uint32_t *in_seq, uint32_t *out_seq)
{
    const struct unix_sock *s = unix_lookup(obj);
    *in_seq = s != NULL ? s->in_seq : 0u;
    *out_seq = s != NULL ? s->out_seq : 0u;
}

struct unix_stats unix_get_stats(void)
{
    return (struct unix_stats){
        .active_socks = u_active_socks,
        .inflight_pins = u_inflight_pins,
        .gc_broken = u_gc_broken,
    };
}
