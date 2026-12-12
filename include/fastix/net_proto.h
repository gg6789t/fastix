/*
 * fastix/net_proto.h - socket ABI constants (aligned with musl AArch64), client <-> netd
 * marshalled I/O window wire format, and netd <-> vfsd / procd protocols (AGENTS.md 6.3 F, 14.5).
 */
#ifndef FASTIX_NET_PROTO_H
#define FASTIX_NET_PROTO_H

#ifndef __ASSEMBLER__
#include <stdint.h>
#endif

#include <fastix/config.h>
#include <fastix/cspace.h>

/* Address families (match musl <sys/socket.h>). */
#define FASTIX_AF_UNSPEC 0U
#define FASTIX_AF_UNIX   1U
#define FASTIX_AF_INET   2U
#define FASTIX_AF_INET6  10U

/* Socket types and creation flags. */
#define FASTIX_SOCK_STREAM    1U
#define FASTIX_SOCK_DGRAM     2U
#define FASTIX_SOCK_RAW       3U
#define FASTIX_SOCK_SEQPACKET 5U
#define FASTIX_SOCK_TYPE_MASK 0xFFU
#define FASTIX_SOCK_NONBLOCK  04000U
#define FASTIX_SOCK_CLOEXEC   02000000U

/* shutdown() modes. */
#define FASTIX_SHUT_RD   0
#define FASTIX_SHUT_WR   1
#define FASTIX_SHUT_RDWR 2

/* Message flags (match musl <sys/socket.h>). */
#define FASTIX_MSG_PEEK         0x0002U
#define FASTIX_MSG_CTRUNC       0x0008U
#define FASTIX_MSG_TRUNC        0x0020U
#define FASTIX_MSG_DONTWAIT     0x0040U
#define FASTIX_MSG_EOR          0x0080U
#define FASTIX_MSG_WAITALL      0x0100U
#define FASTIX_MSG_NOSIGNAL     0x4000U
#define FASTIX_MSG_CMSG_CLOEXEC 0x40000000U

/* Socket option levels & SOL_SOCKET options. */
#define FASTIX_SOL_SOCKET    1
#define FASTIX_SOL_IP        0
#define FASTIX_SOL_TCP       6
#define FASTIX_SOL_IPV6      41
#define FASTIX_SO_REUSEADDR  2
#define FASTIX_SO_TYPE       3
#define FASTIX_SO_ERROR      4
#define FASTIX_SO_BROADCAST  6
#define FASTIX_SO_SNDBUF     7
#define FASTIX_SO_RCVBUF     8
#define FASTIX_SO_KEEPALIVE  9
#define FASTIX_SO_LINGER     13
#define FASTIX_SO_REUSEPORT  15
#define FASTIX_SO_PASSCRED   16
#define FASTIX_SO_PEERCRED   17
#define FASTIX_SO_RCVTIMEO   20
#define FASTIX_SO_SNDTIMEO   21
#define FASTIX_SO_ACCEPTCONN 30
#define FASTIX_SO_PROTOCOL   38
#define FASTIX_SO_DOMAIN     39

/* Ancillary message types (SOL_SOCKET). */
#define FASTIX_SCM_RIGHTS      1
#define FASTIX_SCM_CREDENTIALS 2

/* Limits for netd. */
#define FASTIX_NETD_MAX_WAITERS 32U /* pre-allocated MCS reply objects in slots 16..47 */
#define FASTIX_NETD_MAX_SOCKS   256U
#define FASTIX_NETD_MAX_PINS    512U /* vfsd pinned OFDs for in-flight SCM_RIGHTS */
#define FASTIX_UNIX_PATH_MAX    108U
#define FASTIX_NET_ADDR_MAX     128U /* covers sockaddr_storage / sockaddr_un */
#define FASTIX_NET_CTRL_MAX     2048U
#define FASTIX_NET_DATA_MAX     (FASTIX_IOWIN_STRIDE - 4096U)

/* Retry-on-wake tokens returned in MR1 with MR0 = -FASTIX_EAGAIN (matches ttyd pattern). */
#define FASTIX_NET_RETRY       1ULL
#define FASTIX_NET_RETRY_TIMED 2ULL

/* Async wake notification bits on netd's bound notification (upper nibble = BADGE_NOTIFY). */
#define FASTIX_NETD_WAKE_BASE      ((uint64_t)FASTIX_BADGE_NOTIFY << FASTIX_BADGE_TYPE_SHIFT)
#define FASTIX_NETD_WAKE_BIT_NET   (1ULL << 0)
#define FASTIX_NETD_WAKE_BIT_VFS   (1ULL << 1)
#define FASTIX_NETD_WAKE_BIT_CAN   (1ULL << 2)
#define FASTIX_NETD_WAKE_BIT_TMR   (1ULL << 3)
#define FASTIX_NETD_WAKE_BIT_PROCD (1ULL << 4)
#define FASTIX_NETD_WAKE_BIT_TTY   (1ULL << 5)
#define FASTIX_NETD_WAKE_NET       (FASTIX_NETD_WAKE_BASE | FASTIX_NETD_WAKE_BIT_NET)
#define FASTIX_NETD_WAKE_VFS       (FASTIX_NETD_WAKE_BASE | FASTIX_NETD_WAKE_BIT_VFS)
#define FASTIX_NETD_WAKE_CANCEL    (FASTIX_NETD_WAKE_BASE | FASTIX_NETD_WAKE_BIT_CAN)
#define FASTIX_NETD_WAKE_TIMER     (FASTIX_NETD_WAKE_BASE | FASTIX_NETD_WAKE_BIT_TMR)
#define FASTIX_NETD_WAKE_PROCD     (FASTIX_NETD_WAKE_BASE | FASTIX_NETD_WAKE_BIT_PROCD)
#define FASTIX_NETD_WAKE_TTY       (FASTIX_NETD_WAKE_BASE | FASTIX_NETD_WAKE_BIT_TTY)

/* netd -> procd server calls (Rank 40 -> Rank 10, FASTIX_SRVID_NETD). */
#define FASTIX_SRV_NET_POLL_CANCEL 0xE30 /* -> MR0 count (0..4), MR1..MR4 pid<<32|tid */
#define FASTIX_SRV_NET_SET_TIMER   0xE31 /* MR0 deadline_ns (0=disarm) -> MR0 0 */
#define FASTIX_SRV_NET_SIGNAL_PID  0xE32 /* MR0 pid, MR1 sig -> MR0 0/-errno */

/* netd -> vfsd server calls (Rank 40 -> Rank 30, FASTIX_SRVID_NETD). */
#define FASTIX_VFS_NETD_INSTALL      0xE50 /* MR0 slot, MR1 pid, MR2 obj, MR3 flags -> fd/-err */
#define FASTIX_VFS_NETD_POLL_REL     0xE51 /* -> MR0 count(0..4), MR1..MR4 released net_obj */
#define FASTIX_VFS_NETD_BIND_SOCK    0xE52 /* MR0 slot, MR1 pid, MR2 path_u -> MR0 0/-e, MR1 key */
#define FASTIX_VFS_NETD_RESOLVE_SOCK 0xE53 /* MR0 slot, MR1 pid, MR2 path_u -> MR0 0/-e, MR1 key */
#define FASTIX_VFS_NETD_PIN_FD 0xE54 /* MR0 slot, MR1 pid, MR2 fd -> MR0 pin, MR1 own, MR2 obj */
#define FASTIX_VFS_NETD_INSTALL_PINNED \
    0xE55                              /* MR0 slot, MR1 pid, MR2 pin, MR3 cloexec -> fd/-err */
#define FASTIX_VFS_NETD_UNPIN    0xE56 /* MR0..MR3 pin_ids -> MR0 0 */
#define FASTIX_VFS_NETD_PIN_REFS 0xE57 /* MR0 pin_id -> MR0 ofd->refs (0 if invalid) */

/* Test-only netd call (debug/test builds): MR1=active_socks, MR2=waiters, MR3=inflight_pins. */
#define FASTIX_NET_TEST_STATS 0xF40

#ifndef __ASSEMBLER__

struct fastix_sockaddr_un {
    uint16_t sun_family;
    char sun_path[FASTIX_UNIX_PATH_MAX];
};

struct fastix_ucred {
    int32_t pid;
    uint32_t uid;
    uint32_t gid;
};

struct fastix_linger {
    int32_t l_onoff;
    int32_t l_linger;
};

struct fastix_cmsghdr {
    uint32_t cmsg_len;
    uint32_t _pad1;
    int32_t cmsg_level;
    int32_t cmsg_type;
};

struct fastix_msghdr {
    uint64_t msg_name;
    uint32_t msg_namelen;
    uint32_t _pad0;
    uint64_t msg_iov;
    int32_t msg_iovlen;
    int32_t _pad1;
    uint64_t msg_control;
    uint32_t msg_controllen;
    uint32_t _pad2;
    int32_t msg_flags;
    int32_t _pad3;
};

/*
 * Window layout for client -> netd socket calls (placed at offset 0 of caller's 64 KB I/O window):
 *   [0 .. 4095]   : struct fastix_net_win (addr, opt/ctrl/path, out_addr, out_ctrl, metadata)
 *   [4096 .. 65535]: payload data buffer (up to FASTIX_NET_DATA_MAX = 60 KB)
 */
#define FASTIX_NET_WIN_DATA_OFF 4096U

struct fastix_net_win {
    int32_t fd;
    int32_t level;
    int32_t optname;
    uint32_t flags;
    uint32_t addr_len;
    uint32_t ctrl_len;
    uint32_t data_len;
    uint32_t out_flags;
    uint32_t out_addr_len;
    uint32_t out_ctrl_len;
    int32_t fd2; /* socketpair second fd / accept4 result */
    uint32_t _pad;
    uint8_t addr[FASTIX_NET_ADDR_MAX];
    uint8_t ctrl[FASTIX_NET_CTRL_MAX];
    char unix_path[FASTIX_UNIX_PATH_MAX + 1U];
};
_Static_assert(sizeof(struct fastix_net_win) <= FASTIX_NET_WIN_DATA_OFF,
               "fastix_net_win exceeds 4 KB header area");

/* Packed object token stored in vfsd OFD and fdexp (27-bit index: 12-bit slot | 15-bit gen). */
#define FASTIX_NET_OBJ_SLOT_MASK 0x0FFFu
#define FASTIX_NET_OBJ_GEN_SHIFT 12u
#define FASTIX_NET_OBJ_GEN_MASK  0x7FFFu

static inline uint32_t fastix_net_obj_make(uint32_t idx, uint32_t gen)
{
    return (idx & FASTIX_NET_OBJ_SLOT_MASK) |
           ((gen & FASTIX_NET_OBJ_GEN_MASK) << FASTIX_NET_OBJ_GEN_SHIFT);
}

static inline uint32_t fastix_net_obj_slot(uint32_t obj)
{
    return obj & FASTIX_NET_OBJ_SLOT_MASK;
}

static inline uint32_t fastix_net_obj_gen(uint32_t obj)
{
    return (obj >> FASTIX_NET_OBJ_GEN_SHIFT) & FASTIX_NET_OBJ_GEN_MASK;
}

#endif /* !__ASSEMBLER__ */
#endif /* FASTIX_NET_PROTO_H */
