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

3. **No signal handler runs while the I/O window is in use** (added 2026-12-11). A handler may
   call `write()` (POSIX allows it), which would overwrite the window under the call it
   interrupted. Each use of the window is a section: `fastix_win_enter()` sets `win_busy` in a
   small per-thread block at `FASTIX_TFLAGS_OFF` of the thread's IPC buffer page (unused by
   seL4); `fastix_win_leave()` clears it. When `procd` would start a handler on a running
   thread (`kick_thread`) and finds `win_busy`, it leaves the thread alone and sets
   `sig_deferred`; `fastix_win_leave()` then makes a no-op `procd` call
   (`rt_sigprocmask(SIG_BLOCK, NULL)`), and `procd` runs the handler before replying. A
   section never calls `procd`, so a thread parked in `procd` is never inside one; calls on
   `procd`-owned FDs leave the section first and pass the caller's own buffers (`readv`/
   `writev` up to `PIPE_BUF` through a stack buffer, so they stay atomic). Default actions
   (kill, stop) are not held back. This also stops a signal from cutting into a thread that
   waits for `vfsd`: before, delivery rewrote its registers and lost the call's result.
   Found with this: `procd` gave out page-cache ids in rotation, so `vfsd`'s page tables
   grew run after run (bounded, about 65); it now gives the lowest free id.

4. **Who opens stdin, stdout and stderr** is the parent's job, as on Unix (later `init`).
   The QEMU test puts a pipe on 1 and 2 before `execve`.

## Consequences

- Tested in QEMU by `tests/vm/test_libc.c`: `libc_hello` (`printf` of a `long double`,
  `strtod`, `malloc`), `libc_sigwin` (a 1 ms timer handler writes 20 KB and calls `stat()`
  while the main code moves 40 KB blocks, every byte checked; then 30 one-shot signals must
  run as soon as the file call they arrived in ends) and `libc_basic` (26 checks: stdio files over several buffers, `fseek`,
  `stat`, `mkdir`, `rename`, `readdir`, `chdir`/`getcwd`, `access`, `unlink`, `rmdir`,
  `ENOENT`, 4 MB and small `malloc`s, `realloc`, `pipe` + `writev`/`readv` (small and over `PIPE_BUF`) + EOF, ids,
  clocks). Each runs twice; the second run must leave no objects in `procd` or `vfsd`.
- Not yet (Known Issues): bad pointers in file calls crash the program (`SIGSEGV`) instead of
  `EFAULT`, because the copy happens in the program; a `SIGSEGV`/`SIGBUS` handler for such a
  fault runs inside the window section, so its own file calls spoil that one call, and if it
  `longjmp`s out, handlers stay held until the thread's next file call; a signal for a thread
  waiting in `vfsd` waits for `vfsd`'s answer (no `vfsd` call waits long today; Phase 6
  terminal reads must be interruptible); `ioctl` is `-ENOSYS`, so `isatty` is false and stdout
  is fully buffered (5D); threads, `vfork` and `posix_spawn` still reach musl's `svc 0` code
  (5C); a cancel arrives only when a blocking call returns (5C); CPU-time clocks (`clock()`)
  are `-EINVAL`. Returning from a handler works: `procd` ignores musl's `sa_restorer` and uses
  its own VDSO trampoline.
