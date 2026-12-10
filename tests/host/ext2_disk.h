/* ext2_disk.h - RAM-disk block device, mount/unmount and image helpers for test_ext2.c. */
#ifndef TEST_EXT2_DISK_H
#define TEST_EXT2_DISK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "../../servers/vfsd/vnode.h"

extern unsigned cur_seed, cur_step;

#define CHECK(c)                                                                           \
    do {                                                                                   \
        if (!(c)) {                                                                        \
            fprintf(stderr, "test_ext2: seed %u step %u failed: %s (line %d)\n", cur_seed, \
                    cur_step, #c, __LINE__);                                               \
            exit(1);                                                                       \
        }                                                                                  \
    } while (0)

/* A pristine image made by tools/ext2img.py (bytes owned by the helper). */
struct image {
    uint8_t *bytes;
    size_t size;
};

/* Runs `ext2img.py mkfs` and loads the result. */
void image_make(struct image *img, size_t size, unsigned block_size, bool populate);

/* Puts a copy of `img` on the RAM disk (dropping anything cached for the old disk). */
void disk_load(const struct image *img);

/* The RAM disk's bytes (to damage them, or to check them). */
uint8_t *disk_bytes(void);
size_t disk_size(void);

/* Makes every later disk write fail with -EIO (true) or work again (false). */
void disk_fail_writes(bool fail);

/* Mounts the RAM disk; returns the root (one reference held by the fake mount) or NULL with
 * *err set. */
struct vnode *fs_mount_disk(int *err);

/* Unmounts: checks that nothing but the root is still referenced, then destroys it. */
void fs_umount(struct vnode *root);

/* Runs `ext2img.py check --expect-clean` on the disk; true if consistent. */
bool disk_consistent(void);

/* Path helpers over vnode ops (paths relative to root, no "." or ".."). New reference. */
int path_lookup(struct vnode *root, const char *path, struct vnode **out);
int path_create(struct vnode *root, const char *path, uint32_t mode, const char *target,
                struct vnode **out);
int path_unlink(struct vnode *root, const char *path);

/* Reads the whole file into a new malloc buffer; returns its size or -errno. */
int64_t file_slurp(struct vnode *v, uint8_t **out);

#endif /* TEST_EXT2_DISK_H */
