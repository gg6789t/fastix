/* main.c - isolated VirtIO GPU 2D console. Stream four scanlines through three DMA pages. */
#include <fastix/abi.h>
#include <fastix/dev_proto.h>
#include <fastix/errno.h>
#include <libdriver/virtio.h>
#include <libos/mem.h>
#include "screen.h"

enum command {
    CREATE = 0x101,
    SET_SCANOUT = 0x103,
    FLUSH = 0x104,
    TRANSFER = 0x105,
    ATTACH = 0x106,
    OK_NODATA = 0x1100,
    B8G8R8X8 = 2,
    RESOURCE = 1,
    STRIPE = 4
};

struct header {
    uint32_t type, flags;
    uint64_t fence;
    uint32_t ctx, padding;
};

struct rect {
    uint32_t x, y, width, height;
};

struct backing {
    uint64_t addr;
    uint32_t len, padding;
};

struct request {
    struct header hdr;
    union {
        struct {
            uint32_t id, format, width, height;
        } create;
        struct {
            uint32_t id, count;
            struct backing entry[DRV_MAX_DMA - 1];
        } attach;
        struct {
            struct rect rect;
            uint32_t scanout, id;
        } scan;
        struct {
            struct rect rect;
            uint64_t offset;
            uint32_t id, pad;
        } transfer;
        struct {
            struct rect rect;
            uint32_t id, pad;
        } flush;
    };
};

_Static_assert(sizeof(struct header) == 24 && sizeof(struct request) == 80, "VirtIO GPU 2D layout");
_Static_assert(STRIPE * FASTIX_SCREEN_W * sizeof(uint32_t) <= (DRV_MAX_DMA - 1) * FASTIX_PAGE_SIZE,
               "pixel staging capacity");
_Static_assert(FASTIX_GLYPH_H % STRIPE == 0, "whole scanline batches");

static struct virtio_dev gpu;
static struct drv_dma_buf pixels[DRV_MAX_DMA - 1];
static struct screen screens[FASTIX_VT_COUNT];
static unsigned visible;

static int command(const struct request *req, size_t size)
{
    uint8_t *base = gpu.qdma.vaddr;
    size_t off = VIRTIO_VQ_SCRATCH_OFF;
    size_t reply_off = off + 128;
    memcpy(base + off, req, size);
    struct header *reply = (struct header *)(void *)(base + reply_off);
    memset(reply, 0, sizeof(*reply));
    struct virtio_seg segs[] = { { gpu.qdma.paddr + off, (uint32_t)size, false },
                                 { gpu.qdma.paddr + reply_off, sizeof(*reply), true } };
    int rc = drv_dma_to_device(&gpu.qdma, off, reply_off + sizeof(*reply) - off);
    uint32_t len = 0;
    if (rc == 0) {
        rc = virtio_submit_sync(&gpu, segs, 2, &len);
    }
    if (rc == 0) {
        rc = drv_dma_from_device(&gpu.qdma, reply_off, sizeof(*reply));
    }
    if (rc != 0) {
        return rc;
    }
    return len == sizeof(*reply) && reply->type == OK_NODATA ? 0 : -FASTIX_EIO;
}

static int setup_display(void)
{
    struct request create = { .hdr.type = CREATE,
                              .create = { RESOURCE, B8G8R8X8, FASTIX_SCREEN_W, FASTIX_SCREEN_H } };
    int rc = command(&create, sizeof(create.hdr) + sizeof(create.create));
    if (rc != 0) {
        return rc;
    }
    struct request attach = { .hdr.type = ATTACH,
                              .attach = { .id = RESOURCE, .count = DRV_MAX_DMA - 1 } };
    static const seL4_CPtr caps[] = { DRV_CAP_DMA_FRAME_1, DRV_CAP_DMA_FRAME_2,
                                      DRV_CAP_DMA_FRAME_3 };
    for (unsigned i = 0; i < attach.attach.count; i++) {
        void *va = (void *)(uintptr_t)(DRV_VADDR_DMA_1 + i * FASTIX_PAGE_SIZE);
        rc = drv_dma_init(&pixels[i], caps[i], va, FASTIX_PAGE_SIZE);
        if (rc != 0) {
            return rc;
        }
        attach.attach.entry[i] = (struct backing){ pixels[i].paddr, FASTIX_PAGE_SIZE, 0 };
    }
    rc = command(&attach, sizeof(attach));
    if (rc != 0) {
        return rc;
    }
    struct request scan = { .hdr.type = SET_SCANOUT,
                            .scan = { { 0, 0, FASTIX_SCREEN_W, FASTIX_SCREEN_H }, 0, RESOURCE } };
    return command(&scan, sizeof(scan.hdr) + sizeof(scan.scan));
}

static int transfer(const struct screen *s, unsigned y)
{
    uint32_t *dst = pixels[0].vaddr;
    for (unsigned i = 0; i < STRIPE; i++) {
        screen_line(s, y + i, dst + i * FASTIX_SCREEN_W);
    }
    for (unsigned i = 0; i < DRV_MAX_DMA - 1; i++) {
        int rc = drv_dma_to_device(&pixels[i], 0, FASTIX_PAGE_SIZE);
        if (rc != 0) {
            return rc;
        }
    }
    struct request req = { .hdr.type = TRANSFER,
                           .transfer = { { 0, y, FASTIX_SCREEN_W, STRIPE }, 0, RESOURCE, 0 } };
    return command(&req, sizeof(req.hdr) + sizeof(req.transfer));
}

static int redraw(struct screen *s)
{
    for (unsigned row = 0; row < FASTIX_VT_ROWS; row++) {
        if (!(s->dirty & (1u << row))) {
            continue;
        }
        for (unsigned dy = 0; dy < FASTIX_GLYPH_H; dy += STRIPE) {
            int rc = transfer(s, row * FASTIX_GLYPH_H + dy);
            if (rc != 0) {
                return rc;
            }
        }
    }
    struct request req = { .hdr.type = FLUSH,
                           .flush = { { 0, 0, FASTIX_SCREEN_W, FASTIX_SCREEN_H }, RESOURCE, 0 } };
    int rc = command(&req, sizeof(req.hdr) + sizeof(req.flush));
    if (rc == 0) {
        s->dirty = 0;
    }
    return rc;
}

static int handle(seL4_MessageInfo_t msg)
{
    size_t words = seL4_MessageInfo_get_length(msg);
    if (words < 1 || seL4_GetMR(0) >= FASTIX_VT_COUNT) {
        return -FASTIX_EINVAL;
    }
    unsigned vt = (unsigned)seL4_GetMR(0);
    struct screen *s = &screens[vt];
    if (seL4_MessageInfo_get_label(msg) == GPU_OP_SHOW) {
        visible = vt;
        s->dirty = (1u << FASTIX_VT_ROWS) - 1u;
    } else if (seL4_MessageInfo_get_label(msg) == GPU_OP_WRITE && words >= 2) {
        size_t n = seL4_GetMR(1);
        if (n > FASTIX_IPC_INLINE_DATA_MAX || n > (words - 2) * sizeof(seL4_Word)) {
            return -FASTIX_EINVAL;
        }
        uint64_t data[FASTIX_IPC_INLINE_DATA_MAX / sizeof(uint64_t)];
        for (size_t i = 0; i * sizeof(uint64_t) < n; i++) {
            data[i] = seL4_GetMR((int)i + 2);
        }
        screen_write(s, (const uint8_t *)data, n);
    } else {
        return -FASTIX_EINVAL;
    }
    return vt == visible ? redraw(s) : 0;
}

_Noreturn void drv_main(const struct drv_bootinfo *bi)
{
    for (unsigned i = 0; i < FASTIX_VT_COUNT; i++) {
        screen_init(&screens[i]);
    }
    int rc =
        virtio_init(&gpu, DRV_VADDR_MMIO + bi->mmio_offset, VIRTIO_DEV_GPU, DRV_CAP_DMA_FRAME_0,
                    (void *)(uintptr_t)DRV_VADDR_DMA_0, DRV_CAP_IRQ_HANDLER, DRV_CAP_IRQ_NTFN);
    if (rc == 0) {
        rc = setup_display();
    }
    seL4_Word badge = 0;
    seL4_MessageInfo_t msg = seL4_Recv(DRV_CAP_SERVICE_EP, &badge, DRV_CAP_REPLY);
    for (;;) {
        int result = rc == 0 ? handle(msg) : rc;
        seL4_SetMR(0, (seL4_Word)(int64_t)result);
        msg = seL4_ReplyRecv(DRV_CAP_SERVICE_EP, seL4_MessageInfo_new(0, 0, 0, 1), &badge,
                             DRV_CAP_REPLY);
    }
}
