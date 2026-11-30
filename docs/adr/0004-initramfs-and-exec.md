# ADR 0004: Boot `initramfs.cpio`, Driver Loading, and File-Backed `execve`

- **Status:** Accepted (2026-11-30, Phase 4D)
- **Context:** Before Step 4D, userland binaries and fake test scripts were embedded directly inside `procd`, driver ELFs were embedded inside `devd` (`.fastix_drivers`), and `execve`/`posix_spawn_fast` looked up binaries in `procd`'s static table instead of `vfsd`.

## Decisions

1. **One deterministic `initramfs.cpio` (SVR4 `newc` format) built by `tools/mkinitramfs.py`.**
   - Holds user programs (`/bin/*`), `#!` scripts, config files (`/etc/hostname`), symlinks, and isolated driver ELFs (`/lib/drivers/*`).
   - `procd` embeds only `devd`, `vfsd`, and `initramfs.cpio` (no duplicate binaries).

2. **`procd` copies `initramfs.cpio` once into shared read-only frames mapped into both `devd` and `vfsd`.**
   - `devd` (Rank 20) reads `/lib/drivers/<name>` directly from its read-only initramfs mapping using the shared `libos/cpio` parser, so `devd` never calls upward to `vfsd` (Rank 30), preserving the acyclic IPC hierarchy (`AGENTS.md` 14.5) and allowing driver restarts even if `vfsd` has not started yet.
   - `vfsd` (Rank 30) queries `FASTIX_SRV_INITRAMFS_INFO` at startup and unpacks `initramfs.cpio` into the root `tmpfs` (`cpiofs.c`), then mounts `devfs` on `/dev` and `procfs` on `/proc`.

3. **File-backed `execve` and `posix_spawn_fast` via asynchronous `FASTIX_VFSW_EXEC_LOAD`.**
   - `procd` (Rank 10) never makes a blocking call to `vfsd`. It parks the caller, enqueues `FASTIX_VFSW_EXEC_LOAD` with a temporary `anon_shm` mapped into `vfsd` at `FASTIX_VFSD_EXEC_BASE` (up to 4 MB), and queues concurrent callers on `exec_waitq`.
   - `vfsd` resolves the path relative to the caller's `cwd` with the caller's credentials, enforces regular file + `X_OK`, copies the file into `FASTIX_VFSD_EXEC_BASE`, and replies with size, mode, uid, and gid.
   - `procd` parses `#!` shebang hops (up to depth 4) via repeated `EXEC_LOAD` items, loads the final ELF directly from `vfsd->vs` via `elf_open_reader()`, applies `S_ISUID`/`S_ISGID` + `AT_SECURE`, and immediately unmaps and frees the temporary `anon_shm` (zero retained pages).

4. **`devfs` driver capabilities and transient `procfs` vnodes.**
   - `vfsd` lazily acquires Rank 20 driver endpoint capabilities via downward `FASTIX_SRV_GET_DRV_EP` calls to `procd` (no boot-order race with `devd`).
   - Dynamic `procfs` vnodes set `vnode.transient = true` so `vnode_put()` frees them as soon as `refs == 0` while still reporting POSIX `st_nlink >= 1` to `stat()`.

## Consequences

- `devd`'s binary drops back to pure code (~18 KB) with no embedded drivers.
- Programs and `#!` scripts created at runtime in `tmpfs` (and later `ext2`) can be executed directly with real VFS permission, symlink, relative-path, and `setuid` semantics.
- In Step 4E (unified page cache), `FASTIX_VFSW_EXEC_LOAD` can hand page-cache frames directly instead of copying file bytes into `exec_shm`.
