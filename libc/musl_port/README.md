# musl_port — Fastix files laid over musl

`libc/build_musl.sh` copies these over the build's copy of `third_party/musl` (same paths).
See `docs/adr/0008-syscall-bridge.md`.

- `arch/aarch64/syscall_arch.h`: `__syscallN` call `__fastix_syscall` instead of `svc 0`.
- `src/fastix/syscall.c`: Linux `SYS_*` → Fastix number table, then `fastix_syscall()` in
  `libfastix_sys`.
- `src/thread/aarch64/syscall_cp.s`: cancellation-point calls, same change.

Still using `svc 0` until Phase 5C: `clone.s`, `__unmapself.s`, `vfork.s` (threads, `vfork`).
`restore.s` is never run: `procd` returns from handlers through its own VDSO trampoline.
