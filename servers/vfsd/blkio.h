/*
 * blkio.h - how a disk filesystem moves whole sectors between page-cache frames and its
 * block device. vfsd fills it from devfs (direct DMA); host tests fill it with a RAM disk.
 */
#ifndef VFSD_BLKIO_H
#define VFSD_BLKIO_H

#include <stdbool.h>
#include <stdint.h>

struct blk_io {
    /* Copies `count` sectors between disk sector `sector` and page-cache frame `pc_id`
     * (mapped at `page` in vfsd), starting `frame_off` bytes into the page. A transfer
     * stays inside the page. Returns 0 or -errno. */
    int (*xfer)(void *ctx, uint32_t pc_id, uint8_t *page, uint32_t frame_off, uint64_t sector,
                uint32_t count, bool write);
    int (*flush)(void *ctx); /* pushes the device write cache to stable storage */
    void *ctx;
    uint64_t sectors; /* disk size in sectors */
};

#endif /* VFSD_BLKIO_H */
