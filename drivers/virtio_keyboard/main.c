/* main.c - VirtIO input event queue for the QEMU keyboard. Only ttyd gets key events. */
#include <fastix/config.h>
#include <fastix/dev_proto.h>
#include <fastix/errno.h>
#include <libdriver/mmio.h>
#include <libdriver/virtio.h>
#include <sel4/sel4.h>

struct event {
    uint16_t type, code;
    uint32_t value;
};

static struct virtio_dev dev;
static bool subscribed;

static int publish(uint16_t next)
{
    arch_wmb();
    dev.avail->idx = next;
    int rc = drv_dma_to_device(&dev.qdma, 0, VIRTIO_VQ_USED_OFF);
    if (rc == 0) {
        mmio_write32(dev.mmio + VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    }
    return rc;
}

static int setup(const struct drv_bootinfo *bi)
{
    int rc =
        virtio_init(&dev, DRV_VADDR_MMIO + bi->mmio_offset, VIRTIO_DEV_INPUT, DRV_CAP_DMA_FRAME_0,
                    (void *)(uintptr_t)DRV_VADDR_DMA_0, DRV_CAP_IRQ_HANDLER, DRV_CAP_IRQ_NTFN);
    if (rc != 0) {
        return rc;
    }
    for (uint16_t i = 0; i < VIRTIO_QSIZE; i++) {
        dev.desc[i].addr = dev.qdma.paddr + VIRTIO_VQ_SCRATCH_OFF + i * sizeof(struct event);
        dev.desc[i].len = sizeof(struct event);
        dev.desc[i].flags = VIRTQ_DESC_F_WRITE;
        dev.avail->ring[i] = i;
    }
    return publish(VIRTIO_QSIZE);
}

static int read_key(void)
{
    int rc =
        drv_dma_from_device(&dev.qdma, VIRTIO_VQ_USED_OFF, FASTIX_PAGE_SIZE - VIRTIO_VQ_USED_OFF);
    if (rc != 0) {
        return rc;
    }
    uint16_t end = dev.used->idx;
    arch_rmb();
    if ((uint16_t)(end - dev.last_used) > VIRTIO_QSIZE) {
        return -FASTIX_EIO;
    }
    uint8_t *base = dev.qdma.vaddr;
    struct event *events = (struct event *)(void *)(base + VIRTIO_VQ_SCRATCH_OFF);
    while (end != dev.last_used) {
        struct virtq_used_elem entry = dev.used->ring[dev.last_used++ % VIRTIO_QSIZE];
        if (entry.id >= VIRTIO_QSIZE || entry.len != sizeof(struct event)) {
            return -FASTIX_EIO;
        }
        struct event e = events[entry.id];
        uint16_t next = dev.avail->idx;
        dev.avail->ring[next % VIRTIO_QSIZE] = (uint16_t)entry.id;
        rc = publish((uint16_t)(next + 1u));
        if (rc != 0) {
            return rc;
        }
        if (e.type == 1 && e.value <= 2) {
            seL4_SetMR(1, e.code);
            seL4_SetMR(2, e.value);
            return 1;
        }
    }
    return 0;
}

static int request(seL4_MessageInfo_t msg)
{
    if (seL4_MessageInfo_get_label(msg) == KBD_OP_READ) {
        return read_key();
    }
    if (seL4_MessageInfo_get_label(msg) != KBD_OP_SET_NTFN ||
        seL4_MessageInfo_get_extraCaps(msg) != 1 || subscribed) {
        return -FASTIX_EINVAL;
    }
    subscribed = true;
    seL4_Signal(DRV_CAP_XFER_FRAME);
    return 0;
}

_Noreturn void drv_main(const struct drv_bootinfo *bi)
{
    int rc = setup(bi);
    seL4_SetCapReceivePath(DRV_CAP_SELF_CNODE, DRV_CAP_XFER_FRAME, seL4_WordBits);
    seL4_Word badge = 0;
    seL4_MessageInfo_t msg = seL4_Recv(DRV_CAP_SERVICE_EP, &badge, DRV_CAP_REPLY);
    for (;;) {
        if (badge != 0) {
            if (rc == 0) {
                uint32_t status = mmio_read32(dev.mmio + VIRTIO_MMIO_INT_STATUS);
                mmio_write32(dev.mmio + VIRTIO_MMIO_INT_ACK, status);
                rc = drv_irq_ack(&dev.irq);
                if (subscribed) {
                    seL4_Signal(DRV_CAP_XFER_FRAME);
                }
            }
            msg = seL4_Recv(DRV_CAP_SERVICE_EP, &badge, DRV_CAP_REPLY);
            continue;
        }
        int result = rc == 0 ? request(msg) : rc;
        seL4_SetMR(0, (seL4_Word)(int64_t)result);
        msg = seL4_ReplyRecv(DRV_CAP_SERVICE_EP, seL4_MessageInfo_new(0, 0, 0, result == 1 ? 3 : 1),
                             &badge, DRV_CAP_REPLY);
    }
}
