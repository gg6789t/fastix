/*
 * epoll.h - host-testable unified readiness multiplexing engine for netd
 * (epoll_create1, epoll_ctl, epoll_pwait with LT/EPOLLET/EPOLLONESHOT/EPOLLRDHUP, and ppoll).
 * Zero seL4 dependencies.
 */
#ifndef NETD_EPOLL_H
#define NETD_EPOLL_H

#include <stdbool.h>
#include <stdint.h>

#include <fastix/poll_abi.h>

struct epoll_ops {
    int64_t (*install_fd)(void *ctx, uint32_t slot, uint32_t pid, uint32_t obj, uint32_t flags);
    uint32_t (*read_fdexp)(void *ctx, uint32_t slot, int32_t fd);
    /* These three return ready words (fastix/poll_abi.h). poll_net never gets an epoll object. */
    uint64_t (*poll_net)(void *ctx, uint32_t obj);
    uint64_t (*poll_tty)(void *ctx, uint32_t obj);
    void (*poll_procd_batch)(void *ctx, uint32_t pid, const uint32_t objs[4], uint64_t out[4]);
};

struct epoll_stats {
    uint32_t active_epolls;
    uint32_t total_watches;
};

void epoll_init(const struct epoll_ops *ops, void *ctx);

static inline bool net_obj_is_epoll(uint32_t obj)
{
    return (obj & FASTIX_NET_OBJ_EPOLL_BIT) != 0;
}

int64_t epoll_create1_op(uint32_t slot, uint32_t pid, uint32_t flags);
int64_t epoll_ctl_op(uint32_t slot, uint32_t ep_obj, int32_t epfd, int32_t op, int32_t fd,
                     const struct fastix_epoll_event *ev);
int64_t epoll_wait_op(uint32_t slot, uint32_t pid, uint32_t ep_obj, struct fastix_epoll_event *out,
                      uint32_t maxevents);
int64_t poll_scan_op(uint32_t slot, uint32_t pid, struct fastix_pollfd *fds, uint32_t nfds);
void epoll_on_release(uint32_t ep_obj);
struct epoll_stats epoll_get_stats(void);

#endif /* NETD_EPOLL_H */
