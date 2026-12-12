# virtio_net

Isolated VirtIO-MMIO network driver (Rank 20, `<= 32 KB`).

- **Capabilities:** VirtIO-MMIO frame, SPI IRQ handler + bound notification, 4 private DMA pages (`DMA_0` RX queue + slot 0, `DMA_1` TX queue + inline buf, `DMA_2..3` 4 extra RX slots), and its own CNode cap to accept a client wake notification (`NET_OP_SET_NTFN`) and transient zero-copy TX DMA frame caps (`NET_OP_TX_DMA`, restricted to `NET_BADGE_DMA`).
- **Operations (`include/fastix/dev_proto.h`):** `NET_OP_INFO`, `NET_OP_SET_NTFN`, `NET_OP_TX_INLINE`, `NET_OP_TX_DMA`, `NET_OP_RX`, `NET_OP_RX_CONT`.
- **Locks / rank:** single-threaded event loop (no locks); IPC rank 20.
