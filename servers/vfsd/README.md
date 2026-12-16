# vfsd

The VFS server (AGENTS.md 6.3 C, IPC rank 30). It owns every process's FD numbers and open
file descriptions, the mount table, the path walker, the unified page cache (`pcache.c`), the root
`tmpfs` (populated from `initramfs.cpio`), `devfs` (`/dev`), `procfs` (`/proc`), and the `ext2`
disk filesystem. Design decisions: `docs/adr/0003-vfsd-core.md`,
`docs/adr/0004-initramfs-and-exec.md`, `docs/adr/0005-page-cache-and-blk-dma.md`,
`docs/adr/0006-ext2.md`, `docs/adr/0013-ttyd.md`.

- **How it runs:** `procd` starts it as a system process (PID 2) with `initramfs.cpio` mapped
  read-only at `FASTIX_VFSD_INITRAMFS_BASE` and a reserved 128 MB page-cache window at
  `FASTIX_VFSD_PCACHE_BASE`. It unpacks the archive into the root `tmpfs` and separate
  `tmpfs` mounts for `/bin` and `/sbin`. Before serving clients it makes both program mounts
  permanently read-only, even for root. It mounts `devfs` on `/dev`, a writable 16 MB `tmpfs` on
  `/dev/shm`, and `procfs` on `/proc`, then serves client calls and pulls `procd` work items.
- **Client calls** (label = `FASTIX_SYS_*`, Linux argument order, pointers must point into
  the caller's I/O window): `openat`, `close`, `read`, `write`, `pread64`, `pwrite64`, `lseek`,
  `dup`, `dup3`, `fcntl` (`DUPFD`, `GETFD/SETFD`, `GETFL/SETFL`, `F_GETLK/F_SETLK/F_SETLKW`),
  `ioctl` (`FIOCLEX`/`FIONCLEX`/`FIONBIO`/`FIONREAD`; TTY-owned FDs return `-FASTIX_ESTALEFD` with
  `FASTIX_OWNER_TTYD`), `fsync`, `fdatasync`, `sync`,
  `syncfs`, `fstat`, `newfstatat`, `statfs`, `fstatfs`, `getdents64`, `ftruncate`, `truncate`,
  `fchmod`, `fchmodat`, `fchown`, `fchownat`, `utimensat` (incl. `futimens`), `faccessat`,
  `mkdirat`, `mknodat` (`S_IFREG`/`S_IFIFO`/`S_IFCHR`/`S_IFBLK`/`S_IFSOCK` on `tmpfs` and `ext2`),
  `unlinkat`, `symlinkat`, `readlinkat`, `linkat`, `renameat2` (`RENAME_NOREPLACE`),
  `chdir`, `fchdir`, `getcwd`, `mount`/`umount2` (`tmpfs`, `devfs`, `procfs`, `ext2` from a block
  device such as `/dev/vda`; root only), and `getrandom` (ChaCha20 CSPRNG seeded from `virtio_rng`).
  `read`/`write`/`ioctl` routed to another owner (`procd`, `ttyd` or `netd`) return `-FASTIX_ESTALEFD` with `MR1` = owner,
  and the caller retries at that server. Non-root `write`/`pwrite`/`writev`/`truncate`/`ftruncate`/`O_TRUNC`
  clear `S_ISUID`/`S_ISGID`; permission/`chown`/`chmod` checks honor supplementary groups from `procinfo`.
- **From ttyd (Rank 40 → Rank 30):** `FASTIX_VFS_TTYD_INSTALL`, `FASTIX_VFS_TTYD_POLL_REL`, and
  `FASTIX_VFS_TTYD_PTS_MASK` (updates dynamic `/dev/pts/0..31` entries in `devfs`).
- **From netd (Rank 40 → Rank 30):** `FASTIX_VFS_NETD_{INSTALL,POLL_REL,BIND_SOCK,RESOLVE_SOCK,PIN_FD,INSTALL_PINNED,UNPIN,PIN_REFS}`
  for `FASTIX_OWNER_NETD` socket/epoll OFDs, `S_IFSOCK` path bind/resolve, and `SCM_RIGHTS` OFD pinning + cycle GC.
- **From procd:** work items `NEW`, `EXEC`, `EXIT`, `INSTALL`, `EXEC_LOAD`, `MMAP_OPEN`,
  `MMAP_CLOSE`, `MMAP_FAULT`, and `MSYNC`, pulled with `FASTIX_SRV_VFS_WORK` when `procd` signals.
- **Downward calls:** to `procd` (Rank 10) for `FASTIX_SRV_OBJ_RELEASE`, `FASTIX_SRV_OBJ_SETFL`,
  `FASTIX_SRV_INITRAMFS_INFO`, `FASTIX_SRV_GET_DRV_EP`, `FASTIX_SRV_PCACHE_{ALLOC,FREE,INVALIDATE,WRPROTECT,DMA_BEGIN,DMA_END}`,
  and `procfs` queries (`FASTIX_SRV_SYS_INFO`, `FASTIX_SRV_PROC_{NEXT,INFO,TEXT,MAP}`); to isolated
  Rank 20 drivers (`uart_pl011`, `virtio_rng`, `virtio_blk` with direct page-cache DMA) from `devfs`.
- **Files:** `main.c` (loop, boot setup, pcache backend, memory, I/O window checks), `client.c`
  (clients, FD tables with `RLIMIT_NOFILE`, OFDs, exported FD table), `flock.c` (POSIX advisory
  record locks), `pcache.c` (host-testable unified page cache with
  per-vnode radix trees, LRU eviction, and dirty writeback), `fs_path.c` / `fs_file.c` / `fs_attr.c`
  (the calls, `fs_exec_load`, `fsync`/`sync`, `ioctl`/`statfs`/`utimensat`/`fchown`/`getrandom`,
  and `MMAP_*`/`MSYNC` handlers), `namei.c` (path walk), `vnode.c`
  (references, transient vnodes, permissions, mounts), `tmpfs.c` (in-memory filesystem on `pcache`),
  `cpiofs.c` (`newc` CPIO initramfs unpacker), `devfs.c` (`/dev` char/block devices + ChaCha20
  `/dev/urandom` + direct-DMA `/dev/vda`), `procfs.c` (`/proc`), `blkio.h` (sector moves for disk filesystems),
  `ext2.h`/`ext2_fmt.h` + `ext2_super.c` (mount, sync, unmount, metadata blocks), `ext2_alloc.c`
  (bitmaps), `ext2_inode.c` (inodes, block maps, freeing), `ext2_file.c` (file data, symlinks),
  `ext2_dir.c` (directories).
- **Data structures:** client table (one per process slot, 1024 FDs each), slab-allocated OFDs,
  vnodes, and `pc_page`s, per-vnode 16-way radix trees, global LRU + dirty lists, `mmap_tab` hash
  table (`mmap_id -> vnode`), transient dynamic vnodes in `procfs`.
- **Locks / rank:** single-threaded, no locks; IPC rank 30 (calls only Ranks 20 and 10 downward).
- **Tests:** `tests/vm/test_vfs.c`, `tests/vm/test_vfs2.c`, `tests/vm/test_fs4d.c`,
  `tests/vm/test_pcache.c` (QEMU), `tests/host/test_namei.c` (200 seeds vs host FS),
  `tests/host/test_cpio.c` (200-seed fuzz), `tests/host/test_pcache.c` (200-seed model test),
  `tests/host/test_ext2.c` (120-seed model test on RAM disks + 200 damaged images), and
  `tests/vm/test_ext2.c` (two QEMU boots on one ext2 disk, checked on the host).
