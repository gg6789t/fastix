# virtio_blk

Isolated driver for the VirtIO block device (the virtual disk). It owns only its VirtIO-MMIO slot,
two private DMA pages (`DMA_0` = split virtqueue + request header/status, `DMA_1` = single-sector
buffer), its interrupt, and its own CNode cap (`DRV_CAP_SELF_CNODE`) to receive and immediately
delete transient page-cache frame capabilities.

- **Operations (`include/fastix/dev_proto.h`):**
  - `BLK_OP_INFO`: capacity in sectors and sector size (512 B).
  - `BLK_OP_DMA_READ` / `BLK_OP_DMA_WRITE`: zero-copy DMA of 1..8 sectors (up to 4 KB) directly
    into/from a caller-transferred page-cache frame cap (`DRV_CAP_XFER_FRAME`). Restricted to
    callers carrying unforgeable badge `BLK_BADGE_DMA` (minted by `procd` for `vfsd` only;
    unprivileged callers get `-EPERM`). `DRV_CAP_XFER_FRAME` is deleted before every reply.
  - `BLK_OP_FLUSH`: write-cache barrier (write-through today while `VIRTIO_BLK_F_FLUSH` is unused).
  - `BLK_OP_READ` / `BLK_OP_WRITE`: single 512-byte sector via MRs (kept for low-level tests).
- **State:** one virtqueue, one request at a time, synchronous; IPC rank 20.
- **Design record:** `docs/adr/0005-page-cache-and-blk-dma.md`.
