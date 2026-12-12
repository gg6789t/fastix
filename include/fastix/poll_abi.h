/*
 * fastix/poll_abi.h - musl-aligned poll/epoll/timerfd/signalfd ABI constants, wire layouts,
 * ttyd->netd shared readiness page, and netd->procd downward readiness query protocol
 * (AGENTS.md 6.3 F, 14.5).
 */
#ifndef FASTIX_POLL_ABI_H
#define FASTIX_POLL_ABI_H

#ifndef __ASSEMBLER__
#include <stdint.h>
#endif

#include <fastix/config.h>

/* poll() / epoll() event bits (match musl <poll.h> and <sys/epoll.h>). */
#define FASTIX_POLLIN     0x0001u
#define FASTIX_POLLPRI    0x0002u
#define FASTIX_POLLOUT    0x0004u
#define FASTIX_POLLERR    0x0008u
#define FASTIX_POLLHUP    0x0010u
#define FASTIX_POLLNVAL   0x0020u
#define FASTIX_POLLRDNORM 0x0040u
#define FASTIX_POLLRDBAND 0x0080u
#define FASTIX_POLLWRNORM 0x0100u
#define FASTIX_POLLWRBAND 0x0200u
#define FASTIX_POLLRDHUP  0x2000u

#define FASTIX_EPOLLONESHOT (1u << 30)
#define FASTIX_EPOLLET      (1u << 31)

#define FASTIX_EPOLL_CTL_ADD 1
#define FASTIX_EPOLL_CTL_DEL 2
#define FASTIX_EPOLL_CTL_MOD 3

/* timerfd_create / timerfd_settime / signalfd4 flags (match musl O_NONBLOCK/O_CLOEXEC). */
#define FASTIX_TFD_NONBLOCK      04000u
#define FASTIX_TFD_CLOEXEC       02000000u
#define FASTIX_TFD_TIMER_ABSTIME 1u
#define FASTIX_SFD_NONBLOCK      04000u
#define FASTIX_SFD_CLOEXEC       02000000u

/* Limits for epoll and poll in netd. */
#define FASTIX_NETD_MAX_EPOLLS   64u
#define FASTIX_EPOLL_MAX_WATCH   512u /* covers 256 socks + 64 pipes + 16 PTYs + timers */
#define FASTIX_POLL_MAX_FDS      1024u
#define FASTIX_NET_OBJ_EPOLL_BIT 0x800u /* distinguishes epoll objs from socket objs in netd */

/* Shared 4 KB page written by ttyd (RW) and read by netd (RO) for zero-IPC TTY readiness. */
#define FASTIX_TTY_READY_VADDR 0x0000100000000000ULL
#define FASTIX_TTY_READY_SLOTS 128u /* covers console + 32 PTY masters + 32 PTY slaves */

/* netd -> procd downward calls (Rank 40 -> Rank 10, FASTIX_SRVID_NETD). */
#define FASTIX_SRV_NET_POLL_PROCD  0xE33 /* MR0 pid, MR1..MR4 objs -> MR0..MR3 ready words */
#define FASTIX_SRV_NET_SIG_PENDING 0xE34 /* MR0 pid, MR1 tid_slot+1 -> MR0 1 = interrupt it */

/*
 * Ready word: what one object reports to netd. Bits 0..15 are its POLL* mask, 16..39 count data
 * arrivals and 40..63 count space becoming free. A mask alone cannot show new data that came after
 * the reader emptied the object, and EPOLLET must report that.
 */
#define FASTIX_READY_IN_SHIFT  16u
#define FASTIX_READY_OUT_SHIFT 40u
#define FASTIX_READY_SEQ_MASK  0xFFFFFFu

#ifndef __ASSEMBLER__

static inline uint64_t fastix_ready_make(uint32_t mask, uint32_t in_seq, uint32_t out_seq)
{
    return (uint64_t)(mask & 0xFFFFu) |
           ((uint64_t)(in_seq & FASTIX_READY_SEQ_MASK) << FASTIX_READY_IN_SHIFT) |
           ((uint64_t)(out_seq & FASTIX_READY_SEQ_MASK) << FASTIX_READY_OUT_SHIFT);
}

static inline uint32_t fastix_ready_events(uint64_t word)
{
    return (uint32_t)(word & 0xFFFFu);
}

static inline uint32_t fastix_ready_in_seq(uint64_t word)
{
    return (uint32_t)(word >> FASTIX_READY_IN_SHIFT) & FASTIX_READY_SEQ_MASK;
}

static inline uint32_t fastix_ready_out_seq(uint64_t word)
{
    return (uint32_t)(word >> FASTIX_READY_OUT_SHIFT) & FASTIX_READY_SEQ_MASK;
}

struct fastix_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};
_Static_assert(sizeof(struct fastix_pollfd) == 8, "fastix_pollfd size");

struct fastix_epoll_event {
    uint32_t events;
    uint32_t _pad;
    uint64_t data;
};
_Static_assert(sizeof(struct fastix_epoll_event) == 16, "fastix_epoll_event size");

struct fastix_signalfd_siginfo {
    uint32_t ssi_signo;
    int32_t ssi_errno;
    int32_t ssi_code;
    uint32_t ssi_pid;
    uint32_t ssi_uid;
    int32_t ssi_fd;
    uint32_t ssi_tid;
    uint32_t ssi_band;
    uint32_t ssi_overrun;
    uint32_t ssi_trapno;
    int32_t ssi_status;
    int32_t ssi_int;
    uint64_t ssi_ptr;
    uint64_t ssi_utime;
    uint64_t ssi_stime;
    uint64_t ssi_addr;
    uint16_t ssi_addr_lsb;
    uint16_t __pad2;
    int32_t ssi_syscall;
    uint64_t ssi_call_addr;
    uint32_t ssi_arch;
    uint8_t __pad[28];
};
_Static_assert(sizeof(struct fastix_signalfd_siginfo) == 128, "signalfd_siginfo size");

struct fastix_tty_ready_page {
    uint64_t ready[FASTIX_TTY_READY_SLOTS]; /* ready words */
};
_Static_assert(sizeof(struct fastix_tty_ready_page) <= FASTIX_PAGE_SIZE, "tty ready page > 4 KB");

/*
 * Window layout for ppoll / epoll_pwait (placed at offset 0 of caller's 64 KB I/O window):
 *   ppoll:       [0..63] header, [64..] struct fastix_pollfd[nfds] (up to 1024 = 8 KB)
 *   epoll_pwait: [0..63] header, [64..] struct fastix_epoll_event[maxevents] (up to 512 = 8 KB)
 */
#define FASTIX_POLL_WIN_DATA_OFF 64u

struct fastix_poll_win {
    int32_t epfd;
    uint32_t count;       /* nfds (ppoll) or maxevents (epoll_pwait) */
    uint64_t timeout_ns;  /* 0 = immediate, UINT64_MAX = infinite, else relative ns */
    uint64_t deadline_ns; /* absolute monotonic deadline computed on first attempt (0 = none) */
    uint32_t flags;       /* bit 0: has_deadline (preserved across FASTIX_NET_RETRY!) */
    uint32_t _pad[9];
};
_Static_assert(sizeof(struct fastix_poll_win) == FASTIX_POLL_WIN_DATA_OFF, "poll_win header size");

#endif /* !__ASSEMBLER__ */
#endif /* FASTIX_POLL_ABI_H */
