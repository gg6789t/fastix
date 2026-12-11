# musl_port — Fastix files laid over musl

`libc/build_musl.sh` copies these over the build's copy of `third_party/musl` (same paths).
See `docs/adr/0008-syscall-bridge.md` and `docs/adr/0009-threads-signals-spawn.md`.

- `arch/aarch64/syscall_arch.h`: `__syscallN` call `__fastix_syscall` instead of `svc 0`.
- `src/fastix/syscall.c`: Linux `SYS_*` → Fastix number table, compile-time ABI assertions
  against musl's `siginfo_t`/`ucontext_t`/`CLONE_*`, and helpers for `clone.s` and `syscall_cp.s`.
- `src/thread/aarch64/syscall_cp.s`: cancellation-point calls; blocking `procd` calls (and
  `procd`-owned pipe/eventfd `read`/`write`) issue seL4 `svc #0` inside `[__cp_begin, __cp_end)`.
- `src/thread/aarch64/clone.s`: `CLONE_THREAD` → `FASTIX_SYS_thread_create`, `CLONE_VFORK` →
  stackless `fastix_vfork_raw`, non-`CLONE_VM` → `fork` on the supplied stack.
- `src/thread/aarch64/__unmapself.s`: detached thread stack teardown via `fastix_unmapself_raw`.
- `src/process/aarch64/vfork.s`: stackless `vfork` via `fastix_vfork_raw`.
- `src/signal/aarch64/restore.s`: fallback `__restore`/`__restore_rt` → `fastix_sigreturn_raw`
  (removes the last stray Linux `svc 0` from `libc.a`).
