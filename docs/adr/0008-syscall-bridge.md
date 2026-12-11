# ADR 0008: musl system calls on Fastix (Phase 5B)

- **Status:** Accepted (2026-12-11, Phase 5B)
- **Context:** Stock musl makes Linux system calls (`svc 0` with the Linux number in `x8`).
  Fastix has its own numbers (`include/fastix/abi.h`) and servers: `procd` reads caller memory
  itself, but `vfsd` only reads and writes the calling thread's 64 KB I/O window. Step 5B must
  make ordinary programs (stdio, files, directories, `malloc`, pipes, clocks) run unchanged.

## Decisions

1. **musl keeps Linux's `SYS_*` numbers.** The only musl files replaced are
   `arch/aarch64/syscall_arch.h` (`__syscallN` call `__fastix_syscall`) and
   `src/thread/aarch64/syscall_cp.s` (same, after the cancel check). `src/fastix/syscall.c`
   maps each Linux number to its Fastix number with one table built from the shared names
   (175 calls), plus `renameat` → `renameat2` (flags 0) and `clone(SIGCHLD, 0)` → `fork`.
   Keeping Linux numbers means no other musl file changes, and `syscall(SYS_x, ...)` in
   programs works. Linux calls with no Fastix twin return `-ENOSYS`; musl already falls back
   for `statx`, `faccessat2`, `fchmodat2` and `membarrier`.

2. **One router in `libfastix_sys`** (`fastix_syscall(nr, a[6])`, `libfastix_sys.a` in the
   sysroot, linked by `fastix-cc`). It knows only Fastix numbers; the Linux table stays in
   the musl port.
   - **No IPC:** `getpid`, `getppid`, `getuid`, `geteuid`, `getgid`, `getegid` from the
     procinfo page (read under its sequence counter); `clock_gettime` for `REALTIME`,
     `MONOTONIC`, `BOOTTIME`, `MONOTONIC_RAW` and the `_COARSE` clocks from the VDSO page.
     musl's own VDSO lookup is turned off (no `VDSO_USEFUL`).
   - **vfsd** (the file system group): a table gives each argument's kind (value, path,
     input buffer, output buffer, `struct stat`). Paths go to four 4 KB window slots, the one
     data buffer to the rest (48 KB); results are copied back. A buffer larger than the window
     gives a short count, as POSIX allows. `read`/`write` use the whole 64 KB window.
     `readv`/`writev`/`preadv`/`pwritev` gather into the window and make one call, so a
     `writev` of up to 64 KB reaches a pipe as one write (atomic up to `PIPE_BUF`); a read
     moves at most one window, a write loops until done or short.
   - An FD that `procd` owns (`-FASTIX_ESTALEFD`, owner `procd`) is retried at `procd` with
     the original arguments; window I/O is retried with the window, which `procd` can read.
   - **Sockets** (`netd`, Phase 7) answer `-ENOSYS`; everything else goes to `procd` as is.

3. **Who opens stdin, stdout and stderr** is the parent's job, as on Unix (later `init`).
   The QEMU test puts a pipe on 1 and 2 before `execve`.

## Consequences

- Tested in QEMU by `tests/vm/test_libc.c`: `libc_hello` (`printf` of a `long double`,
  `strtod`, `malloc`) and `libc_basic` (25 checks: stdio files over several buffers, `fseek`,
  `stat`, `mkdir`, `rename`, `readdir`, `chdir`/`getcwd`, `access`, `unlink`, `rmdir`,
  `ENOENT`, 4 MB and small `malloc`s, `realloc`, `pipe` + `writev`/`readv` + EOF, ids,
  clocks). Each runs twice; the second run must leave no objects in `procd` or `vfsd`.
- Not yet (Known Issues): bad pointers in file calls crash the program (`SIGSEGV`) instead of
  `EFAULT`, because the copy happens in the program; `ioctl` is `-ENOSYS`, so `isatty` is
  false and stdout is fully buffered (5D); threads, `vfork`, `posix_spawn` and returning from
  a signal handler still reach musl's `svc 0` code (5C); a cancel arrives only when a blocking
  call returns (5C); CPU-time clocks (`clock()`) are `-EINVAL`.
