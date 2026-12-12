/*
 * dispatch.c - netd client syscall dispatch (AF_UNIX sockets + poll/epoll multiplexing).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/errno.h>
#include <fastix/net_proto.h>
#include <fastix/poll_abi.h>
#include <fastix/vfs_proto.h>
#include <fastix_sys/sys.h>

#include "epoll.h"
#include "netd_internal.h"
#include "unix.h"

static int64_t resolve_fd(struct unix_caller *c, int64_t fd, bool is_rw_ioctl, uint32_t *obj_out,
                          uint32_t *owner_out)
{
    uint32_t entry = netd_read_fdexp(c->slot, fd);
    if (entry == 0) {
        return -FASTIX_EBADF;
    }
    uint32_t own = fastix_fdexp_owner(entry);
    if (own != FASTIX_OWNER_NETD) {
        if (is_rw_ioctl) {
            *owner_out = own;
            return -FASTIX_ESTALEFD;
        }
        return -FASTIX_ENOTSOCK;
    }
    c->nonblock = (entry & FASTIX_FDEXP_NONBLOCK) != 0;
    *obj_out = fastix_fdexp_index(entry);
    return 0;
}

static int64_t dispatch_win_io(uint64_t label, struct unix_caller *c, uint32_t obj,
                               struct fastix_net_win *w, uint8_t *data, struct unix_park *pk)
{
    if (w->data_len > FASTIX_NET_DATA_MAX || w->addr_len > FASTIX_NET_ADDR_MAX ||
        w->ctrl_len > FASTIX_NET_CTRL_MAX) {
        return -FASTIX_EINVAL;
    }
    if (label == FASTIX_SYS_sendto || label == FASTIX_SYS_sendmsg) {
        const uint8_t *addr = w->addr_len > 0 ? w->addr : NULL;
        const uint8_t *ctrl = (label == FASTIX_SYS_sendmsg && w->ctrl_len > 0) ? w->ctrl : NULL;
        uint32_t clen = label == FASTIX_SYS_sendmsg ? w->ctrl_len : 0;
        return unix_send(c, obj, data, w->data_len, w->flags, addr, w->addr_len, ctrl, clen, pk);
    }
    uint32_t alen = w->addr_len;
    uint32_t clen = label == FASTIX_SYS_recvmsg ? w->ctrl_len : 0;
    uint32_t oflags = 0;
    int64_t r =
        unix_recv(c, obj, data, w->data_len, w->flags, w->addr, &alen, w->ctrl, &clen, &oflags, pk);
    if (r >= 0) {
        w->out_addr_len = alen;
        w->out_ctrl_len = clen;
        w->out_flags = oflags;
    }
    return r;
}

static int64_t dispatch_win(uint64_t label, struct unix_caller *c, struct fastix_net_win *w,
                            uint8_t *data, struct unix_park *pk)
{
    uint32_t obj = 0, own = 0;
    int64_t err = resolve_fd(c, w->fd, false, &obj, &own);
    if (err != 0) {
        return err;
    }
    switch (label) {
    case FASTIX_SYS_bind:
        return unix_bind(c, obj, w->addr, w->addr_len);
    case FASTIX_SYS_connect:
        return unix_connect(c, obj, w->addr, w->addr_len, pk);
    case FASTIX_SYS_accept4: {
        uint32_t alen = w->addr_len > FASTIX_NET_ADDR_MAX ? FASTIX_NET_ADDR_MAX : w->addr_len;
        int64_t fd = unix_accept(c, obj, w->flags, w->addr, &alen, pk);
        if (fd >= 0) {
            w->out_addr_len = alen;
        }
        return fd;
    }
    case FASTIX_SYS_getsockname:
    case FASTIX_SYS_getpeername: {
        uint32_t alen = w->addr_len > FASTIX_NET_ADDR_MAX ? FASTIX_NET_ADDR_MAX : w->addr_len;
        int64_t r = label == FASTIX_SYS_getsockname ? unix_getsockname(obj, w->addr, &alen)
                                                    : unix_getpeername(obj, w->addr, &alen);
        if (r == 0) {
            w->out_addr_len = alen;
        }
        return r;
    }
    case FASTIX_SYS_setsockopt:
        return w->ctrl_len > FASTIX_NET_CTRL_MAX
                   ? -FASTIX_EINVAL
                   : unix_setsockopt(obj, w->level, w->optname, w->ctrl, w->ctrl_len);
    case FASTIX_SYS_getsockopt: {
        uint32_t vlen = w->ctrl_len > FASTIX_NET_CTRL_MAX ? FASTIX_NET_CTRL_MAX : w->ctrl_len;
        int64_t r = unix_getsockopt(obj, w->level, w->optname, w->ctrl, &vlen);
        if (r == 0) {
            w->out_ctrl_len = vlen;
        }
        return r;
    }
    case FASTIX_SYS_sendto:
    case FASTIX_SYS_sendmsg:
    case FASTIX_SYS_recvfrom:
    case FASTIX_SYS_recvmsg:
        return dispatch_win_io(label, c, obj, w, data, pk);
    default:
        return -FASTIX_ENOSYS;
    }
}

static int64_t dispatch_direct(uint64_t label, struct unix_caller *c, const uint64_t a[6],
                               struct unix_park *pk, uint32_t *owner, int32_t pair_out[2])
{
    if (label == FASTIX_SYS_socket) {
        return a[0] == FASTIX_AF_UNIX ? unix_socket(c, (uint32_t)a[1], (uint32_t)a[2])
                                      : -FASTIX_EAFNOSUPPORT;
    }
    if (label == FASTIX_SYS_socketpair) {
        return a[0] == FASTIX_AF_UNIX ? unix_socketpair(c, (uint32_t)a[1], (uint32_t)a[2], pair_out)
                                      : -FASTIX_EAFNOSUPPORT;
    }
    bool is_rw = label == FASTIX_SYS_read || label == FASTIX_SYS_write || label == FASTIX_SYS_ioctl;
    uint32_t obj = 0;
    int64_t err = resolve_fd(c, (int64_t)a[0], is_rw, &obj, owner);
    if (err != 0) {
        return err;
    }
    if (label == FASTIX_SYS_listen) {
        return unix_listen(c, obj, (int32_t)a[1]);
    }
    if (label == FASTIX_SYS_shutdown) {
        return unix_shutdown(obj, (int32_t)a[1]);
    }
    if (label == FASTIX_SYS_read) {
        void *buf = a[2] > 0 ? netd_uptr(c->slot, a[1], (size_t)a[2]) : NULL;
        if (a[2] > 0 && buf == NULL) {
            return -FASTIX_EFAULT;
        }
        uint32_t of = 0;
        return unix_recv(c, obj, buf, (size_t)a[2], 0, NULL, NULL, NULL, NULL, &of, pk);
    }
    if (label == FASTIX_SYS_write) {
        const void *buf = a[2] > 0 ? netd_uptr(c->slot, a[1], (size_t)a[2]) : NULL;
        if (a[2] > 0 && buf == NULL) {
            return -FASTIX_EFAULT;
        }
        return unix_send(c, obj, buf, (size_t)a[2], 0, NULL, 0, NULL, 0, pk);
    }
    if (label == FASTIX_SYS_ioctl) {
        int32_t *vp = (int32_t *)netd_uptr(c->slot, a[2], sizeof(*vp));
        return vp != NULL ? unix_ioctl(obj, (uint32_t)a[1], vp) : -FASTIX_EFAULT;
    }
    return -FASTIX_ENOSYS;
}

static int64_t finish_poll_wait(const struct fastix_poll_win *pw, int64_t r, struct unix_park *pk,
                                bool *is_poll)
{
    if (r != 0) {
        return r;
    }
    if ((pw->flags & 1u) != 0) {
        if (fastix_clock_mono_ns() >= pw->deadline_ns) {
            return 0;
        }
        pk->park = true;
        pk->deadline_ns = pw->deadline_ns;
        *is_poll = true;
        return -FASTIX_EAGAIN;
    }
    if (pw->timeout_ns != 0) {
        pk->park = true;
        pk->deadline_ns = 0;
        *is_poll = true;
        return -FASTIX_EAGAIN;
    }
    return 0;
}

static int64_t dispatch_poll(uint64_t label, struct unix_caller *c, const uint64_t a[6],
                             struct unix_park *pk, bool *is_poll)
{
    if (label == FASTIX_SYS_epoll_create1) {
        return epoll_create1_op(c->slot, c->pid, (uint32_t)a[0]);
    }
    if (label == FASTIX_SYS_epoll_ctl) {
        uint32_t obj = 0, own = 0;
        int64_t err = resolve_fd(c, (int64_t)a[0], false, &obj, &own);
        if (err != 0) {
            return err == -FASTIX_ENOTSOCK ? -FASTIX_EINVAL : err;
        }
        struct fastix_epoll_event ev = { .events = (uint32_t)a[3], .data = a[4] };
        return epoll_ctl_op(c->slot, obj, (int32_t)a[0], (int32_t)a[1], (int32_t)a[2], &ev);
    }
    const struct fastix_poll_win *shared =
        (const struct fastix_poll_win *)netd_uptr(c->slot, FASTIX_IOWIN_BASE, sizeof(*shared));
    if (shared == NULL) {
        return -FASTIX_EFAULT;
    }
    const struct fastix_poll_win hdr = *shared; /* the caller's threads can change the window */
    const struct fastix_poll_win *pw = &hdr;
    int64_t r;
    if (label == FASTIX_SYS_ppoll) {
        if (pw->count > FASTIX_POLL_MAX_FDS) {
            return -FASTIX_EINVAL;
        }
        struct fastix_pollfd *fds = (struct fastix_pollfd *)netd_uptr(
            c->slot, FASTIX_IOWIN_BASE + FASTIX_POLL_WIN_DATA_OFF, pw->count * sizeof(*fds));
        r = (pw->count == 0 || fds != NULL) ? poll_scan_op(c->slot, c->pid, fds, pw->count)
                                            : -FASTIX_EFAULT;
    } else {
        uint32_t obj = 0, own = 0;
        int64_t err = resolve_fd(c, pw->epfd, false, &obj, &own);
        if (err != 0) {
            return err == -FASTIX_ENOTSOCK ? -FASTIX_EINVAL : err;
        }
        uint32_t maxev = pw->count > FASTIX_EPOLL_MAX_WATCH ? FASTIX_EPOLL_MAX_WATCH : pw->count;
        struct fastix_epoll_event *evs = (struct fastix_epoll_event *)netd_uptr(
            c->slot, FASTIX_IOWIN_BASE + FASTIX_POLL_WIN_DATA_OFF, maxev * sizeof(*evs));
        r = (maxev > 0 && evs != NULL) ? epoll_wait_op(c->slot, c->pid, obj, evs, maxev)
                                       : -FASTIX_EINVAL;
    }
    return finish_poll_wait(pw, r, pk, is_poll);
}

static bool is_poll_label(uint64_t label)
{
    return label == FASTIX_SYS_ppoll || label == FASTIX_SYS_epoll_create1 ||
           label == FASTIX_SYS_epoll_ctl || label == FASTIX_SYS_epoll_pwait;
}

static bool is_direct_label(uint64_t label)
{
    return label == FASTIX_SYS_socket || label == FASTIX_SYS_socketpair ||
           label == FASTIX_SYS_listen || label == FASTIX_SYS_shutdown || label == FASTIX_SYS_read ||
           label == FASTIX_SYS_write || label == FASTIX_SYS_ioctl;
}

int64_t netd_dispatch_call(uint64_t label, struct unix_caller *c, const uint64_t a[6],
                           struct unix_park *pk, bool *is_poll, uint32_t *owner,
                           int32_t pair_out[2])
{
    if (is_poll_label(label)) {
        return dispatch_poll(label, c, a, pk, is_poll);
    }
    if (is_direct_label(label)) {
        return dispatch_direct(label, c, a, pk, owner, pair_out);
    }
    struct fastix_net_win *w = netd_win(c->slot);
    uint8_t *data = netd_win_data(c->slot);
    return (w != NULL && data != NULL) ? dispatch_win(label, c, w, data, pk) : -FASTIX_EFAULT;
}
