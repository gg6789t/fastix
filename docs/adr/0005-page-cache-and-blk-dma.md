# ADR 0005: Unified Page Cache, File-Backed `mmap`, and `virtio_blk` Direct DMA

- **Status:** Accepted (2026-12-10, Phase 4E)
- **Context:** Before Step 4E, `tmpfs` stored file data in private `vfsd` slab pages invisible to `procd`, file-backed `mmap` was unimplemented (`-EBADF`), `fsync`/`fdatasync`/`sync`/`msync` were absent, and `virtio_blk` moved one 512-byte sector per IPC call through 64 message registers (`BLK_OP_READ`/`BLK_OP_WRITE`). `PROGRESS.md` also asks us to evaluate reusing the seL4 Device Driver Framework (sDDF) VirtIO block driver and its shared-memory queue design before upgrading `virtio_blk`.

## Evaluation of sDDF VirtIO Block Driver

We evaluated reusing upstream sDDF (`github.com/seL4/sddf`) for `virtio_blk` in Phase 4E:

1. **Runtime mismatch (Microkit vs dynamic `devd`/`procd`):** sDDF drivers target seL4 Microkit (`microkit_notify`, `microkit_irq_ack`, static `.system` XML layouts with pre-mapped fixed DMA regions). Fastix spawns drivers dynamically from `initramfs.cpio` via `devd`, allocates page-cache frames dynamically from `procd`, and does not yet have a Microkit compatibility shim (planned for Phase 12).
2. **Submodule discipline:** `third_party/sddf/` is not pinned yet (`third_party/` currently holds only `seL4`, `seL4_tools`, and `util_libs`). Adding a new submodule and Microkit shim would widen Phase 4E well beyond storage bring-up.
3. **Existing native driver:** `drivers/virtio_blk/main.c` is 3.4 KB, already runs isolated under `devd` with full crash-restart supervision, and shares `libs/libdriver/virtio.c` with `virtio_rng`.

**Decision on sDDF:** Keep our isolated native `virtio_blk` driver for Phase 4 (deferring sDDF driver reuse to Phase 12's Microkit-compat host), and adopt sDDF's core zero-copy principle now: DMA directly into page-cache physical frames without bounce copies or IPC payload marshalling.

## Decisions

1. **Unified page cache owned by `vfsd`, backed by `procd` physical frames.**
   - `procd` reserves one special VMA in `vfsd->vs` at `FASTIX_VFSD_PCACHE_BASE` (up to `FASTIX_PCACHE_MAX_FRAMES` pages, allocated strictly on demand; see the update below).
   - `vfsd` requests and releases frame slots (`pc_id` in `1..FASTIX_PCACHE_MAX_FRAMES`) via downward calls `FASTIX_SRV_PCACHE_ALLOC` and `FASTIX_SRV_PCACHE_FREE`.
   - `vfsd` indexes cached pages per vnode in a 16-way `radix_tree`, tracks evictable disk-backed pages on a global LRU list, and tracks dirty pages on a global dirty list.
   - `tmpfs` (pinned, RAM-only), `/dev/vda` (evictable, DMA-backed), and future `ext2` (Step 4F) all share this one cache.

2. **File-backed `mmap` and `msync` via acyclic `procd` <-> `vfsd` coordination.**
   - `procd` tracks each mapped file in a refcounted `struct file_map` keyed by `vnode_id`, holding a list of all VMAs mapping that file.
   - On `mmap` (non-anonymous), `procd` parks the caller in `PARK_VFS` and enqueues `FASTIX_VFSW_MMAP_OPEN`. `vfsd` validates the FD and permissions, calls `vnode_get()`, increments `v->mmap_refs`, and replies with `vnode_id` and `may_write`.
   - On the last VMA unmap/exit, `procd` enqueues a pre-reserved `FASTIX_VFSW_MMAP_CLOSE(vnode_id, open_count)` so teardown never fails or races with concurrent `MMAP_OPEN`.
   - On a file-backed page fault, `procd` parks the faulting thread in `PARK_VFS_FAULT` and enqueues `FASTIX_VFSW_MMAP_FAULT`. `vfsd` checks EOF (returning `-ERANGE` -> `SIGBUS`), loads/allocates the page-cache frame, marks it dirty on `MAP_SHARED` write, and replies with `pc_id`. `procd` maps the exact same `struct frame *` into the faulting process (`MAP_SHARED` maps directly; `MAP_PRIVATE` uses `procd`'s existing `frame->refs` COW path).
   - Clean `MAP_SHARED` file pages stay hardware read-only until the first write fault, so `vfsd` always knows which pages are dirty. After writeback (`fsync`/`fdatasync`/`sync`/`msync`), `vfsd` calls `FASTIX_SRV_PCACHE_WRPROTECT` to write-protect clean pages again. On `ftruncate` shrink or cache eviction, `vfsd` calls `FASTIX_SRV_PCACHE_INVALIDATE` / `FASTIX_SRV_PCACHE_FREE(unmap_users=1)` so `procd` unmaps affected user PTEs immediately.

3. **Least-privilege direct page-cache DMA in `virtio_blk`.**
   - `devd` grants `virtio_blk` a cap to its own CNode (`DRV_CAP_SELF_CNODE`) so it can receive one frame capability per request in `DRV_CAP_XFER_FRAME` and delete it immediately after DMA.
   - For each block page I/O (`BLK_OP_DMA_READ`, `BLK_OP_DMA_WRITE`, 1..8 sectors), `vfsd` calls `FASTIX_SRV_PCACHE_DMA_BEGIN` (where `procd` runs AArch64 data-cache maintenance on its mapped `vfsd` cap and copies the unmapped frame cap into `vfsd`'s `FASTIX_CAP_PCACHE_XFER` slot), calls `virtio_blk` with `extraCaps = 1`, and always calls `FASTIX_SRV_PCACHE_DMA_END` (where `procd` deletes the transfer cap and invalidates cache after a read).
   - `procd` mints `virtio_blk`'s endpoint cap with `seL4_CanGrant` and unforgeable badge `BLK_BADGE_DMA` exclusively for trusted system servers (`vfsd`); non-server callers receive `CLIENT_EP_RIGHTS` without `CanGrant` and badge `0`, and `virtio_blk` rejects `BLK_OP_DMA_*` without `BLK_BADGE_DMA` (`-EPERM`), preventing capability-confusion attacks where an untrusted caller substitutes an endpoint cap for a frame cap.
   - `virtio_blk` queries the unforgeable physical address via `arch_page_get_paddr(DRV_CAP_XFER_FRAME)` and submits one 3-segment VirtIO descriptor chain straight to/from that physical frame. Existing single-sector `BLK_OP_READ`/`BLK_OP_WRITE` remain for low-level tests.

## Consequences

- `read`/`write` and `mmap(MAP_SHARED)` share the exact same physical frames: zero double-buffering, immediate coherency.
- `virtio_blk` transfers up to 4 KB (8 sectors) per VirtIO transaction directly into page-cache frames without accepting untrusted physical addresses or gaining access to `vfsd`'s VSpace.
- `servers/vfsd/pcache.c` has zero seL4 dependencies and is model-checked on the host under ASan + UBSan (`tests/host/test_pcache.c`).
- Step 4F (`ext2`) only needs to provide `readpage`, `writepage`, and `sync` on its `vnode_ops` to get full page caching, `mmap`, and direct DMA automatically.

## Update 2026-12-10 (review fixes)

- **Window size.** `FASTIX_PCACHE_MAX_FRAMES` is 32768 (128 MB of `vfsd` address space). RAM-only (`tmpfs`) pages can never be evicted, so together they may take at most `FASTIX_PCACHE_MAX_FRAMES - FASTIX_PCACHE_DISK_RESERVE` frames; past that they fail with `-ENOSPC`. Disk pages always find frames. (With the first 4096-frame window, 16 MB of `tmpfs` data starved `/dev/vda` and writes failed with `-ENOMEM`.)
- **`procd` touching file-backed buffers.** `procd` may read or write a file-backed user page only if it is present and, for a write to `MAP_SHARED`, already dirty in `vfsd` (otherwise the change would be lost at writeback or eviction). If not, the `vms_*` call returns the internal `-FASTIX_EPAGEIN` before any side effect; the syscall layer loads the page through `vfsd` exactly like a page fault, answers `-EPAGEIN`, and the `libfastix_sys` stub repeats the call. Past end of file the call fails with `-EFAULT` (no `SIGBUS`), like Linux. Calls that cannot be repeated once started (pipe/eventfd read, `wait4`, `waitid`) check the buffer with `vms_user_check` before consuming data or reaping a child.
- **Writeback order.** `pcache` marks a page clean and write-protects it *before* writing it to disk, and marks it dirty again if the write fails, so a change made while the page is on its way to disk faults and is saved next time.
- **Open/close accounting.** The finished `MMAP_OPEN` work item becomes the file's reserved `MMAP_CLOSE` item (or undoes the open if `procd` cannot track it), so no allocation can leave a `vnode` reference behind.
