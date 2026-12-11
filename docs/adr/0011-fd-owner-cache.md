# ADR 0011: FD-owner hint cache in `libfastix_sys` (Phase 5E)

- **Status:** Accepted (2026-12-11, Phase 5E)
- **Context:** Before Step 5E, every `read`/`write`/`readv`/`writev` on a `procd`-owned FD (pipes
  and eventfds) first entered the thread's I/O window, copied write data into it, called `vfsd`,
  received `-FASTIX_ESTALEFD` (`MR1 = FASTIX_OWNER_PROCD`), left the window, and only then called
  `procd` — two IPCs and an extra buffer copy on every pipe operation.

## Decisions

1. **Lock-free, non-authoritative 1 KB hint table (`libs/libfastix_sys/fdcache.c`).**
   - `static _Atomic uint8_t fd_owners[FASTIX_DEFAULT_NOFILE]` (1,024 bytes in `.bss`, 0 bytes in
     the ELF binary) stores `FASTIX_OWNER_NONE` (0), `FASTIX_OWNER_VFSD` (1), or
     `FASTIX_OWNER_PROCD` (2) per FD using `memory_order_relaxed` atomic loads/stores.
   - Safe across threads and async signal handlers with zero locks.
   - Eagerly updated on `pipe2`, `eventfd2` (`PROCD`), `openat` (`VFSD`), `dup`/`dup3`/
     `fcntl(F_DUPFD*)` (copy source owner), and cleared before `close` (`NONE`).
   - Inherited warm across `fork` (COW copy of `.bss`) and warmed on first use after `execve`.

2. **Direct routing + self-healing on `-FASTIX_ESTALEFD` in every I/O path.**
   - **`read`/`write` via `syscall_cp` (`fastix_syscall_cp_prep` + `syscall_cp.s`):** when
     `fdcache_get(fd) == FASTIX_OWNER_PROCD`, `fastix_syscall_cp_prep` skips `vfsd` and the I/O
     window completely and returns a direct `procd` plan (`plan->mr[3] = nr`, ignored by `procd`
     because `nargs == 3`). If the hint was stale (e.g., another thread or a `vfork` child reused
     the FD for a regular file), `procd` checks `vfsd`'s exported FD table and replies
     `-FASTIX_ESTALEFD` (`-4095`) with `MR1 = real_owner`; `syscall_cp.s` branches to `.Lstale_fd`
     and tail-calls `__fastix_cp_stale_fd` → `fastix_cp_stale_fd`, which updates the cache and
     re-runs via `sys_fd_rw`.
   - **`read`/`write` via `fastix_syscall` (`sys_fd_rw` in `vfs_call.c`):** routes directly to
     `procd` or `vfsd` based on the hint and retries up to 8 times on `-FASTIX_ESTALEFD`, never
     exposing `-4095` to user code.
   - **`readv`/`writev` (`vec_rw` / `procd_vec_rw` in `vfs_call.c`):** skips `vfsd` and the I/O
     window when cached as `PROCD`, and retries through `vfsd` if the first `procd` call returns
     `-FASTIX_ESTALEFD`.

3. **Test observability (`vfs_stale_replies` in `servers/vfsd/main.c` under `FASTIX_TEST_HOOKS`).**
   - `FASTIX_VFS_TEST_STATS` returns the cumulative count of `-FASTIX_ESTALEFD` replies in `MR6`
     (`v_stale_count()` in `tests/vm/vfsutil.c`). `libc_fdcache` runs >3,300 pipe/eventfd I/O
     calls and `test_libc.c` verifies `vfsd` saw <= 64 stale detours (observed: 4 vs 3,308 with
     the cache disabled).

## Known Limitations
- Standalone binaries that include `fastix_sys/sys.h` without linking `libfastix_sys.a` (`vmtest`)
  still use the uncached inline `fastix_fd_rw()` helper.
- Under extreme concurrent `dup2` thrashing where a single `read`/`write` hits more than 8
  consecutive `-FASTIX_ESTALEFD` replies in a row, `sys_fd_rw`/`vec_rw` stops retrying and returns
  `-EBADF` (never `-FASTIX_ESTALEFD` and never an infinite loop).
- `fdcache` currently covers FDs `0..FASTIX_DEFAULT_NOFILE - 1` (1024); FDs outside that range
  fall back to `vfsd`. (Future `ttyd`/`netd` owners in Phases 6–7 will plug directly into the
  same `FASTIX_OWNER_*` table.)
