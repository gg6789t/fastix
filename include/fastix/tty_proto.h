/*
 * fastix/tty_proto.h - termios/winsize ABI, TTY/PTY ioctls, and ttyd IPC protocols
 * (AGENTS.md 6.3 E, 6.4, 14.5; docs/adr/0013-ttyd.md). Values match musl AArch64.
 */
#ifndef FASTIX_TTY_PROTO_H
#define FASTIX_TTY_PROTO_H

#include <stdint.h>

#include <fastix/config.h>
#include <fastix/console.h>
#include <fastix/cspace.h>
#include <fastix/fs_abi.h>

/* PTY pool size (slots 0..31 -> /dev/pts/0 .. /dev/pts/31). */
#define FASTIX_MAX_PTYS 32u

/* ttyd MCS reply pool (lives in ttyd's root CNode slots FASTIX_CAP_RINGS_L1_FIRST..LAST). */
#define FASTIX_TTYD_MAX_WAITERS 32u

/* Termios structs (exact musl/Linux AArch64 layouts). */
#define FASTIX_NCCS 32u

struct fastix_termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t c_line;
    uint8_t c_cc[FASTIX_NCCS];
    uint8_t _pad[3];
    uint32_t c_ispeed;
    uint32_t c_ospeed;
};
_Static_assert(sizeof(struct fastix_termios) == 60, "struct termios must match musl AArch64");

struct fastix_winsize {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
};
_Static_assert(sizeof(struct fastix_winsize) == 8, "struct winsize must match musl AArch64");

/* c_cc indices */
#define FASTIX_VINTR    0u
#define FASTIX_VQUIT    1u
#define FASTIX_VERASE   2u
#define FASTIX_VKILL    3u
#define FASTIX_VEOF     4u
#define FASTIX_VTIME    5u
#define FASTIX_VMIN     6u
#define FASTIX_VSTART   8u
#define FASTIX_VSTOP    9u
#define FASTIX_VSUSP    10u
#define FASTIX_VEOL     11u
#define FASTIX_VREPRINT 12u
#define FASTIX_VDISCARD 13u
#define FASTIX_VWERASE  14u
#define FASTIX_VLNEXT   15u
#define FASTIX_VEOL2    16u

/* c_iflag bits */
#define FASTIX_IGNBRK 0000001u
#define FASTIX_BRKINT 0000002u
#define FASTIX_IGNPAR 0000004u
#define FASTIX_ISTRIP 0000040u
#define FASTIX_INLCR  0000100u
#define FASTIX_IGNCR  0000200u
#define FASTIX_ICRNL  0000400u
#define FASTIX_IXON   0002000u
#define FASTIX_IXANY  0004000u
#define FASTIX_IXOFF  0010000u
#define FASTIX_IUTF8  0040000u

/* c_oflag bits */
#define FASTIX_OPOST  0000001u
#define FASTIX_ONLCR  0000004u
#define FASTIX_OCRNL  0000010u
#define FASTIX_ONOCR  0000020u
#define FASTIX_ONLRET 0000040u
#define FASTIX_TABDLY 0014000u
#define FASTIX_TAB3   0014000u

/* c_cflag bits */
#define FASTIX_B38400 0000017u
#define FASTIX_CS8    0000060u
#define FASTIX_CREAD  0000200u
#define FASTIX_HUPCL  0002000u
#define FASTIX_CLOCAL 0004000u

/* c_lflag bits */
#define FASTIX_ISIG    0000001u
#define FASTIX_ICANON  0000002u
#define FASTIX_ECHO    0000010u
#define FASTIX_ECHOE   0000020u
#define FASTIX_ECHOK   0000040u
#define FASTIX_ECHONL  0000100u
#define FASTIX_NOFLSH  0000200u
#define FASTIX_TOSTOP  0000400u
#define FASTIX_ECHOCTL 0001000u
#define FASTIX_ECHOKE  0004000u
#define FASTIX_IEXTEN  0100000u

/* tcflush / tcflow selectors */
#define FASTIX_TCOOFF    0u
#define FASTIX_TCOON     1u
#define FASTIX_TCIOFF    2u
#define FASTIX_TCION     3u
#define FASTIX_TCIFLUSH  0u
#define FASTIX_TCOFLUSH  1u
#define FASTIX_TCIOFLUSH 2u

/* TTY/PTY ioctl numbers (FASTIX_TCGETS, FASTIX_TIOCGWINSZ, FASTIX_FIONREAD/BIO live in fs_abi.h) */
#define FASTIX_TCSETS     0x5402u
#define FASTIX_TCSETSW    0x5403u
#define FASTIX_TCSETSF    0x5404u
#define FASTIX_TCSBRK     0x5409u
#define FASTIX_TCXONC     0x540Au
#define FASTIX_TCFLSH     0x540Bu
#define FASTIX_TIOCSCTTY  0x540Eu
#define FASTIX_TIOCGPGRP  0x540Fu
#define FASTIX_TIOCSPGRP  0x5410u
#define FASTIX_TIOCOUTQ   0x5411u
#define FASTIX_TIOCSWINSZ 0x5414u
#define FASTIX_TIOCNOTTY  0x5422u
#define FASTIX_TIOCGSID   0x5429u
#define FASTIX_TIOCGPTN   0x80045430u
#define FASTIX_TIOCSPTLCK 0x40045431u
#define FASTIX_TIOCGPTLCK 0x80045439u

/* Device tokens returned in MR2 with -FASTIX_ESTALEFD + MR1=FASTIX_OWNER_TTYD on openat(). */
#define FASTIX_TTYDEV_CONSOLE  1u
#define FASTIX_TTYDEV_CTTY     2u
#define FASTIX_TTYDEV_PTMX     3u
#define FASTIX_TTYDEV_VT_BASE  4u  /* + zero-based VT index */
#define FASTIX_TTYDEV_PTS_BASE 16u /* FASTIX_TTYDEV_PTS_BASE + n -> /dev/pts/n */

/* tty_obj_id encoding inside the 27-bit fdexp index (bit 27 is FASTIX_FDEXP_NONBLOCK):
 *   bits 7..0  = endpoint slot: 1 = console, 2 + 2*n = pty n master, 3 + 2*n = pty n slave
 *   bits 26..8 = 19-bit generation counter (rejects stale handles after PTY reuse) */
#define FASTIX_TTY_SLOT_CONSOLE 1u
/* tty1 aliases console. The remaining virtual consoles follow the PTY pairs. */
#define FASTIX_TTY_SLOT_TTY2    (2u + 2u * FASTIX_MAX_PTYS)
#define FASTIX_TTY_SLOT_END     (FASTIX_TTY_SLOT_TTY2 + FASTIX_VT_COUNT - 1u)
#define FASTIX_TTY_SLOT_MASK    0xFFu
#define FASTIX_TTY_GEN_SHIFT    8u
#define FASTIX_TTY_GEN_MASK     0x7FFFFu

static inline uint32_t fastix_tty_obj_make(uint32_t slot, uint32_t gen)
{
    return ((gen & FASTIX_TTY_GEN_MASK) << FASTIX_TTY_GEN_SHIFT) | (slot & FASTIX_TTY_SLOT_MASK);
}

static inline uint32_t fastix_tty_obj_slot(uint32_t obj)
{
    return obj & FASTIX_TTY_SLOT_MASK;
}

static inline uint32_t fastix_tty_obj_gen(uint32_t obj)
{
    return (obj >> FASTIX_TTY_GEN_SHIFT) & FASTIX_TTY_GEN_MASK;
}

/* Client -> ttyd IPC label (Rank 50 -> Rank 40; normal read/write/ioctl/fstat use FASTIX_SYS_*). */
#define FASTIX_TTY_OPEN       0x300 /* MR0=dev_token, MR1=open_flags -> MR0=fd or -errno */
#define FASTIX_TTY_TEST_STATS 0xF30 /* debug/test: -> MR0=0, MR1=active_ptys, MR2=waiters */

/* MR1 values returned with MR0=-FASTIX_EAGAIN when ttyd wakes a parked caller to retry safely. */
#define FASTIX_TTY_RETRY       1u /* data/space ready; caller retries read/write */
#define FASTIX_TTY_RETRY_TIMED 2u /* VTIME inter-byte timer expired; retry with a[3]=1 */

/* ttyd -> vfsd downward server calls (Rank 40 -> Rank 30, FASTIX_BADGE_SERVER, SRVID_TTYD). */
#define FASTIX_VFS_TTYD_INSTALL \
    0xE30 /* MR0=slot, MR1=pid, MR2=tty_obj, MR3=flags -> MR0=fd or -errno */
#define FASTIX_VFS_TTYD_POLL_REL 0xE31 /* -> MR0=count(0..4), MR1..MR4=released tty_obj ids */
#define FASTIX_VFS_TTYD_PTS_MASK 0xE32 /* MR0=active 32-bit pts mask -> MR0=0 */

/* ttyd -> procd downward server calls (Rank 40 -> Rank 10, FASTIX_BADGE_SERVER, SRVID_TTYD). */
#define FASTIX_SRV_TTY_SIGNAL_PGID 0xE40 /* MR0=pgid, MR1=sig -> MR0=0/-errno */
#define FASTIX_SRV_TTY_PGID_IN_SID 0xE41 /* MR0=pgid, MR1=sid -> MR0=1(yes)/0(no) */
#define FASTIX_SRV_TTY_PULL_CANCEL \
    0xE42 /* -> MR0=count(0..3), MR1..MR3=(pid<<32|tid) cancelled waiters */
#define FASTIX_SRV_TTY_SET_TIMER 0xE43 /* MR0=mono_deadline_ns (0=disarm) -> MR0=0 */
#define FASTIX_SRV_TTY_PROCD_EXIT_SID \
    0xE44 /* -> MR0=count(0..4), MR1..MR4=exited session leader sids */

/* Async wake badge bits OR'd into ttyd's notification cap (Rank 10/20/30 -> Rank 40 upward). */
#define FASTIX_TTYD_WAKE_BASE       ((uint64_t)FASTIX_BADGE_NOTIFY << FASTIX_BADGE_TYPE_SHIFT)
#define FASTIX_TTYD_WAKE_BIT_UART   (1ULL << 0) /* uart_pl011 RX bytes available */
#define FASTIX_TTYD_WAKE_BIT_VFS    (1ULL << 1) /* vfsd queued TTY OFD release(s) */
#define FASTIX_TTYD_WAKE_BIT_CANCEL (1ULL << 2) /* procd signalled a thread (EINTR) */
#define FASTIX_TTYD_WAKE_BIT_TIMER  (1ULL << 3) /* procd VTIME deadline expired */
#define FASTIX_TTYD_WAKE_UART       (FASTIX_TTYD_WAKE_BASE | FASTIX_TTYD_WAKE_BIT_UART)
#define FASTIX_TTYD_WAKE_VFS        (FASTIX_TTYD_WAKE_BASE | FASTIX_TTYD_WAKE_BIT_VFS)
#define FASTIX_TTYD_WAKE_CANCEL     (FASTIX_TTYD_WAKE_BASE | FASTIX_TTYD_WAKE_BIT_CANCEL)
#define FASTIX_TTYD_WAKE_TIMER      (FASTIX_TTYD_WAKE_BASE | FASTIX_TTYD_WAKE_BIT_TIMER)

#endif /* FASTIX_TTY_PROTO_H */
