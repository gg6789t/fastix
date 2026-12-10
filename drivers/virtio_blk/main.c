/*
 * drivers/virtio_blk/main.c - isolated VirtIO-MMIO block device driver.
 * Owns only its VirtIO-MMIO frame, IRQ handler cap, 2 private DMA pages
 * (DMA 0 = split virtqueue + request header/status, DMA 1 = 512 B single-sector buffer),
 * and its own CNode cap to receive and immediately drop transient page-cache frame caps
 * for zero-copy direct DMA (BLK_OP_DMA_READ / BLK_OP_DMA_WRITE).
 */
#include <stdbool.h>
#include <stdint.h>

#include <arch/vm.h>
#include <fastix/config.h>
#include <fastix/dev_proto.h>
#include <fastix/errno.h>
#include <libdriver/mmio.h>
#include <libdriver/virtio.h>
#include <libos/mem.h>
#include <sel4/sel4.h>

/* VirtIO block request types and status codes (VirtIO 1.2 Section 5.2.6). */
#define VIRTIO_BLK_T_IN  0U
#define VIRTIO_BLK_T_OUT 1U
#define VIRTIO_BLK_S_OK  0U

#define SECTOR_SIZE    FASTIX_BLK_SECTOR_SIZE
#define SECTOR_WORDS   (SECTOR_SIZE / sizeof(uint64_t))
#define MAX_PAGE_SECTS (FASTIX_PAGE_SIZE / SECTOR_SIZE)
#define REQ_HDR_OFF    VIRTIO_VQ_SCRATCH_OFF
#define REQ_STATUS_OFF (VIRTIO_VQ_SCRATCH_OFF + 64U)

struct virtio_blk_req_hdr {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
};

static struct virtio_dev vdev;
static struct drv_dma_buf data_dma;
static uint64_t capacity_sectors;
static int init_err;

static seL4_MessageInfo_t reply_err(int err)
{
    seL4_SetMR(0, (seL4_Word)(int64_t)err);
    return seL4_MessageInfo_new(0, 0, 0, 1);
}

/* Submits one VirtIO block transfer directly to/from physical address `data_paddr`. */
static int blk_dma_submit(uint64_t sector, uint64_t data_paddr, uint32_t bytes, bool is_write)
{
    uint8_t *qbase = vdev.qdma.vaddr;
    struct virtio_blk_req_hdr *hdr = (struct virtio_blk_req_hdr *)(void *)(qbase + REQ_HDR_OFF);
    uint8_t *status = qbase + REQ_STATUS_OFF;

    hdr->type = is_write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
    hdr->reserved = 0;
    hdr->sector = sector;
    *status = 0xFFU;

    int err = drv_dma_to_device(&vdev.qdma, REQ_HDR_OFF, 128U);
    if (err != 0) {
        return err;
    }
    struct virtio_seg segs[3] = {
        { .paddr = vdev.qdma.paddr + REQ_HDR_OFF, .len = sizeof(*hdr), .dev_write = false },
        { .paddr = data_paddr, .len = bytes, .dev_write = !is_write },
        { .paddr = vdev.qdma.paddr + REQ_STATUS_OFF, .len = 1U, .dev_write = true },
    };
    err = virtio_submit_sync(&vdev, segs, 3, NULL);
    if (err != 0) {
        return err;
    }
    err = drv_dma_from_device(&vdev.qdma, REQ_STATUS_OFF, 64U);
    if (err != 0) {
        return err;
    }
    return *status == VIRTIO_BLK_S_OK ? 0 : -FASTIX_EIO;
}

static int blk_io_sector(uint64_t sector, bool is_write)
{
    if (init_err != 0) {
        return init_err;
    }
    if (sector >= capacity_sectors) {
        return -FASTIX_EINVAL;
    }
    int err = drv_dma_to_device(&data_dma, 0, SECTOR_SIZE);
    if (err != 0) {
        return err;
    }
    err = blk_dma_submit(sector, data_dma.paddr, SECTOR_SIZE, is_write);
    if (err == 0 && !is_write) {
        err = drv_dma_from_device(&data_dma, 0, SECTOR_SIZE);
    }
    return err;
}

static seL4_MessageInfo_t op_read_sector(seL4_Word n)
{
    if (n < 1U) {
        return reply_err(-FASTIX_EINVAL);
    }
    int err = blk_io_sector(seL4_GetMR(0), false);
    if (err != 0) {
        return reply_err(err);
    }
    const uint8_t *buf = data_dma.vaddr;
    seL4_SetMR(0, 0);
    for (size_t i = 0; i < SECTOR_WORDS; i++) {
        uint64_t w = 0;
        memcpy(&w, buf + i * sizeof(uint64_t), sizeof(uint64_t));
        seL4_SetMR(1U + i, w);
    }
    return seL4_MessageInfo_new(0, 0, 0, 1U + SECTOR_WORDS);
}

static seL4_MessageInfo_t op_write_sector(seL4_Word n)
{
    if (init_err != 0) {
        return reply_err(init_err);
    }
    if (n < 1U + SECTOR_WORDS) {
        return reply_err(-FASTIX_EINVAL);
    }
    uint64_t sector = seL4_GetMR(0);
    uint8_t *buf = data_dma.vaddr;
    for (size_t i = 0; i < SECTOR_WORDS; i++) {
        uint64_t w = seL4_GetMR(1U + i);
        memcpy(buf + i * sizeof(uint64_t), &w, sizeof(uint64_t));
    }
    return reply_err(blk_io_sector(sector, true));
}

/* Direct page-cache DMA: uses the unforgeable physical address of DRV_CAP_XFER_FRAME.
 * Restricted to callers carrying BLK_BADGE_DMA (minted by procd for vfsd only), so an
 * untrusted caller cannot substitute a fake endpoint cap for a frame cap. */
static seL4_MessageInfo_t op_dma_page(seL4_Word badge, seL4_MessageInfo_t req, bool is_write)
{
    if (badge != BLK_BADGE_DMA) {
        return reply_err(-FASTIX_EPERM);
    }
    if (init_err != 0) {
        return reply_err(init_err);
    }
    seL4_Word n = seL4_MessageInfo_get_length(req);
    if (n < 2U || seL4_MessageInfo_get_extraCaps(req) != 1U ||
        seL4_MessageInfo_get_capsUnwrapped(req) != 0U) {
        return reply_err(-FASTIX_EINVAL);
    }
    uint64_t sector = seL4_GetMR(0);
    uint64_t count = seL4_GetMR(1);
    uint64_t frame_off = n >= 3U ? seL4_GetMR(2) : 0ULL;
    if (count == 0 || count > MAX_PAGE_SECTS || frame_off > FASTIX_PAGE_SIZE ||
        (frame_off % SECTOR_SIZE) != 0 || count * SECTOR_SIZE > FASTIX_PAGE_SIZE - frame_off) {
        return reply_err(-FASTIX_EINVAL);
    }
    if (sector >= capacity_sectors || count > capacity_sectors - sector) {
        return reply_err(-FASTIX_EINVAL);
    }
    uint64_t paddr = 0;
    if (arch_page_get_paddr(DRV_CAP_XFER_FRAME, &paddr) != seL4_NoError) {
        return reply_err(-FASTIX_EINVAL);
    }
    int err = blk_dma_submit(sector, paddr + frame_off, (uint32_t)(count * SECTOR_SIZE), is_write);
    return reply_err(err);
}

static seL4_MessageInfo_t handle_req(seL4_Word badge, seL4_MessageInfo_t req)
{
    seL4_Word op = seL4_MessageInfo_get_label(req);
    seL4_Word n = seL4_MessageInfo_get_length(req);
    seL4_MessageInfo_t reply;

    switch (op) {
    case BLK_OP_INFO:
        if (init_err != 0) {
            reply = reply_err(init_err);
        } else {
            seL4_SetMR(0, 0);
            seL4_SetMR(1, capacity_sectors);
            seL4_SetMR(2, SECTOR_SIZE);
            reply = seL4_MessageInfo_new(0, 0, 0, 3);
        }
        break;
    case BLK_OP_READ:
        reply = op_read_sector(n);
        break;
    case BLK_OP_WRITE:
        reply = op_write_sector(n);
        break;
    case BLK_OP_DMA_READ:
        reply = op_dma_page(badge, req, false);
        break;
    case BLK_OP_DMA_WRITE:
        reply = op_dma_page(badge, req, true);
        break;
    case BLK_OP_FLUSH:
        /* Device runs write-through (VIRTIO_BLK_F_FLUSH not negotiated); barrier only. */
        reply = reply_err(init_err);
        break;
    default:
        reply = reply_err(-FASTIX_ENOSYS);
        break;
    }

    /* Always clear the receive slot so the driver never retains a caller's frame cap. */
    if (seL4_MessageInfo_get_extraCaps(req) > 0U && seL4_MessageInfo_get_capsUnwrapped(req) == 0U) {
        (void)seL4_CNode_Delete(DRV_CAP_SELF_CNODE, DRV_CAP_XFER_FRAME, seL4_WordBits);
    }
    return reply;
}

_Noreturn void drv_main(const struct drv_bootinfo *bi)
{
    uintptr_t mmio = (uintptr_t)DRV_VADDR_MMIO + bi->mmio_offset;
    void *dma0 = (void *)(uintptr_t)DRV_VADDR_DMA_0;
    void *dma1 = (void *)(uintptr_t)DRV_VADDR_DMA_1;

    init_err = virtio_init(&vdev, mmio, VIRTIO_DEV_BLK, DRV_CAP_DMA_FRAME_0, dma0,
                           DRV_CAP_IRQ_HANDLER, DRV_CAP_IRQ_NTFN);
    if (init_err == 0) {
        init_err = drv_dma_init(&data_dma, DRV_CAP_DMA_FRAME_1, dma1, FASTIX_PAGE_SIZE);
    }
    if (init_err == 0) {
        uint32_t cap_lo = mmio_read32(mmio + VIRTIO_MMIO_CONFIG);
        uint32_t cap_hi = mmio_read32(mmio + VIRTIO_MMIO_CONFIG + 4U);
        capacity_sectors = ((uint64_t)cap_hi << 32) | cap_lo;
    }

    seL4_SetCapReceivePath(DRV_CAP_SELF_CNODE, DRV_CAP_XFER_FRAME, seL4_WordBits);

    seL4_Word badge = 0;
    seL4_MessageInfo_t msg = seL4_Recv(DRV_CAP_SERVICE_EP, &badge, DRV_CAP_REPLY);
    for (;;) {
        seL4_MessageInfo_t reply = handle_req(badge, msg);
        msg = seL4_ReplyRecv(DRV_CAP_SERVICE_EP, reply, &badge, DRV_CAP_REPLY);
    }
}
