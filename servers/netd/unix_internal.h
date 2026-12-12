/*
 * unix_internal.h - internal AF_UNIX socket structures and ring/helper prototypes
 * shared between unix.c (lifecycle, bind/listen/accept/connect, options, GC) and
 * unix_io.c (send/recv, SCM_RIGHTS, SCM_CREDENTIALS).
 */
#ifndef NETD_UNIX_INTERNAL_H
#define NETD_UNIX_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/net_proto.h>

#include "unix.h"

#define UNIX_BUF_CAP     65536u
#define UNIX_PKT_CAP     64u
#define UNIX_MAX_BACKLOG 32u
#define UNIX_MAX_RIGHTS  16u

static inline uint32_t unix_cmsg_align(uint32_t x)
{
    return (x + 7u) & ~7u;
}

enum unix_state {
    UST_FREE = 0,
    UST_UNBOUND,
    UST_BOUND,
    UST_LISTENING,
    UST_CONNECTED,
    UST_CLOSED,
};

enum unix_addr_kind {
    UADDR_NONE = 0,
    UADDR_FS,
    UADDR_ABSTRACT,
};

struct unix_right {
    uint32_t pin_id;
    uint32_t net_sock_idx;
    bool is_net_sock;
};

struct unix_pkt {
    uint32_t len;
    uint32_t orig_len;
    bool has_cred;
    struct fastix_ucred cred;
    uint16_t from_len;
    uint8_t from_addr[FASTIX_NET_ADDR_MAX];
    uint8_t n_rights;
    struct unix_right rights[UNIX_MAX_RIGHTS];
};

struct unix_sock {
    enum unix_state state;
    uint32_t idx;
    uint32_t gen;
    uint32_t sock_type; /* FASTIX_SOCK_{STREAM,DGRAM,SEQPACKET} */
    bool released;      /* true once vfsd dropped last external OFD ref */
    bool in_backlog;    /* true while queued in listener->backlog */
    bool shut_rd;
    bool shut_wr;
    bool passcred;
    bool reuseaddr;
    bool reuseport;
    bool keepalive;
    bool broadcast;
    int32_t so_error;
    int32_t sndbuf;
    int32_t rcvbuf;
    uint64_t rcvtimeo_ns;
    uint64_t sndtimeo_ns;
    struct fastix_linger linger;

    enum unix_addr_kind addr_kind;
    uint64_t fs_key;
    uint32_t addr_len; /* bytes in sun_path (including NUL for FS, leading NUL for ABSTRACT) */
    uint8_t addr_path[FASTIX_UNIX_PATH_MAX];

    int32_t peer; /* -1 if none */
    int32_t listener;
    struct fastix_ucred peercred;
    struct fastix_ucred bound_cred;
    bool has_peercred;

    /* Accept queue (UST_LISTENING). */
    uint32_t backlog_max;
    uint32_t backlog_head;
    uint32_t backlog_tail;
    uint32_t backlog_len;
    uint32_t backlog[UNIX_MAX_BACKLOG];

    /* Receive ring buffer and packet metadata ring indices (storage in u_rx_bufs / u_pkts). */
    uint32_t rx_head;
    uint32_t rx_tail;
    uint32_t rx_used;
    uint32_t pkt_head;
    uint32_t pkt_tail;
    uint32_t pkt_len;

    uint32_t in_seq, out_seq; /* data arrivals and space freed (fastix/poll_abi.h ready word) */
};

extern struct unix_sock u_socks[FASTIX_NETD_MAX_SOCKS];
extern struct unix_pkt u_pkts[FASTIX_NETD_MAX_SOCKS][UNIX_PKT_CAP];
extern uint8_t u_rx_bufs[FASTIX_NETD_MAX_SOCKS][UNIX_BUF_CAP];
extern const struct unix_ops *u_ops;
extern void *u_ctx;
extern uint32_t u_active_socks;
extern uint32_t u_inflight_pins;
extern uint32_t u_inflight_net_pins;
extern uint32_t u_gc_broken;

struct unix_sock *unix_lookup(uint32_t obj);
struct unix_sock *unix_find_bound(const struct unix_caller *c, const uint8_t *addr, uint32_t alen,
                                  int64_t *err_out);
void unix_format_addr(const struct unix_sock *s, uint8_t *out, uint32_t *out_len);
void unix_unpin_pkt(struct unix_pkt *p);
void unix_drain_rx(struct unix_sock *s);
void unix_wake(uint32_t idx, uint32_t events); /* new events on the socket: count and wake */
void unix_wake_waiters(uint32_t idx, uint32_t events); /* wake blocked callers only */
void unix_park_set(struct unix_park *pk, uint32_t idx, uint32_t ev, uint64_t timeout_ns);
void unix_reclaim_sock(struct unix_sock *s);

#endif /* NETD_UNIX_INTERNAL_H */
