/* images.c - initramfs.cpio shared frames and boot image lookup (see images.h). */
#include <fastix/config.h>
#include <fastix/errno.h>
#include <fastix/vfs_proto.h>
#include <libos/cpio.h>

#include "images.h"

extern const uint8_t fastix_image_initramfs_start[], fastix_image_initramfs_end[];

#define MAX_INITRAMFS_PAGES (FASTIX_VFSD_INITRAMFS_MAX / FASTIX_PAGE_SIZE)

static struct frame *initramfs_frames[MAX_INITRAMFS_PAGES];
static size_t initramfs_n_pages;
static size_t initramfs_bytes;

static const struct {
    const char *name;
    const char *path;
} boot_image_specs[] = {
    { "vmtest", "/bin/vmtest" },
    { "hello_static", "/bin/hello_static" },
    { "hello_pie", "/bin/hello_pie" },
};

static struct image boot_images[sizeof(boot_image_specs) / sizeof(boot_image_specs[0])];

int images_init(void)
{
    initramfs_bytes = (size_t)(fastix_image_initramfs_end - fastix_image_initramfs_start);
    if (initramfs_bytes == 0 || initramfs_bytes > FASTIX_VFSD_INITRAMFS_MAX) {
        return -FASTIX_EINVAL;
    }
    initramfs_n_pages = (initramfs_bytes + FASTIX_PAGE_SIZE - 1u) / FASTIX_PAGE_SIZE;
    for (size_t i = 0; i < initramfs_n_pages; i++) {
        int err = frame_new(&initramfs_frames[i]);
        if (err != 0) {
            return err;
        }
        size_t off = i * FASTIX_PAGE_SIZE;
        size_t chunk = initramfs_bytes - off;
        if (chunk > FASTIX_PAGE_SIZE) {
            chunk = FASTIX_PAGE_SIZE;
        }
        err = frame_write(initramfs_frames[i], 0, fastix_image_initramfs_start + off, chunk, false);
        if (err != 0) {
            return err;
        }
    }
    struct cpio_entry init_e;
    if (cpio_find(fastix_image_initramfs_start, initramfs_bytes, "/sbin/init", &init_e) == 0) {
        boot_images[0] = (struct image){
            .name = "init",
            .start = init_e.data,
            .end = init_e.data + init_e.size,
        };
        return 0;
    }
    for (size_t i = 0; i < sizeof(boot_image_specs) / sizeof(boot_image_specs[0]); i++) {
        struct cpio_entry e;
        int err =
            cpio_find(fastix_image_initramfs_start, initramfs_bytes, boot_image_specs[i].path, &e);
        if (err != 0) {
            return err;
        }
        boot_images[i] = (struct image){
            .name = boot_image_specs[i].name,
            .start = e.data,
            .end = e.data + e.size,
        };
    }
    return 0;
}

size_t images_initramfs_size(void)
{
    return initramfs_bytes;
}

size_t images_initramfs_pages(void)
{
    return initramfs_n_pages;
}

struct frame *images_initramfs_frame(size_t page_idx)
{
    return page_idx < initramfs_n_pages ? initramfs_frames[page_idx] : NULL;
}

const struct image *image_get(uint64_t index)
{
    if (index >= sizeof(boot_images) / sizeof(boot_images[0])) {
        return NULL;
    }
    return boot_images[index].start != NULL ? &boot_images[index] : NULL;
}
