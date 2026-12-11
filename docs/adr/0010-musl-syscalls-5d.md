# ADR 0010: Missing POSIX/musl system calls (Phase 5D)

- **Status:** Accepted (2026-12-11, Phase 5D)
- **Context:** After Steps 5A–5C, musl ran threads, signals, and files, but several system calls
  used by musl internals (`isatty`, `clock`, `mallocng`'s `realloc`/`madvise`/`mremap`, `statvfs`,
  `futimens`, `getrandom`, `sched_get_priority_*`) and standard C programs (`uname`, `getrlimit`/
  `setrlimit`/`prlimit64`, `times`, `getrusage`, `statfs`/`fstatfs`, `utimensat`, `fchown`/
  `fchownat`, `sched_getaffinity`/`setaffinity`, `clock_getres`) still returned `-ENOSYS` or
  `-EINVAL`.

## Decisions

1. **Single-source ABI headers (`include/fastix/`), compile-time asserted against musl.**
   - Added `include/fastix/sys_abi.h` (`struct fastix_utsname`, `struct fastix_rlimit`,
     `struct fastix_tms`, `struct fastix_rusage`, `FASTIX_GRND_*`, `FASTIX_SCHED_*`) and extended
     `mman.h` (`FASTIX_MADV_*`, `FASTIX_MREMAP_*`), `time_abi.h` (`FASTIX_CLOCK_*`), and `fs_abi.h`
     (`FASTIX_UTIME_*`, `FASTIX_{TCGETS,TIOCGWINSZ,FIONREAD,FIONBIO,FIONCLEX,FIOCLEX}`,
     `FASTIX_*_MAGIC`, `struct fastix_statfs`).
   - `libc/musl_port/src/fastix/syscall.c` verifies every struct size, field offset, and constant
     against musl's AArch64 headers with `_Static_assert`.

2. **Route `getrandom` to `vfsd` (Rank 30) to preserve the IPC rank hierarchy.**
   - `procd` (Rank 10) must never make a synchronous call to `devd` (Rank 20) or `virtio_rng`.
   - `vfsd` (Rank 30) already runs a ChaCha20 CSPRNG seeded from `virtio_rng` (`devfs.c`).
     Exposing `devfs_getrandom()` behind `FASTIX_SYS_getrandom` in `vfsd` gives real hardware
     entropy without opening an FD and without any upward IPC.
   - `libfastix_sys/vfs_call.c` chunks requests larger than `FASTIX_IOWIN_STRIDE` (64 KB) across
     the calling thread's I/O window (`fastix_win_enter/leave`), and `syscall.c` routes
     `FASTIX_SYS_getrandom` to `sys_vfs_call` in both `fastix_syscall` and `fastix_syscall_cp_prep`.

3. **Split `procd` 5D handlers into `vm_advise.c` and `sys_misc.c`.**
   - `vm_advise.c`: `vms_madvise` releases resident pages for anonymous private VMAs on
     `MADV_DONTNEED`/`MADV_FREE`, rejects `MADV_FREE` on shared/file VMAs (`-EINVAL`), and
     preserves data on `MAP_SHARED`/file VMAs. `vms_mremap` handles shrink, in-place grow,
     zero-copy move (`MREMAP_MAYMOVE`, `MREMAP_FIXED`, `MREMAP_DONTUNMAP`) across anonymous,
     COW-shared, and file-backed `MAP_SHARED` VMAs, rolling back cleanly if moving or splitting
     fails.
   - `sys_misc.c`: handles `uname`/`sethostname`/`setdomainname`, `getrlimit`/`setrlimit`/
     `prlimit64`, `times`/`getrusage`, `clock_gettime` (including `CLOCK_PROCESS_CPUTIME_ID`/
     `CLOCK_THREAD_CPUTIME_ID`), `clock_getres`, and `sched_getaffinity`/`setaffinity`.
   - `libc/musl_port/src/fastix/syscall.c` answers `SYS_sched_get_priority_{max,min}` locally
     (`SCHED_OTHER`: `0..0`; `SCHED_FIFO`/`SCHED_RR`: `1..99`; else `-EINVAL`).

4. **Split `vfsd` 5D handlers into `fs_attr.c` + optional `vnode_ops.{setattr,statfs}`.**
   - `fs_attr.c` implements `ioctl` (`FIOCLEX`/`FIONCLEX`/`FIONBIO` delegated to `sys_fcntl` so
     `procd`-owned pipe/eventfd `O_NONBLOCK` stays synchronized; `FIONREAD` on regular files;
     `-ENOTTY` for `TCGETS`/`TIOCGWINSZ`/unknown requests on valid FDs, making `isatty()` work),
     `statfs`/`fstatfs`, `utimensat` (including `futimens` via `path == NULL`), `fchown`/
     `fchownat` (clearing `S_ISUID` and executable `S_ISGID` on regular files), and `getrandom`.
   - `vnode_ops.setattr` (`ext2_iwrite` on `ext2`) is called from `fs_chmod_vnode`, `apply_utimes`,
     and `chown_vnode` so attribute changes persist immediately into `ext2`'s metadata cache.
   - `vnode_ops.statfs` is implemented on `tmpfs`, `ext2`, and `devfs` (with `procfs` and
     `pipefs` defaults in `fs_attr.c`).

## Known Limitations
- Resource limits (`getrlimit`/`setrlimit`/`prlimit64`) are stored, validated, and inherited
  across `fork`, and `RLIMIT_NOFILE` is capped at `FASTIX_DEFAULT_NOFILE` (1024), but soft limits
  are not yet enforced during `openat`/`mmap`/`write`.
- `times()`, `getrusage()`, `clock()`, and `CLOCK_{PROCESS,THREAD}_CPUTIME_ID` approximate user
  CPU time from monotonic elapsed time since process start (real per-TCB MCS accounting comes
  later); `ru_maxrss` reports current resident pages at query/exit time rather than peak RSS.
- `ioctl()` returns `-ENOTTY` for terminal requests (`TCGETS`, `TIOCGWINSZ`) until `ttyd` lands
  in Phase 6, and for `FIONREAD` on non-regular FDs (pipes/eventfds).
- `ext2` on-disk timestamps have 1-second resolution (classic 128-byte ext2 inode fields).
- `sched_getaffinity`/`sched_setaffinity` models single-CPU (CPU 0 online; SMP comes later).
- `mremap(MREMAP_FIXED)` unmaps any existing destination mapping before moving (matching Linux: if
  a subsequent allocation fails with `-ENOMEM`, the source stays intact while the old destination
  is already unmapped).
