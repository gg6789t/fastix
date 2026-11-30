# vfsd

The VFS server (AGENTS.md 6.3 C, IPC rank 30). It owns every process's FD numbers and open
file descriptions, the mount table, the path walker, the root `tmpfs` (populated from
`initramfs.cpio`), `devfs` (`/dev`), and `procfs` (`/proc`). Design decisions:
`docs/adr/0003-vfsd-core.md`, `docs/adr/0004-initramfs-and-exec.md`.

- **How it runs:** `procd` starts it as a system process (PID 2) with `initramfs.cpio` mapped
  read-only at `FASTIX_VFSD_INITRAMFS_BASE`. At startup `vfsd` unpacks `initramfs.cpio` into the
  root `tmpfs`, mounts `devfs` on `/dev` and `procfs` on `/proc`, then serves client calls and
  pulls `procd` work items.
- **Client calls** (label = `FASTIX_SYS_*`, Linux argument order, pointers must point into
  the caller's I/O window): `openat`, `close`, `read`, `write`, `pread64`, `pwrite64`, `lseek`,
  `dup`, `dup3`, `fcntl` (`DUPFD`, `GETFD/SETFD`, `GETFL/SETFL`), `fstat`, `newfstatat`,
  `getdents64`, `ftruncate`, `truncate`, `fchmod`, `fchmodat`, `faccessat`, `mkdirat`,
  `unlinkat`, `symlinkat`, `readlinkat`, `linkat`, `renameat2` (`RENAME_NOREPLACE`), `chdir`,
  `fchdir`, `getcwd`, `mount`/`umount2` (`tmpfs`, `devfs`, `procfs`; root only). `read`/`write`
  on a pipe or eventfd answer `-FASTIX_ESTALEFD` with `MR1` = owner, and the caller retries at
  `procd`.
- **From procd:** work items `NEW`, `EXEC`, `EXIT`, `INSTALL`, `EXEC_LOAD` (resolves and loads
  executables into `FASTIX_VFSD_EXEC_BASE` for `execve`/`posix_spawn_fast`), pulled with
  `FASTIX_SRV_VFS_WORK` when `procd` signals.
- **Downward calls:** to `procd` (Rank 10) for `FASTIX_SRV_OBJ_RELEASE`, `FASTIX_SRV_OBJ_SETFL`,
  `FASTIX_SRV_INITRAMFS_INFO`, `FASTIX_SRV_GET_DRV_EP`, and `procfs` queries
  (`FASTIX_SRV_SYS_INFO`, `FASTIX_SRV_PROC_{NEXT,INFO,TEXT,MAP}`); to isolated Rank 20 drivers
  (`uart_pl011`, `virtio_rng`, `virtio_blk`) from `devfs`.
- **Files:** `main.c` (loop, boot setup, memory, I/O window checks), `client.c` (clients, FD
  tables, OFDs, exported FD table), `fs_path.c` / `fs_file.c` (the calls + `fs_exec_load`),
  `namei.c` (path walk), `vnode.c` (references, transient vnodes, permissions, mounts),
  `tmpfs.c` (in-memory filesystem), `cpiofs.c` (`newc` CPIO initramfs unpacker),
  `devfs.c` (`/dev` char/block devices + ChaCha20 `/dev/urandom`), `procfs.c` (`/proc`).
- **Data structures:** client table (one per process slot, 1024 FDs each), slab-allocated OFDs
  and vnodes, tmpfs directories as lists of entries, file data in radix trees of 4 KB pages,
  transient dynamic vnodes in `procfs`.
- **Locks / rank:** single-threaded, no locks; IPC rank 30 (calls only Ranks 20 and 10 downward).
- **Tests:** `tests/vm/test_vfs.c`, `tests/vm/test_vfs2.c`, `tests/vm/test_fs4d.c` (QEMU),
  `tests/host/test_namei.c` (200 seeds vs host FS), and `tests/host/test_cpio.c` (200-seed fuzz
  + unpack leak check).
