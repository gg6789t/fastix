# `ttyd` — Terminal & PTY Server (Rank 40)

`ttyd` is the isolated terminal and pseudo-terminal (PTY) server (AGENTS.md 6.3 E, 6.4, 14.5; `docs/adr/0013-ttyd.md`). It runs as PID 3 at IPC rank 40 (below user apps at rank 50; above `vfsd` at 30, `uart_pl011` at 20, and `procd` at 10).

## Responsibilities
- Owns `/dev/console`, `/dev/tty`, `/dev/ptmx`, and up to 32 active PTY pairs (`/dev/pts/0`..`/dev/pts/31`).
- Implements the full POSIX `<termios.h>` line discipline (`ldisc.c`, host-tested with ASan+UBSan): `c_iflag`, `c_oflag` (`OPOST`/`ONLCR`/`OCRNL`/`ONOCR`/`ONLRET`/`TAB3`), `c_lflag`, canonical line editing (`VERASE`+`IUTF8`, `VKILL`, `VWERASE`, `VEOF`, `VEOL`/`VEOL2`, `VLNEXT`), `ECHO*`, `ISIG` (`SIGINT`/`SIGQUIT`/`SIGTSTP`), `IXON`/`IXANY`, `TCFLSH`/`TCXONC`, and all four `VMIN`/`VTIME` cases.
- Manages controlling terminals and job control (`TIOCSCTTY`, `TIOCNOTTY`, `TIOCGPGRP`, `TIOCSPGRP`, `TIOCGSID`, `SIGTTIN`, `TOSTOP`+`SIGTTOU`, `SIGWINCH`, `SIGHUP`).
- Parks blocking readers/writers using a 32-slot pre-allocated MCS `seL4_ReplyObject` pool, waking callers with `-FASTIX_EAGAIN` + `FASTIX_TTY_RETRY*` so `ttyd` never touches a parked process's memory after parking.

## IPC Operations
- **From user processes (Rank 50 → 40, `FASTIX_CAP_TTYD_EP`):** `FASTIX_TTY_OPEN`, `FASTIX_SYS_read`, `FASTIX_SYS_write`, `FASTIX_SYS_ioctl`, `FASTIX_TTY_TEST_STATS`.
- **Downward to `vfsd` (Rank 40 → 30):** `FASTIX_VFS_TTYD_INSTALL`, `FASTIX_VFS_TTYD_POLL_REL`, `FASTIX_VFS_TTYD_PTS_MASK`.
- **Downward to `uart_pl011` (Rank 40 → 20):** `UART_OP_SET_NTFN`, `UART_OP_READ`, `UART_OP_WRITE`.
- **Downward to `procd` (Rank 40 → 10):** `FASTIX_SRV_GET_DRV_EP` (`UART` only), `FASTIX_SRV_TTY_SIGNAL_PGID`, `FASTIX_SRV_TTY_PGID_IN_SID`, `FASTIX_SRV_TTY_PULL_CANCEL`, `FASTIX_SRV_TTY_PROCD_EXIT_SID`, `FASTIX_SRV_TTY_SET_TIMER`.
- **Async upward wakes (notifications only):** `FASTIX_TTYD_WAKE_{UART,VFS,CANCEL,TIMER}`.
- **To `netd` (Rank 40 peer, strictly acyclic / zero blocking IPC):** publishes atomic `POLL*` masks with input and output event counters into the shared 4 KB page at `FASTIX_TTY_READY_VADDR` (RW in `ttyd`, RO in `netd`) and sends async `seL4_Signal` on `FASTIX_CAP_NETD_EP` (`FASTIX_NETD_WAKE_TTY`) when a slot changes.

## Data Structures & Locks
- `ttys[1 + 32]` (console + 32 PTY slots, each containing `struct ldisc` with 4 KB input/output rings).
- `waiters[32]` + `free_replies[32]` (fixed-size MCS reply pool).
- Single-threaded event loop: **no internal locks** (zero lock contention, zero deadlock risk).
