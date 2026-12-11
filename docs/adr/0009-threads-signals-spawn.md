# ADR 0009: musl threads, `vfork`/`posix_spawn`, and signals (Phase 5C)

- **Status:** Accepted (2026-12-11, Phase 5C)
- **Context:** After Step 5B (`docs/adr/0008-syscall-bridge.md`), single-threaded musl calls ran
  on Fastix, but five AArch64 assembly files in musl still executed Linux `svc 0` (`clone.s`,
  `__unmapself.s`, `vfork.s`, `restore.s`, and cancellation inside `syscall_cp.s`), and Fastix's
  `fastix_siginfo` / `fastix_ucontext` layouts did not match musl's AArch64 `siginfo_t` /
  `ucontext_t` (which `SA_SIGINFO` handlers, `waitid`, `sigqueue`, and musl's `SIGCANCEL`
  handler read and modify directly).

## Decisions

1. **Stackless leaf helpers in `arch/aarch64/fastix_sys_leaf.S` (linked in `libfastix_sys.a`).**
   - `fastix_vfork_raw()`: issues `seL4_Call` for `FASTIX_SYS_vfork` touching only `x0..x7` and
     zero stack bytes (`x8..x30` and `sp` preserved), so a `vfork()` child can safely call
     functions and `_exit`/`execve` without smashing a saved parent frame.
   - `fastix_unmapself_raw(base, size)`: issues `FASTIX_SYS_munmap` and immediately
     `FASTIX_SYS_exit(0)` without touching memory in between, so detached threads cleanly unmap
     their own stacks.
   - `fastix_sigreturn_raw()`: branches to `FASTIX_VDSO_CODE_ADDR + FASTIX_VDSO_SIGRETURN_OFF`
     as the fallback target for musl's `__restore` / `__restore_rt`.
   - With these in place, `libc.a` contains zero Linux `svc` instructions (only the single seL4
     `svc #0` inside `syscall_cp.s`).

2. **All three `__clone` modes in `libc/musl_port/src/thread/aarch64/clone.s`.**
   - `CLONE_THREAD` (`pthread_create`): calls 7-argument `FASTIX_SYS_thread_create` (adding
     `FASTIX_CLONE_PARENT_SETTID` and `ptid_ptr` in `procd`, `CALL_MAX_ARGS = 7`), so `procd`
     writes `*ptid = new_tid` before starting the new thread with zero parent/child race.
   - `CLONE_VFORK` (`posix_spawn`, `system`, `popen`): switches the child to the caller-supplied
     stack via stackless `fastix_vfork_raw` (no parent-stack corruption; `procd` automatically
     falls back to COW `fork` if the caller is multithreaded). `proc_vfork_wake_parent()` clears
     the parent's `FASTIX_TFLAGS_OFF` flags in case a `vfork` child died inside an I/O window.
   - Non-`CLONE_VM`: forks on the supplied child stack (`clone(2)`, `faccessat`).

3. **Exact musl AArch64 `siginfo_t` and `ucontext_t` ABI (`include/fastix/signal_abi.h`).**
   - `struct fastix_siginfo` (128 bytes) and `struct fastix_ucontext` (4,560 bytes, with
     `fpsimd_context` inside `reserved[4096]`) match musl's AArch64 layouts, proven by
     `_Static_assert`s against `<signal.h>` and `<ucontext.h>` in `src/fastix/syscall.c`.
   - `FASTIX_MINSIGSTKSZ` increases from `2048` to `6144` bytes to match musl AArch64
     `MINSIGSTKSZ` and fit the 4,736-byte `struct fastix_sigframe` (held in static scratch
     buffers in single-threaded `procd`, not on `procd`'s stack). Saved user TLS (`tpidr_el0`)
     moves to the frame header behind `arch_regs_{get,set}_tls()`.
   - `PARK_WAITID` joins `park_is_restartable()` in `servers/procd/signal.c`.

4. **Real blocking cancellation in `libc/musl_port/src/thread/aarch64/syscall_cp.s`.**
   - `__fastix_cp_prep` / `fastix_syscall_cp_prep` prepares blocking `procd` calls (and probes
     `vfsd` first for `read`/`write`, returning a `procd` plan when `procd` owns the FD).
   - `syscall_cp.s` then pops its own stack frame so `sp`/`x30` match entry, checks
     `self->cancel`, and runs `svc #0` directly inside `[__cp_begin, __cp_end)` (retrying on
     `-FASTIX_EPAGEIN`). When `SIGCANCEL` interrupts a blocked `SA_RESTART` call such as pipe
     `read` or `waitpid`, musl's unmodified `cancel_handler` sees `pc` in
     `[__cp_begin, __cp_end)` and redirects `uc->uc_mcontext.pc` to `__cp_cancel`.

## Review fixes (2026-12-11)

- Call arguments 5+ and reply words 5+ live in the IPC buffer, not in registers. `procd` now
  saves IPC buffer `msg[4..7]` in each signal frame (`saved_mr`, appended so no offset moves)
  and restores it on sigreturn, so a handler's own calls cannot change them for the call it
  interrupted: one about to start (including `__fastix_cp_prep`'s `msg[4]`/`msg[5]`), one being
  restarted, or one just answered.
- `fastix_fd_try_rw` (`fastix_sys/sys.h`) is the one vfsd read/write path; `fastix_fd_rw` and
  the cancellation-point `read`/`write` both use it.

## Known Issues

- `readv`/`writev` on a blocking pipe/eventfd runs through `vfs_call.c` rather than
  `[__cp_begin, __cp_end)`, so `pthread_cancel` waits until that call returns.
- `faccessat(..., AT_EACCESS)` in a setuid process (`uid != euid`) passes Linux `__WCLONE` to
  `wait4`, which `procd` rejects with `-EINVAL`.
- `timer_create(..., SIGEV_THREAD)` uses `SIGEV_THREAD_ID`, not yet implemented in `procd`.
- Inside a `vfork()` child before `execve`, `getpid()` reads the shared parent `procinfo` page
  and returns the parent's PID (POSIX leaves calling `getpid()` after `vfork()` undefined).
