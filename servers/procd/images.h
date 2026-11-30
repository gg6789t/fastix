/*
 * images.h - boot initramfs.cpio embedded in procd, copied once into shared
 * read-only frames for devd and vfsd, and queried at boot for PID 1.
 */
#ifndef PROCD_IMAGES_H
#define PROCD_IMAGES_H

#include <stddef.h>
#include <stdint.h>

#include <libos/compiler.h>

#include "frame.h"

struct image {
    const char *name;
    const uint8_t *start;
    const uint8_t *end;
};

/* Copies embedded initramfs.cpio into shared read-only frames. Call once after frame_init(). */
LIBOS_MUST_CHECK int images_init(void);

/* Size in bytes and page count of the boot initramfs.cpio. */
size_t images_initramfs_size(void);
size_t images_initramfs_pages(void);
struct frame *images_initramfs_frame(size_t page_idx);

/* Boot/test images resolved from initramfs.cpio (0=vmtest, 1=hello_static, 2=hello_pie). */
const struct image *image_get(uint64_t index);

#endif /* PROCD_IMAGES_H */
