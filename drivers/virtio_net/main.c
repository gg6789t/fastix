/*
 * drivers/virtio_net/main.c - isolated VirtIO-MMIO network device driver (Rank 20).
 * Owns only its VirtIO-MMIO frame, IRQ handler cap, 4 private DMA pages
 * (DMA 0 = RX queue + RX slot 0, DMA 1 = TX queue + TX hdr/inline buf,
 * DMA 2..3 = 4 extra pre-posted RX slots), and its CNode cap for RX wake ntfn
 * and zero-copy TX DMA frame transfers.
 */
#include <stdbool.h>
#include <stdint.h>

#include <arch/vm.h>
#include <fastix/config.h>
#include <fastix/dev_proto.h>
#include <fastix/errno.h>
#include <libdriver/dma.h>
#include <libdriver/irq.h>
#include <libdriver/mmio.h>
#include <libdriver/virtio.h>
#include <libos/mem.h>
#include <sel4/sel4.h>

#define VIRTIO_NET_F_MAC (1U << 5)
#define RX_SLOT_COUNT    5U
#define RX_SLOT_STRIDE   2048U
#define RX_RING_CAP      8U
#define TX_HDR_OFF       VIRTIO_VQ_SCRATCH_OFF
#define TX_INLINE_OFF    2048U
#define RX_HDR_MAX       12U
#define MAX_MR_WORDS     (FASTIX_NET_INLINE_MAX / sizeof(uint64_t))

struct net_vq {
    struct drv_dma_buf dma;
    volatile struct virtq_desc *desc;
    volatile struct virtq_avail *avail;
    volatile struct virtq_used *used;
    uint16_t last_used;
};

struct rx_pkt {
    uint16_t len;
    uint8_t data[FASTIX_ETH_FRAME_MAX + 4U];
};

static uintptr_t net_mmio;
static struct drv_irq net_irq;
static struct net_vq rxq, txq;
static struct drv_dma_buf rx_extra[2]; /* DMA 2 and DMA 3 */
static uint32_t hdr_len = 12U;
static uint8_t mac_addr[6];
static uint64_t tx_pkts, rx_pkts;
static int init_err;
static bool has_client_ntfn;

static struct rx_pkt rx_ring[RX_RING_CAP];
static uint32_t rx_head, rx_tail;
static bool rx_cont_pending;
static uint16_t rx_cont_off;

static seL4_MessageInfo_t reply_err(int err)
{
    seL4_SetMR(0, (seL4_Word)(int64_t)err);
    return seL4_MessageInfo_new(0, 0, 0, 1);
}

static void rx_slot_loc(uint32_t s, struct drv_dma_buf **buf, uint32_t *off)
{
    if (s == 0) {
        *buf = &rxq.dma;
        *off = RX_SLOT_STRIDE;
    } else {
        *buf = &rx_extra[(s - 1U) / 2U];
        *off = ((s - 1U) & 1U) * RX_SLOT_STRIDE;
    }
}

static void rx_post_slot(uint32_t s)
{
    struct drv_dma_buf *b = NULL;
    uint32_t off = 0;
    rx_slot_loc(s, &b, &off);
    rxq.desc[s].addr = b->paddr + off;
    rxq.desc[s].len = hdr_len + FASTIX_ETH_FRAME_MAX + 4U;
    rxq.desc[s].flags = VIRTQ_DESC_F_WRITE;
    rxq.desc[s].next = 0;

    uint16_t aidx = rxq.avail->idx;
    rxq.avail->ring[aidx % VIRTIO_QSIZE] = (uint16_t)s;
    arch_wmb();
    rxq.avail->idx = (uint16_t)(aidx + 1U);
    (void)drv_dma_to_device(&rxq.dma, 0, VIRTIO_VQ_USED_OFF);
}

static void rx_drain_vq(void)
{
    if (init_err != 0) {
        return;
    }
    (void)drv_dma_from_device(&rxq.dma, VIRTIO_VQ_USED_OFF,
                              VIRTIO_VQ_SCRATCH_OFF - VIRTIO_VQ_USED_OFF);
    arch_rmb();
    bool got_any = false, reposted = false;
    while (rxq.used->idx != rxq.last_used) {
        struct virtq_used_elem e = rxq.used->ring[rxq.last_used % VIRTIO_QSIZE];
        rxq.last_used++;
        if (e.id < RX_SLOT_COUNT && e.len > hdr_len) {
            struct drv_dma_buf *b = NULL;
            uint32_t off = 0;
            rx_slot_loc(e.id, &b, &off);
            uint32_t plen = e.len - hdr_len;
            if (plen > FASTIX_ETH_FRAME_MAX) {
                plen = FASTIX_ETH_FRAME_MAX;
            }
            (void)drv_dma_from_device(b, off, e.len);
            uint32_t next = (rx_head + 1U) % RX_RING_CAP;
            if (next != rx_tail) {
                rx_ring[rx_head].len = (uint16_t)plen;
                memcpy(rx_ring[rx_head].data, (const uint8_t *)b->vaddr + off + hdr_len, plen);
                rx_head = next;
                rx_pkts++;
                got_any = true;
            }
        }
        if (e.id < RX_SLOT_COUNT) {
            rx_post_slot(e.id);
            reposted = true;
        }
    }
    if (reposted) {
        mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_NOTIFY, 0U);
    }
    if (got_any && has_client_ntfn) {
        seL4_Signal(DRV_CAP_CLIENT_NTFN);
    }
}

static void handle_irq(void)
{
    uint32_t isr = mmio_read32(net_mmio + VIRTIO_MMIO_INT_STATUS);
    if (isr != 0) {
        mmio_write32(net_mmio + VIRTIO_MMIO_INT_ACK, isr);
    }
    (void)drv_irq_ack(&net_irq);
    rx_drain_vq();
}

static int setup_vq(uint32_t qsel, uint32_t ver, struct net_vq *q, seL4_CPtr cap, void *va)
{
    int err = drv_dma_init(&q->dma, cap, va, FASTIX_PAGE_SIZE);
    if (err != 0) {
        return err;
    }
    mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_SEL, qsel);
    if (mmio_read32(net_mmio + VIRTIO_MMIO_QUEUE_NUM_MAX) < VIRTIO_QSIZE) {
        return -FASTIX_EIO;
    }
    memset(va, 0, FASTIX_PAGE_SIZE);
    err = drv_dma_to_device(&q->dma, 0, FASTIX_PAGE_SIZE);
    if (err != 0) {
        return err;
    }
    mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_NUM, VIRTIO_QSIZE);
    if (ver == VIRTIO_VERSION_MODERN) {
        uint64_t d = q->dma.paddr + VIRTIO_VQ_DESC_OFF;
        uint64_t a = q->dma.paddr + VIRTIO_VQ_AVAIL_OFF;
        uint64_t u = q->dma.paddr + VIRTIO_VQ_USED_OFF;
        mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)d);
        mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(d >> 32));
        mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)a);
        mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (uint32_t)(a >> 32));
        mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)u);
        mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_USED_HIGH, (uint32_t)(u >> 32));
        mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_READY, 1U);
    } else {
        mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_ALIGN, 256U);
        mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_PFN,
                     (uint32_t)(q->dma.paddr >> FASTIX_PAGE_SHIFT));
    }
    uint8_t *base = va;
    q->desc = (volatile struct virtq_desc *)(void *)(base + VIRTIO_VQ_DESC_OFF);
    q->avail = (volatile struct virtq_avail *)(void *)(base + VIRTIO_VQ_AVAIL_OFF);
    q->used = (volatile struct virtq_used *)(void *)(base + VIRTIO_VQ_USED_OFF);
    q->last_used = 0;
    return 0;
}

static int negotiate_features(uint32_t ver, uint32_t *st, bool *has_mac)
{
    mmio_write32(net_mmio + VIRTIO_MMIO_DEVICE_FEAT_SEL, 0U);
    uint32_t feat_lo = mmio_read32(net_mmio + VIRTIO_MMIO_DEVICE_FEATURES);
    *has_mac = (feat_lo & VIRTIO_NET_F_MAC) != 0;
    uint32_t drv_lo = *has_mac ? VIRTIO_NET_F_MAC : 0U;

    if (ver == VIRTIO_VERSION_MODERN) {
        mmio_write32(net_mmio + VIRTIO_MMIO_DEVICE_FEAT_SEL, 1U);
        if ((mmio_read32(net_mmio + VIRTIO_MMIO_DEVICE_FEATURES) & 1U) == 0) {
            return -FASTIX_ENODEV;
        }
        mmio_write32(net_mmio + VIRTIO_MMIO_DRIVER_FEAT_SEL, 0U);
        mmio_write32(net_mmio + VIRTIO_MMIO_DRIVER_FEATURES, drv_lo);
        mmio_write32(net_mmio + VIRTIO_MMIO_DRIVER_FEAT_SEL, 1U);
        mmio_write32(net_mmio + VIRTIO_MMIO_DRIVER_FEATURES, 1U);
        *st |= VIRTIO_STATUS_FEATURES_OK;
        mmio_write32(net_mmio + VIRTIO_MMIO_STATUS, *st);
        if ((mmio_read32(net_mmio + VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK) == 0) {
            return -FASTIX_EIO;
        }
        hdr_len = 12U;
    } else {
        mmio_write32(net_mmio + VIRTIO_MMIO_DRIVER_FEAT_SEL, 0U);
        mmio_write32(net_mmio + VIRTIO_MMIO_DRIVER_FEATURES, drv_lo);
        mmio_write32(net_mmio + VIRTIO_MMIO_GUEST_PAGE_SIZE, FASTIX_PAGE_SIZE);
        hdr_len = 10U;
    }
    return 0;
}

static int net_hw_init(const struct drv_bootinfo *bi)
{
    net_mmio = (uintptr_t)DRV_VADDR_MMIO + bi->mmio_offset;
    if (mmio_read32(net_mmio + VIRTIO_MMIO_MAGIC) != VIRTIO_MAGIC_VALUE ||
        mmio_read32(net_mmio + VIRTIO_MMIO_DEVICE_ID) != VIRTIO_DEV_NET) {
        return -FASTIX_ENODEV;
    }
    uint32_t ver = mmio_read32(net_mmio + VIRTIO_MMIO_VERSION);
    if (ver != VIRTIO_VERSION_LEGACY && ver != VIRTIO_VERSION_MODERN) {
        return -FASTIX_ENODEV;
    }
    int err = drv_irq_bind(&net_irq, DRV_CAP_IRQ_HANDLER, DRV_CAP_IRQ_NTFN);
    if (err != 0) {
        return err;
    }
    mmio_write32(net_mmio + VIRTIO_MMIO_STATUS, 0);
    while (mmio_read32(net_mmio + VIRTIO_MMIO_STATUS) != 0) {
    }
    uint32_t st = VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER;
    mmio_write32(net_mmio + VIRTIO_MMIO_STATUS, VIRTIO_STATUS_ACK);
    mmio_write32(net_mmio + VIRTIO_MMIO_STATUS, st);

    bool has_mac = false;
    err = negotiate_features(ver, &st, &has_mac);
    if (err != 0) {
        return err;
    }
    err = drv_dma_init(&rx_extra[0], DRV_CAP_DMA_FRAME_2, (void *)(uintptr_t)DRV_VADDR_DMA_2,
                       FASTIX_PAGE_SIZE);
    if (err == 0) {
        err = drv_dma_init(&rx_extra[1], DRV_CAP_DMA_FRAME_3, (void *)(uintptr_t)DRV_VADDR_DMA_3,
                           FASTIX_PAGE_SIZE);
    }
    if (err == 0) {
        err = setup_vq(0U, ver, &rxq, DRV_CAP_DMA_FRAME_0, (void *)(uintptr_t)DRV_VADDR_DMA_0);
    }
    if (err == 0) {
        err = setup_vq(1U, ver, &txq, DRV_CAP_DMA_FRAME_1, (void *)(uintptr_t)DRV_VADDR_DMA_1);
    }
    if (err != 0) {
        return err;
    }
    static const uint8_t fallback[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    for (uint32_t i = 0; i < 6U; i++) {
        mac_addr[i] = has_mac ? mmio_read8(net_mmio + VIRTIO_MMIO_CONFIG + i) : fallback[i];
    }
    mmio_write32(net_mmio + VIRTIO_MMIO_STATUS, st | VIRTIO_STATUS_DRIVER_OK);
    for (uint32_t s = 0; s < RX_SLOT_COUNT; s++) {
        rx_post_slot(s);
    }
    mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_NOTIFY, 0U);
    return 0;
}

static int tx_submit_paddr(uint64_t frame_paddr, uint32_t len)
{
    memset((uint8_t *)txq.dma.vaddr + TX_HDR_OFF, 0, RX_HDR_MAX);
    int err = drv_dma_to_device(&txq.dma, TX_HDR_OFF, 64U);
    if (err != 0) {
        return err;
    }
    txq.desc[0] = (struct virtq_desc){
        .addr = txq.dma.paddr + TX_HDR_OFF, .len = hdr_len, .flags = VIRTQ_DESC_F_NEXT, .next = 1U
    };
    txq.desc[1] = (struct virtq_desc){ .addr = frame_paddr, .len = len, .flags = 0, .next = 0 };
    uint16_t aidx = txq.avail->idx;
    txq.avail->ring[aidx % VIRTIO_QSIZE] = 0U;
    arch_wmb();
    txq.avail->idx = (uint16_t)(aidx + 1U);
    err = drv_dma_to_device(&txq.dma, 0, VIRTIO_VQ_USED_OFF);
    if (err != 0) {
        return err;
    }
    mmio_write32(net_mmio + VIRTIO_MMIO_QUEUE_NOTIFY, 1U);
    for (;;) {
        (void)drv_dma_from_device(&txq.dma, VIRTIO_VQ_USED_OFF,
                                  VIRTIO_VQ_SCRATCH_OFF - VIRTIO_VQ_USED_OFF);
        arch_rmb();
        if (txq.used->idx != txq.last_used) {
            txq.last_used++;
            tx_pkts++;
            return 0;
        }
        seL4_Word ib = 0;
        seL4_Wait(net_irq.ntfn, &ib);
        handle_irq();
    }
}

static seL4_MessageInfo_t op_tx_inline(seL4_Word n)
{
    if (init_err != 0) {
        return reply_err(init_err);
    }
    if (n < 2U) {
        return reply_err(-FASTIX_EINVAL);
    }
    uint64_t len = seL4_GetMR(0);
    if (len < FASTIX_ETH_FRAME_MIN || len > FASTIX_NET_INLINE_MAX) {
        return reply_err(-FASTIX_EINVAL);
    }
    size_t nw = (size_t)((len + 7U) / 8U);
    if (n < 1U + nw) {
        return reply_err(-FASTIX_EINVAL);
    }
    uint8_t *dst = (uint8_t *)txq.dma.vaddr + TX_INLINE_OFF;
    for (size_t i = 0; i < nw; i++) {
        uint64_t w = seL4_GetMR(1U + i);
        size_t take = len - i * 8U < 8U ? (size_t)(len - i * 8U) : 8U;
        memcpy(dst + i * 8U, &w, take);
    }
    int err = drv_dma_to_device(&txq.dma, TX_INLINE_OFF, (size_t)len);
    if (err == 0) {
        err = tx_submit_paddr(txq.dma.paddr + TX_INLINE_OFF, (uint32_t)len);
    }
    return reply_err(err);
}

static seL4_MessageInfo_t op_tx_dma(seL4_Word badge, seL4_MessageInfo_t req)
{
    if (badge != NET_BADGE_DMA) {
        return reply_err(-FASTIX_EPERM);
    }
    if (init_err != 0) {
        return reply_err(init_err);
    }
    if (seL4_MessageInfo_get_length(req) < 2U || seL4_MessageInfo_get_extraCaps(req) != 1U ||
        seL4_MessageInfo_get_capsUnwrapped(req) != 0U) {
        return reply_err(-FASTIX_EINVAL);
    }
    uint64_t off = seL4_GetMR(0), len = seL4_GetMR(1);
    if (len < FASTIX_ETH_FRAME_MIN || len > FASTIX_ETH_FRAME_MAX || off > FASTIX_PAGE_SIZE ||
        len > FASTIX_PAGE_SIZE - off) {
        return reply_err(-FASTIX_EINVAL);
    }
    uint64_t paddr = 0;
    if (arch_page_get_paddr(DRV_CAP_XFER_FRAME, &paddr) != seL4_NoError) {
        return reply_err(-FASTIX_EINVAL);
    }
    return reply_err(tx_submit_paddr(paddr + off, (uint32_t)len));
}

static seL4_MessageInfo_t op_rx(void)
{
    rx_drain_vq();
    if (rx_cont_pending && rx_tail != rx_head) {
        rx_tail = (rx_tail + 1U) % RX_RING_CAP;
        rx_cont_pending = false;
    }
    if (rx_tail == rx_head) {
        seL4_SetMR(0, 0);
        seL4_SetMR(1, 0);
        return seL4_MessageInfo_new(0, 0, 0, 2);
    }
    const struct rx_pkt *p = &rx_ring[rx_tail];
    uint16_t chunk = p->len > FASTIX_NET_INLINE_MAX ? FASTIX_NET_INLINE_MAX : p->len;
    seL4_SetMR(0, p->len);
    seL4_SetMR(1, chunk);
    size_t nw = (chunk + 7U) / 8U;
    for (size_t i = 0; i < nw; i++) {
        uint64_t w = 0;
        size_t take = chunk - i * 8U < 8U ? (size_t)(chunk - i * 8U) : 8U;
        memcpy(&w, p->data + i * 8U, take);
        seL4_SetMR(2U + i, w);
    }
    if (chunk < p->len) {
        rx_cont_pending = true;
        rx_cont_off = chunk;
    } else {
        rx_tail = (rx_tail + 1U) % RX_RING_CAP;
    }
    return seL4_MessageInfo_new(0, 0, 0, 2U + nw);
}

static seL4_MessageInfo_t op_rx_cont(void)
{
    if (!rx_cont_pending || rx_tail == rx_head) {
        return reply_err(-FASTIX_EINVAL);
    }
    const struct rx_pkt *p = &rx_ring[rx_tail];
    uint16_t rem = (uint16_t)(p->len - rx_cont_off);
    seL4_SetMR(0, rem);
    size_t nw = (rem + 7U) / 8U;
    for (size_t i = 0; i < nw; i++) {
        uint64_t w = 0;
        size_t take = rem - i * 8U < 8U ? (size_t)(rem - i * 8U) : 8U;
        memcpy(&w, p->data + rx_cont_off + i * 8U, take);
        seL4_SetMR(1U + i, w);
    }
    rx_tail = (rx_tail + 1U) % RX_RING_CAP;
    rx_cont_pending = false;
    return seL4_MessageInfo_new(0, 0, 0, 1U + nw);
}

static seL4_MessageInfo_t op_set_ntfn(seL4_Word badge, seL4_MessageInfo_t req)
{
    if (badge != NET_BADGE_DMA) {
        return reply_err(-FASTIX_EPERM);
    }
    if (seL4_MessageInfo_get_extraCaps(req) != 1U) {
        return reply_err(-FASTIX_EINVAL);
    }
    (void)seL4_CNode_Delete(DRV_CAP_SELF_CNODE, DRV_CAP_CLIENT_NTFN, seL4_WordBits);
    if (seL4_CNode_Move(DRV_CAP_SELF_CNODE, DRV_CAP_CLIENT_NTFN, seL4_WordBits, DRV_CAP_SELF_CNODE,
                        DRV_CAP_XFER_FRAME, seL4_WordBits) != seL4_NoError) {
        has_client_ntfn = false;
        return reply_err(-FASTIX_EIO);
    }
    has_client_ntfn = true;
    rx_drain_vq();
    if (rx_tail != rx_head) {
        seL4_Signal(DRV_CAP_CLIENT_NTFN);
    }
    return reply_err(0);
}

static seL4_MessageInfo_t op_info(void)
{
    if (init_err != 0) {
        return reply_err(init_err);
    }
    uint64_t mac = 0;
    for (uint32_t i = 0; i < 6U; i++) {
        mac |= (uint64_t)mac_addr[i] << (i * 8U);
    }
    seL4_SetMR(0, 0);
    seL4_SetMR(1, mac);
    seL4_SetMR(2, FASTIX_ETH_MTU);
    seL4_SetMR(3, tx_pkts);
    seL4_SetMR(4, rx_pkts);
    return seL4_MessageInfo_new(0, 0, 0, 5);
}

static seL4_MessageInfo_t handle_req(seL4_Word badge, seL4_MessageInfo_t req)
{
    seL4_Word op = seL4_MessageInfo_get_label(req);
    seL4_Word n = seL4_MessageInfo_get_length(req);
    seL4_MessageInfo_t reply;

    switch (op) {
    case NET_OP_INFO:
        reply = op_info();
        break;
    case NET_OP_SET_NTFN:
        reply = op_set_ntfn(badge, req);
        break;
    case NET_OP_TX_INLINE:
        reply = op_tx_inline(n);
        break;
    case NET_OP_TX_DMA:
        reply = op_tx_dma(badge, req);
        break;
    case NET_OP_RX:
        reply = op_rx();
        break;
    case NET_OP_RX_CONT:
        reply = op_rx_cont();
        break;
    default:
        reply = reply_err(-FASTIX_ENOSYS);
        break;
    }
    if (seL4_MessageInfo_get_extraCaps(req) > 0) {
        (void)seL4_CNode_Delete(DRV_CAP_SELF_CNODE, DRV_CAP_XFER_FRAME, seL4_WordBits);
    }
    return reply;
}

_Noreturn void drv_main(const struct drv_bootinfo *bi)
{
    init_err = net_hw_init(bi);
    seL4_SetCapReceivePath(DRV_CAP_SELF_CNODE, DRV_CAP_XFER_FRAME, seL4_WordBits);

    seL4_Word badge = 0;
    seL4_MessageInfo_t msg = seL4_Recv(DRV_CAP_SERVICE_EP, &badge, DRV_CAP_REPLY);
    for (;;) {
        if (badge == 1U) {
            handle_irq();
            msg = seL4_Recv(DRV_CAP_SERVICE_EP, &badge, DRV_CAP_REPLY);
            continue;
        }
        seL4_MessageInfo_t reply = handle_req(badge, msg);
        msg = seL4_ReplyRecv(DRV_CAP_SERVICE_EP, reply, &badge, DRV_CAP_REPLY);
    }
}
