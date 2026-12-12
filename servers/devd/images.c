/*
 * servers/devd/images.c - resolves isolated driver ELFs from the read-only
 * initramfs.cpio mapped into devd (/lib/drivers/<name>).
 */
#include <fastix/errno.h>
#include <libos/cpio.h>

#include "devd_internal.h"

/* clang-format off */ /* hand-aligned table */
static const char *const drv_paths[FASTIX_DRV_COUNT] = {
    [FASTIX_DRV_UART]  = "lib/drivers/uart_pl011",
    [FASTIX_DRV_RTC]   = "lib/drivers/rtc_pl031",
    [FASTIX_DRV_RNG]   = "lib/drivers/virtio_rng",
    [FASTIX_DRV_BLK]   = "lib/drivers/virtio_blk",
    [FASTIX_DRV_FAULT] = "lib/drivers/fault_test",
    [FASTIX_DRV_NET]   = "lib/drivers/virtio_net",
    [FASTIX_DRV_GPU]   = "lib/drivers/virtio_gpu",
    [FASTIX_DRV_KBD]   = "lib/drivers/virtio_keyboard",
};
/* clang-format on */

/* clang-format off */ /* hand-aligned table */
static const char *const drv_names[FASTIX_DRV_COUNT] = {
    [FASTIX_DRV_UART]  = "uart_pl011",
    [FASTIX_DRV_RTC]   = "rtc_pl031",
    [FASTIX_DRV_RNG]   = "virtio_rng",
    [FASTIX_DRV_BLK]   = "virtio_blk",
    [FASTIX_DRV_FAULT] = "fault_test",
    [FASTIX_DRV_NET]   = "virtio_net",
    [FASTIX_DRV_GPU]   = "virtio_gpu",
    [FASTIX_DRV_KBD]   = "virtio_keyboard",
};
/* clang-format on */

static struct drv_image drv_images[FASTIX_DRV_COUNT];

int drv_images_init(const void *initramfs, size_t size)
{
    if (initramfs == NULL || size == 0) {
        return -FASTIX_EINVAL;
    }
    for (uint32_t k = 0; k < FASTIX_DRV_COUNT; k++) {
        struct cpio_entry e;
        int err = cpio_find(initramfs, size, drv_paths[k], &e);
        if (err != 0) {
            return err;
        }
        drv_images[k] = (struct drv_image){
            .name = drv_names[k],
            .start = e.data,
            .end = e.data + e.size,
        };
    }
    return 0;
}

const struct drv_image *drv_image_get(uint32_t kind)
{
    if (kind >= FASTIX_DRV_COUNT || drv_images[kind].start == NULL) {
        return NULL;
    }
    return &drv_images[kind];
}
