# netd — Network, Unix-Domain Socket & Readiness Server

`netd` (PID 4, Rank 40) is a single-threaded seL4 OS server spawned by `procd` at boot. It owns `AF_UNIX` sockets and coordinates `poll`, `select` and `epoll` across servers. TCP/IP is planned for Phase 7D. See [ADR 0015](../../docs/adr/0015-netd.md).

## Responsibilities
- Serve `AF_UNIX` sockets (`SOCK_STREAM`, `SOCK_DGRAM`, `SOCK_SEQPACKET`, `socketpair`, filesystem-bound `S_IFSOCK` and abstract namespace, `SCM_RIGHTS` FD passing with cycle GC, `SCM_CREDENTIALS` / `SO_PEERCRED`).
- Serve unified event multiplexing (`ppoll`, `pselect6` via `libfastix_sys`, `epoll_create1`, `epoll_ctl`, `epoll_pwait` with level-triggered, `EPOLLET`, `EPOLLONESHOT`, and `EPOLLRDHUP`) across sockets, pipes, PTYs, eventfd, timerfd, signalfd, and regular files.
- Track new input and free space with event counters. Drop watches whose descriptor now names another object. Allow one level of nested epoll.
- Check for pending signals before parking. Retry poll calls with the original deadline when all saved replies are busy. Wake waiters after a successful `epoll_ctl`.
- Read `ttyd` readiness zero-IPC from the shared 4 KB page at `FASTIX_TTY_READY_VADDR` (RO in `netd`, RW in `ttyd`) and query `procd` FD readiness downward in 4-object batches (`FASTIX_SRV_NET_POLL_PROCD`); never synchronously calls `ttyd`.
- Park blocking callers (`accept4`, `connect`, `send*`, `recv*`, `read`, `write`, `ppoll`, `epoll_pwait`) on a 32-slot MCS `seL4_ReplyObject` pool (`FASTIX_CAP_RINGS_L1_FIRST + 0..31`) and wake them with retry-on-wake (`-FASTIX_EAGAIN`, `MR1 = FASTIX_NET_RETRY`), timeout (`0` for poll/epoll, `-FASTIX_EAGAIN` for sock timeo), or signal/exit cancellation (`-FASTIX_EINTR`).
- Follow the strictly acyclic IPC rank order (AGENTS.md 14.5): `netd` (Rank 40) only makes synchronous `seL4_Call`s downward to `vfsd` (Rank 30), `virtio_net` (Rank 20), and `procd` (Rank 10). Upward events arrive solely via async `seL4_Notification` (`FASTIX_NETD_WAKE_*`).

## IPC Operations (`include/fastix/net_proto.h`, `include/fastix/poll_abi.h`)
- Direct MRs: `socket`, `socketpair`, `listen`, `shutdown`, `read`, `write`, `ioctl(FIONREAD)`, `epoll_create1`, `epoll_ctl`, `FASTIX_NET_TEST_STATS`.
- Client I/O window: `bind`, `connect`, `accept4`, `getsockname`, `getpeername`, `sendto`, `recvfrom`, `sendmsg`, `recvmsg`, `setsockopt`, `getsockopt`, `ppoll`, `epoll_pwait`.

## Main Data Structures & Locks
- `u_socks[FASTIX_NETD_MAX_SOCKS]` + separate demand-paged `u_rx_bufs`/`u_pkts` (`unix.c`, `unix_io.c`): 256 socket slots with 64 KB ring buffers, 64-entry packet metadata rings, 32-entry accept backlogs, and `SCM_RIGHTS` pin tracking + mark-and-sweep cycle GC.
- `ep_insts[FASTIX_NETD_MAX_EPOLLS]` + `ep_watches[64][512]` (`epoll.c`): up to 64 epoll instances with 512 watches each and fair round-robin delivery cursor.
- `waiters[FASTIX_NETD_MAX_WAITERS]` (`main.c`, `dispatch.c`): 32 MCS saved-reply waiter slots with single soonest-deadline timer armed via `procd`.
- **Locks:** None — `netd` is strictly single-threaded.
