# procd

The seL4 root task and process executive (AGENTS.md 6.3 B).

**Current (Phase 7A–7C):** procd boots, switches to its own two-level CSpace, copies `initramfs.cpio`
into shared read-only frames, spawns isolated `devd` (Rank 20), `vfsd` (PID 2, Rank 30),
`ttyd` (PID 3, Rank 40), and `netd` (PID 4, Rank 40), starts PID 1 from `/sbin/init` if present in
`initramfs.cpio` else `/bin/vmtest`, and serves process lifecycle, VM (including file-backed
`mmap`/`msync` over the unified page cache), signals, timers, threads, futex, pipes (up to 128),
`eventfd2`, `timerfd_*`, `signalfd4`, file-backed `execve`/`posix_spawn_fast`,
`reboot`/`sysinfo`/`getgroups`/`setgroups`, and downward Rank 20/30/40 → Rank 10 server control
calls in a single-threaded event loop.

- **IPC operations:**
  - Process & thread: `exit` (thread), `exit_group`, `fork`, `vfork`, `posix_spawn_fast`, `execve`
    (ELF64 + `#!` depth <= 4), `wait4` (pid/-1/0/-pgid, `WNOHANG`/`WUNTRACED`/`WCONTINUED`), `waitid` (`P_ALL`/`P_PID`/`P_PGID`,
    `WEXITED`/`WSTOPPED`/`WCONTINUED`/`WNOHANG`/`WNOWAIT`, SIGCHLD `siginfo`),
    `thread_create`, `set_tid_address`, `set_tls`, `getpid`/`getppid`/`gettid`,
    `getpgid`/`setpgid`/`getsid`/`setsid`, `get/set{uid,euid,reuid,resuid,gid,egid,regid,resgid}`,
    `umask`, `sched_yield`, `sched_getaffinity`/`setaffinity`, `uname`/`sethostname`/`setdomainname`,
    `getrlimit`/`setrlimit`/`prlimit64` (enforcing `RLIMIT_DATA`, `RLIMIT_NPROC`, and syncing
    `RLIMIT_NOFILE` to `procinfo` for `vfsd`), `times`, `getrusage`, `getgroups`/`setgroups`
    (`FASTIX_NGROUPS_MAX=32` synced to `procinfo`), `sysinfo`, `reboot`.
  - Memory: `brk`, `mmap` (anonymous and file-backed `MAP_PRIVATE`/`MAP_SHARED`), `munmap`,
    `mprotect`, `msync`, `madvise`, `mremap`.
  - Signals: `rt_sigaction`, `rt_sigprocmask`, `rt_sigpending`, `rt_sigsuspend`, `rt_sigtimedwait`, `rt_sigreturn`,
    `sigaltstack`, `kill`, `tkill`, `tgkill`, `rt_sigqueueinfo`.
  - Timers: `clock_gettime` (incl. `PROCESS`/`THREAD` CPU time), `clock_getres`, `nanosleep`,
    `clock_nanosleep`, `setitimer`/`getitimer` (`ITIMER_REAL`),
    `timer_create`/`settime`/`gettime`/`getoverrun`/`delete`.
  - Sync & local IPC: `futex` (`WAIT`/`WAKE`/`REQUEUE`/`CMP_REQUEUE`/`WAIT_BITSET`/`WAKE_BITSET`,
    private & shared), `set_robust_list`/`get_robust_list`, `pipe2`, `eventfd2`, and `read`/`write`
    on pipe, eventfd, timerfd and signalfd descriptors (found through vfsd's exported FD table; other FDs answer `-ESTALEFD`).
  - Server control (`FASTIX_BADGE_SERVER`, Rank 20 → Rank 10): `FASTIX_SRV_SET_REALTIME_NS`
    (updates VDSO `realtime_offset_ns` under seqlock), `FASTIX_SRV_REGISTER_DRV` (stores driver
    `service_ep` caps registered by `devd`).
  - From `vfsd` (`FASTIX_SRVID_VFSD`, rank 30 → 10): `FASTIX_SRV_VFS_WORK` (pull the next work
    item: `NEW`, `EXEC`, `EXIT`, `INSTALL`, `EXEC_LOAD`, `MMAP_OPEN`, `MMAP_CLOSE`, `MMAP_FAULT`,
    `MSYNC`), `FASTIX_SRV_OBJ_RELEASE`, `FASTIX_SRV_OBJ_SETFL`, `FASTIX_SRV_INITRAMFS_INFO`,
    `FASTIX_SRV_GET_DRV_EP`, `FASTIX_SRV_PCACHE_{ALLOC,FREE,INVALIDATE,WRPROTECT,DMA_BEGIN,DMA_END}`,
    and `procfs` queries (`FASTIX_SRV_SYS_INFO`, `FASTIX_SRV_PROC_{NEXT,INFO,TEXT,MAP}`).
  - From `ttyd` (`FASTIX_SRVID_TTYD`, rank 40 → 10, `ttylink.c`): `FASTIX_SRV_TTY_*` and
    `FASTIX_SRV_GET_DRV_EP` for the UART, display and keyboard drivers.
  - From `netd` (`FASTIX_SRVID_NETD`, rank 40 → 10, `netlink.c`): `FASTIX_SRV_GET_DRV_EP`
    (`VIRTIO_NET` only), `FASTIX_SRV_NET_{POLL_CANCEL,SET_TIMER,SIGNAL_PID,POLL_PROCD,SIG_PENDING}`; shares
    the 4 KB `tty_ready_frame` (`FASTIX_TTY_READY_VADDR`, RW in `ttyd`, RO in `netd`).
  - With `FASTIX_TEST_HOOKS`: test labels in `fastix/abi.h` (ping, stats, vm stats, last kill, ipc
    count, spawn, get driver endpoint).
- **Faults:** VM faults resolve demand-zero, COW, sole-owner upgrade, and shared pages; unhandled
  faults deliver `SIGSEGV`/`SIGBUS`/`SIGILL` to a user handler if installed, else terminate the process.
- **Modules and data structures:**
  - `cspace.c`, `kobj.c` (on the shared `libs/libos/alloc/kalloc.c`), `heap.c`, `frame.c`: two-level
    procd CSpace (65,536 slots), buddy untyped objects, slab heap, pooled refcounted 4 KB frames.
  - `vmspace.c` (+ `vm_user.c`: checked reads/writes and file-VMA helpers, `vm_advise.c`: `madvise`/
    `mremap`, `fmap.c`: page-cache frame table + `file_map` registry + async file `mmap`/fault/
    `msync`, `vm_internal.h`): refcounted `vmspace` (shared during `vfork`), VMA/page `rtree`s,
    lazy `anon_shm` backing for anonymous `MAP_SHARED`, and unified page-cache sharing for `VMA_FILE`.
  - `sys_misc.c`: `uname`/`sethostname`/`setdomainname`, `getrlimit`/`setrlimit`/`prlimit64`,
    `times`, `getrusage`, `clock_gettime`/`clock_getres`, `sched_getaffinity`/`setaffinity`.
  - `loader.c`, `exec.c`, `images.c`: ELF64 + `#!` loader, System V stack/auxv (`AT_SYSINFO_EHDR`),
    `execve` and `posix_spawn_fast`.
  - `proc.c` (+ `thread.c`: threads; `proc_ids.c`: groups, sessions, credentials; `proc_internal.h`): process table, `struct thread` list, lazy level-2 `THREAD_CNODE`, `fork`/`vfork`,
    `thread_create`/`exit`, `wait4`, pgid/sid, credentials, orphan reparenting.
  - `signal.c` (+ `sig_sys.c`: signal syscalls; `sig_internal.h`), `vdso.c`: 64-signal queues (standard + RT FIFO), user-stack frame delivery through
    VDSO `__fastix_sigenter`/`__fastix_sigreturn` (saving/restoring all GP + 32×128-bit FPU regs),
    `sigaltstack`, `SIGSTOP`/`SIGCONT`, `EINTR` vs `SA_RESTART`.
  - `devboot.c`: parses `SEL4_BOOTINFO_HEADER_FDT` from `seL4_BootInfo`, spawns `devd`, moves
    Device Untypeds + `IRQControl` to `devd`, and handles `FASTIX_BADGE_SERVER` registration/RTC ops.
  - `timer.c` (+ `ticker.c`, kept on `qemu-arm-virt` per `docs/adr/0002-timer.md`): sleeps, `ITIMER_REAL`, POSIX interval timers, driven by a suspended-when-idle 1 ms
    MCS ticker signaling a notification bound to procd's main thread.
  - `futex.c`: 64-bucket private/shared futex hash waitqueues, timeouts, robust list exit walk.
  - `pipe.c`, `fdobj.c`: 64 KB SPSC-ring pipes (up to 128 active, 17 pooled frames each),
    `eventfd2`, `timerfd_*`, and `signalfd4`; one numbered object per OFD, kept alive while a
    thread waits on it, signaling `netd` asynchronously on readiness transitions.
  - `vfslink.c`: the vfsd link (docs/adr/0003): starts vfsd, one client record per process (I/O
    window, procinfo and FD-export page mapped into vfsd), the work queue, and holding a new
    program's first thread until vfsd has set up its FD table.
  - `reply.c`, `server.c` (+ `server_vfs.c`: calls that wait for vfsd; `server_internal.h`): MCS
    Reply pool and non-blocking dispatch loop.
- **Locks / rank:** single-threaded event loop (no locks); IPC rank 10 (AGENTS.md 14.5).
