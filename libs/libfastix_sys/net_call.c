/*
 * net_call.c - libfastix_sys: socket and network calls to netd (AGENTS.md 6.3 F, 7.2).
 * Marshals sockaddr, sockopt, msghdr/iovec/cmsghdr through the caller's 64 KB I/O window
 * inside fastix_win_enter()/leave() sections and loops transparently on FASTIX_NET_RETRY.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix/errno.h>
#include <fastix/net_proto.h>
#include <fastix_sys/sys.h>

#include "sys_internal.h"

struct net_iov {
    uint64_t base;
    uint64_t len;
};

static uint64_t cur_tid(void)
{
    return (uint64_t)fastix_tid_slot() + 1u;
}

static int64_t iov_gather(const struct net_iov *iov, uint64_t cnt, uint8_t *dst, uint64_t cap,
                          uint64_t *total_out)
{
    if (cnt > FASTIX_IOV_MAX || (cnt != 0 && iov == NULL)) {
        return -FASTIX_EINVAL;
    }
    uint64_t pos = 0;
    for (uint64_t i = 0; i < cnt; i++) {
        if (iov[i].len > 0 && iov[i].base == 0) {
            return -FASTIX_EFAULT;
        }
        uint64_t take = iov[i].len < (cap - pos) ? iov[i].len : (cap - pos);
        if (take > 0) {
            __builtin_memcpy(dst + pos, (const void *)(uintptr_t)iov[i].base, (size_t)take);
            pos += take;
        }
    }
    *total_out = pos;
    return 0;
}

static void iov_scatter(const struct net_iov *iov, uint64_t cnt, const uint8_t *src, uint64_t n)
{
    uint64_t pos = 0;
    for (uint64_t i = 0; i < cnt && pos < n; i++) {
        uint64_t take = iov[i].len < (n - pos) ? iov[i].len : (n - pos);
        if (take > 0) {
            __builtin_memcpy((void *)(uintptr_t)iov[i].base, src + pos, (size_t)take);
            pos += take;
        }
    }
}

static void clear_received_rights_cache(const uint8_t *ctrl, uint32_t clen)
{
    uint32_t off = 0;
    while (off + sizeof(struct fastix_cmsghdr) <= clen) {
        struct fastix_cmsghdr hdr;
        __builtin_memcpy(&hdr, ctrl + off, sizeof(hdr));
        if (hdr.cmsg_len < sizeof(hdr) || hdr.cmsg_len > clen - off) {
            break;
        }
        if (hdr.cmsg_level == FASTIX_SOL_SOCKET && hdr.cmsg_type == FASTIX_SCM_RIGHTS) {
            uint32_t nfds = (hdr.cmsg_len - (uint32_t)sizeof(hdr)) / sizeof(int32_t);
            const uint8_t *pay = ctrl + off + sizeof(hdr);
            for (uint32_t i = 0; i < nfds; i++) {
                int32_t fd = -1;
                __builtin_memcpy(&fd, pay + i * sizeof(int32_t), sizeof(fd));
                fdcache_clear(fd);
            }
        }
        uint32_t step = (hdr.cmsg_len + 7u) & ~7u;
        if (step == 0 || step > clen - off) {
            break;
        }
        off += step;
    }
}

static int64_t net_call_retry(uint32_t nr, const uint64_t a[5], uint64_t more[FASTIX_CALL_MORE])
{
    for (;;) {
        int64_t r = fastix_net(nr, 5, a, more);
        if (r == -FASTIX_EAGAIN && more[0] == FASTIX_NET_RETRY) {
            continue;
        }
        return r;
    }
}

static int64_t net_socket_pair(uint32_t nr, const uint64_t a[6])
{
    uint64_t more[FASTIX_CALL_MORE];
    uint64_t m[5] = { a[0], a[1], a[2], 0, cur_tid() };
    if (nr == FASTIX_SYS_socket) {
        int64_t fd = fastix_net(nr, 5, m, more);
        if (fd >= 0) {
            fdcache_set((int32_t)fd, FASTIX_OWNER_NETD);
        }
        return fd;
    }
    int32_t *sv = (int32_t *)(uintptr_t)a[3];
    if (sv == NULL) {
        return -FASTIX_EFAULT;
    }
    int64_t r = fastix_net(nr, 5, m, more);
    if (r == 0) {
        sv[0] = (int32_t)more[0];
        sv[1] = (int32_t)more[1];
        fdcache_set(sv[0], FASTIX_OWNER_NETD);
        fdcache_set(sv[1], FASTIX_OWNER_NETD);
    }
    return r;
}

static int64_t net_bind_connect(uint32_t nr, const uint64_t a[6])
{
    uint32_t alen = (uint32_t)a[2];
    if (alen > FASTIX_NET_ADDR_MAX || (alen > 0 && a[1] == 0)) {
        return alen > FASTIX_NET_ADDR_MAX ? -FASTIX_EINVAL : -FASTIX_EFAULT;
    }
    uint64_t m[5] = { 0, 0, 0, 0, cur_tid() };
    uint64_t more[FASTIX_CALL_MORE];
    for (;;) {
        fastix_win_enter();
        struct fastix_net_win *w = (struct fastix_net_win *)fastix_iowin();
        w->fd = (int32_t)a[0];
        w->addr_len = alen;
        if (alen > 0) {
            __builtin_memcpy(w->addr, (const void *)(uintptr_t)a[1], alen);
        }
        int64_t r = fastix_net(nr, 5, m, more);
        fastix_win_leave();
        if (r == -FASTIX_EAGAIN && more[0] == FASTIX_NET_RETRY) {
            continue;
        }
        return r;
    }
}

static int64_t net_addr_out(uint32_t nr, const uint64_t a[6])
{
    uint32_t *alen_p = (uint32_t *)(uintptr_t)a[2];
    void *addr_u = (void *)(uintptr_t)a[1];
    if (nr != FASTIX_SYS_accept4 && (addr_u == NULL || alen_p == NULL)) {
        return -FASTIX_EFAULT;
    }
    if (addr_u != NULL && alen_p == NULL) {
        return -FASTIX_EFAULT;
    }
    uint32_t cap = alen_p != NULL ? *alen_p : 0;
    uint32_t wcap = cap > FASTIX_NET_ADDR_MAX ? FASTIX_NET_ADDR_MAX : cap;
    uint64_t m[5] = { 0, 0, 0, 0, cur_tid() };
    uint64_t more[FASTIX_CALL_MORE];
    for (;;) {
        fastix_win_enter();
        struct fastix_net_win *w = (struct fastix_net_win *)fastix_iowin();
        w->fd = (int32_t)a[0];
        w->flags = nr == FASTIX_SYS_accept4 ? (uint32_t)a[3] : 0;
        w->addr_len = wcap;
        int64_t r = fastix_net(nr, 5, m, more);
        if (r >= 0) {
            if (addr_u != NULL && alen_p != NULL) {
                uint32_t cp = w->out_addr_len < wcap ? w->out_addr_len : wcap;
                if (cp > 0) {
                    __builtin_memcpy(addr_u, w->addr, cp);
                }
                *alen_p = w->out_addr_len;
            }
            if (nr == FASTIX_SYS_accept4) {
                fdcache_set((int32_t)r, FASTIX_OWNER_NETD);
            }
        }
        fastix_win_leave();
        if (r == -FASTIX_EAGAIN && more[0] == FASTIX_NET_RETRY) {
            continue;
        }
        return r;
    }
}

static int64_t net_sockopt(uint32_t nr, const uint64_t a[6])
{
    bool is_get = nr == FASTIX_SYS_getsockopt;
    uint32_t *len_p = is_get ? (uint32_t *)(uintptr_t)a[4] : NULL;
    if (is_get && len_p == NULL) {
        return -FASTIX_EFAULT;
    }
    uint32_t vlen = is_get ? *len_p : (uint32_t)a[4];
    if (vlen > FASTIX_NET_CTRL_MAX || (vlen > 0 && a[3] == 0)) {
        return vlen > FASTIX_NET_CTRL_MAX ? -FASTIX_EINVAL : -FASTIX_EFAULT;
    }
    uint64_t m[5] = { 0, 0, 0, 0, cur_tid() };
    uint64_t more[FASTIX_CALL_MORE];
    fastix_win_enter();
    struct fastix_net_win *w = (struct fastix_net_win *)fastix_iowin();
    w->fd = (int32_t)a[0];
    w->level = (int32_t)a[1];
    w->optname = (int32_t)a[2];
    w->ctrl_len = vlen;
    if (!is_get && vlen > 0) {
        __builtin_memcpy(w->ctrl, (const void *)(uintptr_t)a[3], vlen);
    }
    int64_t r = fastix_net(nr, 5, m, more);
    if (r == 0 && is_get) {
        uint32_t cp = w->out_ctrl_len < vlen ? w->out_ctrl_len : vlen;
        if (cp > 0) {
            __builtin_memcpy((void *)(uintptr_t)a[3], w->ctrl, cp);
        }
        *len_p = w->out_ctrl_len;
    }
    fastix_win_leave();
    return r;
}

static int64_t net_sendto(const uint64_t a[6])
{
    uint32_t alen = (uint32_t)a[5];
    if (alen > FASTIX_NET_ADDR_MAX || (alen > 0 && a[4] == 0) || (a[2] > 0 && a[1] == 0)) {
        return alen > FASTIX_NET_ADDR_MAX ? -FASTIX_EINVAL : -FASTIX_EFAULT;
    }
    uint32_t dlen = a[2] > FASTIX_NET_DATA_MAX ? FASTIX_NET_DATA_MAX : (uint32_t)a[2];
    uint64_t m[5] = { 0, 0, 0, 0, cur_tid() };
    uint64_t more[FASTIX_CALL_MORE];
    for (;;) {
        fastix_win_enter();
        struct fastix_net_win *w = (struct fastix_net_win *)fastix_iowin();
        uint8_t *data = (uint8_t *)fastix_iowin() + FASTIX_NET_WIN_DATA_OFF;
        w->fd = (int32_t)a[0];
        w->flags = (uint32_t)a[3];
        w->addr_len = alen;
        w->ctrl_len = 0;
        w->data_len = dlen;
        if (alen > 0) {
            __builtin_memcpy(w->addr, (const void *)(uintptr_t)a[4], alen);
        }
        if (dlen > 0) {
            __builtin_memcpy(data, (const void *)(uintptr_t)a[1], dlen);
        }
        int64_t r = fastix_net(FASTIX_SYS_sendto, 5, m, more);
        fastix_win_leave();
        if (r == -FASTIX_EAGAIN && more[0] == FASTIX_NET_RETRY) {
            continue;
        }
        return r;
    }
}

static int64_t net_recvfrom(const uint64_t a[6])
{
    void *addr_u = (void *)(uintptr_t)a[4];
    uint32_t *alen_p = (uint32_t *)(uintptr_t)a[5];
    if ((addr_u != NULL && alen_p == NULL) || (a[2] > 0 && a[1] == 0)) {
        return -FASTIX_EFAULT;
    }
    uint32_t acap = (addr_u != NULL && alen_p != NULL) ? *alen_p : 0;
    uint32_t wacap = acap > FASTIX_NET_ADDR_MAX ? FASTIX_NET_ADDR_MAX : acap;
    uint32_t dlen = a[2] > FASTIX_NET_DATA_MAX ? FASTIX_NET_DATA_MAX : (uint32_t)a[2];
    uint64_t m[5] = { 0, 0, 0, 0, cur_tid() };
    uint64_t more[FASTIX_CALL_MORE];
    for (;;) {
        fastix_win_enter();
        struct fastix_net_win *w = (struct fastix_net_win *)fastix_iowin();
        uint8_t *data = (uint8_t *)fastix_iowin() + FASTIX_NET_WIN_DATA_OFF;
        w->fd = (int32_t)a[0];
        w->flags = (uint32_t)a[3];
        w->addr_len = wacap;
        w->ctrl_len = 0;
        w->data_len = dlen;
        int64_t r = fastix_net(FASTIX_SYS_recvfrom, 5, m, more);
        if (r >= 0) {
            uint64_t copy_n = (uint64_t)r < dlen ? (uint64_t)r : dlen;
            if (copy_n > 0) {
                __builtin_memcpy((void *)(uintptr_t)a[1], data, (size_t)copy_n);
            }
            if (addr_u != NULL && alen_p != NULL) {
                uint32_t cp = w->out_addr_len < wacap ? w->out_addr_len : wacap;
                if (cp > 0) {
                    __builtin_memcpy(addr_u, w->addr, cp);
                }
                *alen_p = w->out_addr_len;
            }
        }
        fastix_win_leave();
        if (r == -FASTIX_EAGAIN && more[0] == FASTIX_NET_RETRY) {
            continue;
        }
        return r;
    }
}

static int64_t net_sendmsg(const uint64_t a[6])
{
    const struct fastix_msghdr *msg = (const struct fastix_msghdr *)(uintptr_t)a[1];
    if (msg == NULL || msg->msg_iovlen < 0) {
        return msg == NULL ? -FASTIX_EFAULT : -FASTIX_EINVAL;
    }
    if (msg->msg_namelen > FASTIX_NET_ADDR_MAX || msg->msg_controllen > FASTIX_NET_CTRL_MAX) {
        return -FASTIX_EINVAL;
    }
    if ((msg->msg_namelen > 0 && msg->msg_name == 0) ||
        (msg->msg_controllen > 0 && msg->msg_control == 0)) {
        return -FASTIX_EFAULT;
    }
    uint64_t m[5] = { 0, 0, 0, 0, cur_tid() };
    uint64_t more[FASTIX_CALL_MORE];
    for (;;) {
        fastix_win_enter();
        struct fastix_net_win *w = (struct fastix_net_win *)fastix_iowin();
        uint8_t *data = (uint8_t *)fastix_iowin() + FASTIX_NET_WIN_DATA_OFF;
        uint64_t dlen = 0;
        int64_t r = iov_gather((const struct net_iov *)(uintptr_t)msg->msg_iov,
                               (uint64_t)msg->msg_iovlen, data, FASTIX_NET_DATA_MAX, &dlen);
        if (r == 0) {
            w->fd = (int32_t)a[0];
            w->flags = (uint32_t)a[2];
            w->addr_len = msg->msg_namelen;
            w->ctrl_len = msg->msg_controllen;
            w->data_len = (uint32_t)dlen;
            if (w->addr_len > 0) {
                __builtin_memcpy(w->addr, (const void *)(uintptr_t)msg->msg_name, w->addr_len);
            }
            if (w->ctrl_len > 0) {
                __builtin_memcpy(w->ctrl, (const void *)(uintptr_t)msg->msg_control, w->ctrl_len);
            }
            r = fastix_net(FASTIX_SYS_sendmsg, 5, m, more);
        }
        fastix_win_leave();
        if (r == -FASTIX_EAGAIN && more[0] == FASTIX_NET_RETRY) {
            continue;
        }
        return r;
    }
}

static int64_t recvmsg_copy_out(struct fastix_msghdr *msg, const struct fastix_net_win *w,
                                const uint8_t *data, uint64_t dlen, int64_t r)
{
    uint64_t copy_n = (uint64_t)r < dlen ? (uint64_t)r : dlen;
    if (copy_n > 0) {
        iov_scatter((const struct net_iov *)(uintptr_t)msg->msg_iov, (uint64_t)msg->msg_iovlen,
                    data, copy_n);
    }
    if (msg->msg_name != 0 && msg->msg_namelen > 0) {
        uint32_t cap =
            msg->msg_namelen > FASTIX_NET_ADDR_MAX ? FASTIX_NET_ADDR_MAX : msg->msg_namelen;
        uint32_t cp = w->out_addr_len < cap ? w->out_addr_len : cap;
        if (cp > 0) {
            __builtin_memcpy((void *)(uintptr_t)msg->msg_name, w->addr, cp);
        }
        msg->msg_namelen = w->out_addr_len;
    }
    if (msg->msg_control != 0 && msg->msg_controllen > 0) {
        uint32_t cap =
            msg->msg_controllen > FASTIX_NET_CTRL_MAX ? FASTIX_NET_CTRL_MAX : msg->msg_controllen;
        uint32_t cp = w->out_ctrl_len < cap ? w->out_ctrl_len : cap;
        if (cp > 0) {
            __builtin_memcpy((void *)(uintptr_t)msg->msg_control, w->ctrl, cp);
            clear_received_rights_cache(w->ctrl, cp);
        }
        msg->msg_controllen = cp;
    } else {
        msg->msg_controllen = 0;
    }
    msg->msg_flags = (int32_t)w->out_flags;
    return r;
}

static int64_t net_recvmsg(const uint64_t a[6])
{
    struct fastix_msghdr *msg = (struct fastix_msghdr *)(uintptr_t)a[1];
    if (msg == NULL || msg->msg_iovlen < 0) {
        return msg == NULL ? -FASTIX_EFAULT : -FASTIX_EINVAL;
    }
    const struct net_iov *iov = (const struct net_iov *)(uintptr_t)msg->msg_iov;
    uint64_t total = 0;
    for (int32_t i = 0; i < msg->msg_iovlen; i++) {
        if (iov == NULL || (iov[i].len > 0 && iov[i].base == 0)) {
            return -FASTIX_EFAULT;
        }
        total += iov[i].len;
        if (total > FASTIX_NET_DATA_MAX) {
            total = FASTIX_NET_DATA_MAX;
            break;
        }
    }
    uint32_t acap = msg->msg_name != 0 ? msg->msg_namelen : 0;
    uint32_t ccap = msg->msg_control != 0 ? msg->msg_controllen : 0;
    if (acap > FASTIX_NET_ADDR_MAX) {
        acap = FASTIX_NET_ADDR_MAX;
    }
    if (ccap > FASTIX_NET_CTRL_MAX) {
        ccap = FASTIX_NET_CTRL_MAX;
    }
    uint64_t m[5] = { 0, 0, 0, 0, cur_tid() };
    uint64_t more[FASTIX_CALL_MORE];
    for (;;) {
        fastix_win_enter();
        struct fastix_net_win *w = (struct fastix_net_win *)fastix_iowin();
        uint8_t *data = (uint8_t *)fastix_iowin() + FASTIX_NET_WIN_DATA_OFF;
        w->fd = (int32_t)a[0];
        w->flags = (uint32_t)a[2];
        w->addr_len = acap;
        w->ctrl_len = ccap;
        w->data_len = (uint32_t)total;
        int64_t r = fastix_net(FASTIX_SYS_recvmsg, 5, m, more);
        if (r >= 0) {
            r = recvmsg_copy_out(msg, w, data, total, r);
        }
        fastix_win_leave();
        if (r == -FASTIX_EAGAIN && more[0] == FASTIX_NET_RETRY) {
            continue;
        }
        return r;
    }
}

int64_t sys_net_call(uint32_t nr, const uint64_t a[6])
{
    switch (nr) {
    case FASTIX_SYS_socket:
    case FASTIX_SYS_socketpair:
        return net_socket_pair(nr, a);
    case FASTIX_SYS_listen:
    case FASTIX_SYS_shutdown: {
        uint64_t more[FASTIX_CALL_MORE];
        uint64_t m[5] = { a[0], a[1], 0, 0, cur_tid() };
        return net_call_retry(nr, m, more);
    }
    case FASTIX_SYS_bind:
    case FASTIX_SYS_connect:
        return net_bind_connect(nr, a);
    case FASTIX_SYS_accept4:
    case FASTIX_SYS_getsockname:
    case FASTIX_SYS_getpeername:
        return net_addr_out(nr, a);
    case FASTIX_SYS_setsockopt:
    case FASTIX_SYS_getsockopt:
        return net_sockopt(nr, a);
    case FASTIX_SYS_sendto:
        return net_sendto(a);
    case FASTIX_SYS_recvfrom:
        return net_recvfrom(a);
    case FASTIX_SYS_sendmsg:
        return net_sendmsg(a);
    case FASTIX_SYS_recvmsg:
        return net_recvmsg(a);
    default:
        return -FASTIX_ENOSYS;
    }
}

int64_t sys_net_vec_rw(uint32_t base, int is_write, const uint64_t a[6], uint32_t *stale_owner)
{
    const struct net_iov *iov = (const struct net_iov *)(uintptr_t)a[1];
    uint64_t cnt = a[2];
    *stale_owner = 0;
    uint64_t tid = cur_tid();
    uint64_t total = 0;
    for (uint64_t i = 0; i < cnt; i++) {
        total += iov[i].len;
    }
    uint64_t n = total < FASTIX_IOWIN_STRIDE ? total : FASTIX_IOWIN_STRIDE;
    for (;;) {
        uint64_t more[FASTIX_CALL_MORE];
        fastix_win_enter();
        uint8_t *win = (uint8_t *)fastix_iowin();
        if (is_write && n > 0) {
            uint64_t dummy = 0;
            int64_t ge = iov_gather(iov, cnt, win, n, &dummy);
            if (ge < 0) {
                fastix_win_leave();
                return ge;
            }
        }
        uint64_t m[5] = { a[0], (uint64_t)(uintptr_t)win, n, 0, tid };
        int64_t r = fastix_net(base, 5, m, more);
        if (!is_write && r > 0) {
            iov_scatter(iov, cnt, win, (uint64_t)r);
        }
        fastix_win_leave();
        if (r == -FASTIX_EAGAIN && more[0] == FASTIX_NET_RETRY) {
            continue;
        }
        if (r == -FASTIX_ESTALEFD) {
            *stale_owner = (uint32_t)more[0];
        }
        return r;
    }
}
