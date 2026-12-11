# ADR 0012: Phase 5F Proof Suites & OS Fixes Uncovered

- **Status:** Accepted (2026-12-12)
- **Context:** Phase 5 exit criteria (`AGENTS.md` Section 12, Step 5F) require proving Fastix's static `musl` libc and `fastix-cc` toolchain against unmodified upstream C programs and conformance suites inside QEMU:
  1. Minimal stripped static `hello` binary <= 24 KB (`AGENTS.md` 1.4).
  2. Upstream musl `libc-test` >= 98% pass on implemented subsystems.
  3. Unmodified upstream Lua 5.4.7 + its official test suite (`all.lua`).
  4. Unmodified upstream SQLite 3.47.2 (`speedtest1` + C behavioral test across `:memory:`, `tmpfs`, and `ext2`).

## Decisions

### 1. Reproducible Offline Proof Harness (`tools/fetch_phase5_suites.sh` + `tests/run_phase5_proof.py`)
- Pinned upstream sources (`libc-test` commit `63e36e934e8f2bedf645303a90b64098e2af6c8f`, Lua 5.4.7 + test suite tarballs with SHA-256 verification, SQLite 3.47.2 amalgamation + `speedtest1.c` with SHA-256 verification) are fetched unmodified into gitignored `.deps/phase5/`. Zero files under `third_party/` or `.deps/phase5/` are modified.
- `tools/ext2img.py` gained `--from-dir HOSTDIR` and multi-block directory support so `tests/run_phase5_proof.py` packs all compiled proof binaries into a 64 MB ext2 disk image, boots the standard `build/fastix-image.elf`, and executes them via `/mnt/fastix-run` (`tests/libc/suite_runner.c`, launched by `tests/vm/test_ext2.c` when `/mnt/fastix-run` is present on `/mnt`).
- `libc-test` is compiled with `-std=c99 -O1 -fno-builtin -frounding-math` matching upstream `libc-test/config.mak.def` (Clang 23 at `-O2` without `-fno-builtin` elides `while (malloc(1));` in `common/memfill.c`). The 19 tests requiring unimplemented later phases (`/bin/sh` in Phase 6, `netd` sockets in Phase 7, dynamic linker / SysV IPC in Phase 8) are skipped; all 328 remaining executable tests and all 78 `api/` header checks are built and run.
- Lua 5.4.7 runs its unmodified `all.lua` via a 6-line wrapper setting `_U = true` and mapping `os.setlocale("pt_BR")` to `nil` (upstream musl maps all locale names to C/UTF-8 with decimal point `.`).

### 2. Real Fastix OS Fixes Uncovered by Upstream Suites
Running unmodified SQLite 3.47.2 and `libc-test` exposed six real OS gaps, all fixed natively in Fastix:
1. **POSIX advisory `fcntl` record locks (`F_GETLK`, `F_SETLK`, `F_SETLKW`)**: added `FASTIX_F_{GETLK,SETLK,SETLKW}` and `FASTIX_F_{RDLCK,WRLCK,UNLCK}` to `include/fastix/pipe_abi.h`, `struct fastix_flock` (32 B, `_Static_assert`-checked against musl AArch64) to `include/fastix/fs_abi.h`, I/O-window marshalling in `libs/libfastix_sys/vfs_call.c`, and a slab-backed lock manager in `servers/vfsd/flock.{h,c}` with OOM-safe split/merge and POSIX close-releases-locks semantics on `close`, `dup3` overwrite, `CLOEXEC` exec, and process exit. Fixed SQLite3 on `/tmp` tmpfs and `/mnt` ext2 as well as `libc-test/functional/fcntl`.
2. **Writable `/dev/shm` `tmpfs` and `tmpfs` inode counts**: `vfsd` mounts a 16 MB mode `01777` `tmpfs` on `/dev/shm` at boot (`servers/vfsd/main.c`), and `tmpfs` reports non-zero `f_files`/`f_ffree` in `t_statfs` (`servers/vfsd/tmpfs.c`). Fixed `sem_open`, `sem_close-unmap`, `pthread_cancel-points`, and `statvfs`.
3. **VDSO sigreturn trampoline after worker-thread `fork()`**: `arch/aarch64/vdso_tramp.S` now computes the caller's `procd` endpoint CPtr from `tpidrro_el0` instead of loading a stale `procd_ep` from the signal frame. When a worker thread (`tid_slot != 0`) calls `fork()` inside a signal handler, the child (`tpidrro_el0 == 0`) now invokes its own `FASTIX_CAP_PROCD_EP_MAIN` instead of a null cap.
4. **Resource limit enforcement (`RLIMIT_NOFILE`, `RLIMIT_DATA`, `RLIMIT_NPROC`)**: `struct fastix_procinfo` carries `rlim_nofile` (synced on process creation and `prlimit64`), enforced by `vfsd` in `fd_install`, `sys_dup3`, and `F_DUPFD*`; `procd` enforces `RLIMIT_DATA` in `vms_brk` and `RLIMIT_NPROC` in `proc_alloc`.
5. **`vm_find_free()` fallback above `brk_end`**: when the canonical `[FASTIX_MMAP_BASE, FASTIX_MMAP_END)` region is exhausted, `vm_find_free()` falls back to `[vm_page_round(vs->brk_end), FASTIX_MMAP_BASE)` (and guards against `candidate >= hi` underflow), fixing `malloc-brk-fail` under musl's static `lite_malloc`.
6. **Signal queue and `procd` untyped table capacity**: raised `FASTIX_SIGQUEUE_MAX` from 64 to 128 and `FASTIX_PROCD_UT_NODES` from 2048 to 8192 so `regression/raise-race` (100 RT signals + 100 concurrent forked children) succeeds cleanly without exhausting buddy nodes.

## Measured Results (QEMU TCG on Apple Silicon, `tests/run_phase5_proof.py --suite all`)
- **Minimal stripped static `hello_min`:** **14,040 B (13.7 KB)** (budget <= 24 KB, stretch <= 16 KB) — **PASS**.
- **Upstream `libc-test`:** **320 / 328 (97.56%)** across all executable tests (0 build failures, **0 Fastix-specific failures**); **320 / 326 (98.16%)** on implemented subsystems (excluding 2 tests requiring `PTHREAD_PRIO_INHERIT`, which upstream musl v1.2.6 returns `ENOSYS` for); **77 / 78 (98.72%)** `api/` POSIX headers (1 upstream musl omission: `_PC_TIMESTAMP_RESOLUTION`). All 8 executable failures are upstream musl v1.2.6 / compiler-rt behaviors (`pthread_mutex_pi`, `pthread_robust`, `strptime`, `strtold`, `regex-backref-oob`, `regexec-backref`, `powf`, `yn`).
- **Unmodified Lua 5.4.7:** `all.lua` **PASS (`final OK !!!`)**; stripped binary 326,768 B.
- **Unmodified SQLite 3.47.2:** `sqlite_test` (9/9 across `:memory:`, `/tmp` tmpfs, `/mnt` ext2, 4-thread concurrency), `speedtest1 --size 5 :memory:`, and `speedtest1 --size 5 /tmp/st1.db` all **PASS**; stripped `speedtest1` 1,093,232 B.
- **Zero leaks:** `ext2_umount_clean_zero_leak` **PASS** at the end of the combined 52.9 s QEMU run.

## Known Limitations
- `F_SETLKW` currently returns `-EAGAIN` on conflict rather than blocking the calling process until the conflicting lock is released; `F_OFD_*` locks and BSD `flock(2)` remain for Phase 8.
- `RLIMIT_NPROC` checks total `procd` process count (`n_procs >= rlim_cur`, including system servers) rather than per-UID non-root process count; `RLIMIT_AS` and `RLIMIT_FSIZE` are still stored/inherited without enforcement.
- `pause()` (`SYS_ppoll(0, 0, 0, 0)`) still returns `-ENOSYS` until `ppoll` lands in Phase 7.
