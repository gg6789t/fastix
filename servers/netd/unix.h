/*
 * unix.h - host-testable AF_UNIX socket engine for netd (SOCK_STREAM, SOCK_DGRAM,
 * SOCK_SEQPACKET, socketpair, filesystem + abstract bind, SCM_RIGHTS + cycle GC,
 * SCM_CREDENTIALS / SO_PEERCRED). Zero seL4 dependencies.
 */
#ifndef NETD_UNIX_H
#define NETD_UNIX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/net_proto.h>

/* Socket readiness event bits (shared with poll/epoll in Step 7C). */
#define UNIX_EV_IN    0x01u
#define UNIX_EV_OUT   0x02u
#define UNIX_EV_HUP   0x04u
#define UNIX_EV_ERR   0x08u
#define UNIX_EV_RDHUP 0x10u

struct unix_caller {
    uint32_t slot;
    uint32_t pid;
    uint32_t tid;
    uint32_t uid;
    uint32_t gid;
    bool nonblock;
};

struct unix_park {
    bool park;
    uint32_t sock_idx;
    uint32_t want_events;
    uint64_t deadline_ns;
};

struct unix_stats {
    uint32_t active_socks;
    uint32_t inflight_pins;
    uint32_t gc_broken;
};

struct unix_ops {
    int64_t (*install_fd)(void *ctx, uint32_t slot, uint32_t pid, uint32_t obj, uint32_t flags);
    int64_t (*bind_path)(void *ctx, uint32_t slot, uint32_t pid, const char *path, uint64_t *key);
    int64_t (*resolve_path)(void *ctx, uint32_t slot, uint32_t pid, const char *path,
                            uint64_t *key);
    int64_t (*pin_fd)(void *ctx, uint32_t slot, uint32_t pid, int32_t fd, uint32_t *owner,
                      uint32_t *obj);
    int64_t (*install_pinned)(void *ctx, uint32_t slot, uint32_t pid, uint32_t pin, bool cloexec);
    void (*unpin_fds)(void *ctx, const uint32_t *pins, unsigned count);
    uint32_t (*pin_refs)(void *ctx, uint32_t pin);
    void (*signal_pid)(void *ctx, uint32_t pid, uint32_t tid, int sig);
    void (*wake_sock)(void *ctx, uint32_t sock_idx, uint32_t events);
    uint64_t (*now_ns)(void *ctx);
};

void unix_init(const struct unix_ops *ops, void *ctx);

/* Socket lifecycle & creation. */
int64_t unix_socket(const struct unix_caller *c, uint32_t type_flags, uint32_t proto);
int64_t unix_socketpair(const struct unix_caller *c, uint32_t type_flags, uint32_t proto,
                        int32_t out_fds[2]);
void unix_on_release(uint32_t obj);
void unix_gc(void);

/* Connection management & addressing. */
int64_t unix_bind(const struct unix_caller *c, uint32_t obj, const uint8_t *addr, uint32_t alen);
int64_t unix_listen(const struct unix_caller *c, uint32_t obj, int32_t backlog);
int64_t unix_accept(const struct unix_caller *c, uint32_t obj, uint32_t flags, uint8_t *out_addr,
                    uint32_t *out_alen, struct unix_park *pk);
int64_t unix_connect(const struct unix_caller *c, uint32_t obj, const uint8_t *addr, uint32_t alen,
                     struct unix_park *pk);
int64_t unix_getsockname(uint32_t obj, uint8_t *out_addr, uint32_t *out_alen);
int64_t unix_getpeername(uint32_t obj, uint8_t *out_addr, uint32_t *out_alen);
int64_t unix_shutdown(uint32_t obj, int32_t how);

/* Data & ancillary I/O. */
int64_t unix_send(const struct unix_caller *c, uint32_t obj, const void *data, size_t len,
                  uint32_t flags, const uint8_t *addr, uint32_t alen, const uint8_t *ctrl,
                  uint32_t clen, struct unix_park *pk);
int64_t unix_recv(const struct unix_caller *c, uint32_t obj, void *data, size_t len, uint32_t flags,
                  uint8_t *out_addr, uint32_t *out_alen, uint8_t *out_ctrl, uint32_t *out_clen,
                  uint32_t *out_flags, struct unix_park *pk);

/* Options, ioctl, readiness, stats. */
int64_t unix_setsockopt(uint32_t obj, int32_t level, int32_t optname, const uint8_t *val,
                        uint32_t vlen);
int64_t unix_getsockopt(uint32_t obj, int32_t level, int32_t optname, uint8_t *val, uint32_t *vlen);
int64_t unix_ioctl(uint32_t obj, uint64_t req, int32_t *arg_io);
uint32_t unix_poll_events(uint32_t obj);
/* How often data arrived at the socket and space was freed for it (0, 0 for a stale object). */
void unix_poll_seqs(uint32_t obj, uint32_t *in_seq, uint32_t *out_seq);
struct unix_stats unix_get_stats(void);

#endif /* NETD_UNIX_H */
