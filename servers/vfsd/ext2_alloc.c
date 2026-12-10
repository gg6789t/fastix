/* ext2_alloc.c - ext2 group descriptors and the block and inode bitmaps (see ext2.h). */
#include <fastix/errno.h>

#include "ext2.h"

#define BYTE_FULL 0xFFu

int ext2_gd_get(struct ext2_fs *fs, uint32_t g, struct ebuf *b, uint8_t **gd)
{
    if (g >= fs->groups) {
        return -FASTIX_EUCLEAN;
    }
    uint64_t off = (uint64_t)g * EXT2_GD_SIZE;
    int err = ext2_bget(fs, fs->gdt_block + (uint32_t)(off >> fs->log_bs), b);
    if (err == 0) {
        *gd = b->p + (off & (fs->bs - 1u));
    }
    return err;
}

/* First clear bit in [start, count) of `map`, or `count` if there is none. */
static uint32_t find_zero(const uint8_t *map, uint32_t start, uint32_t count)
{
    uint32_t i = start;
    while (i < count) {
        if ((i & 7u) == 0 && map[i >> 3] == BYTE_FULL) {
            i += 8u;
            continue;
        }
        if (!(map[i >> 3] & (1u << (i & 7u)))) {
            return i;
        }
        i++;
    }
    return count;
}

/* Takes a clear bit in [start, count) of the bitmap at `bitmap_blk` (then, if `wrap`, in
 * [0, start)) and sets it. Returns 0 with *bit, -ENOSPC when none is clear, or an I/O error. */
static int take_bit(struct ext2_fs *fs, uint32_t bitmap_blk, uint32_t start, uint32_t count,
                    bool wrap, uint32_t *bit)
{
    struct ebuf b;
    int err = ext2_bget(fs, bitmap_blk, &b);
    if (err != 0) {
        return err;
    }
    uint32_t i = find_zero(b.p, start, count);
    if (i == count && wrap && start > 0) {
        i = find_zero(b.p, 0, start);
        i = i == start ? count : i;
    }
    if (i < count) {
        b.p[i >> 3] |= (uint8_t)(1u << (i & 7u));
        ext2_bdirty(&b, i >> 3, 1);
        *bit = i;
    }
    ext2_bput(&b);
    return i < count ? 0 : -FASTIX_ENOSPC;
}

/* Clears bit `i` of the bitmap at `bitmap_blk`; -EUCLEAN if it was already clear. */
static int drop_bit(struct ext2_fs *fs, uint32_t bitmap_blk, uint32_t i)
{
    struct ebuf b;
    int err = ext2_bget(fs, bitmap_blk, &b);
    if (err != 0) {
        return err;
    }
    uint8_t mask = (uint8_t)(1u << (i & 7u));
    if (!(b.p[i >> 3] & mask)) {
        err = -FASTIX_EUCLEAN; /* freeing something free: the disk is damaged */
    } else {
        b.p[i >> 3] &= (uint8_t)~mask;
        ext2_bdirty(&b, i >> 3, 1);
    }
    ext2_bput(&b);
    return err;
}

/* Adds `delta` to the 16-bit group-descriptor counter at `field` of group g. */
static int gd_add(struct ext2_fs *fs, uint32_t g, uint32_t field, int delta)
{
    struct ebuf b;
    uint8_t *gd = NULL;
    int err = ext2_gd_get(fs, g, &b, &gd);
    if (err != 0) {
        return err;
    }
    st16(gd + field, (uint32_t)((int)ld16(gd + field) + delta));
    ext2_bdirty(&b, (uint32_t)(gd + field - b.p), 2);
    ext2_bput(&b);
    return 0;
}

static int balloc_group(struct ext2_fs *fs, uint32_t g, uint32_t start, uint32_t *out)
{
    struct ebuf b;
    uint8_t *gd = NULL;
    int err = ext2_gd_get(fs, g, &b, &gd);
    if (err != 0) {
        return err;
    }
    uint32_t free = ld16(gd + GD_FREE_BLOCKS);
    uint32_t bitmap = ld32(gd + GD_BLOCK_BITMAP);
    ext2_bput(&b);
    if (free == 0) {
        return -FASTIX_ENOSPC;
    }
    uint32_t first = fs->first_data + g * fs->bpg;
    uint32_t count = fs->blocks_count - first < fs->bpg ? fs->blocks_count - first : fs->bpg;
    uint32_t bit = 0;
    err = take_bit(fs, bitmap, start < count ? start : 0, count, true, &bit);
    if (err == 0) {
        err = gd_add(fs, g, GD_FREE_BLOCKS, -1);
    }
    if (err == 0) {
        fs->free_blocks--;
        *out = first + bit;
    }
    return err;
}

int ext2_balloc(struct ext2_fs *fs, uint32_t goal, uint32_t *out)
{
    if (fs->free_blocks == 0) {
        return -FASTIX_ENOSPC;
    }
    if (!ext2_block_ok(fs, goal)) {
        goal = fs->first_data;
    }
    uint32_t g0 = (goal - fs->first_data) / fs->bpg;
    uint32_t start = (goal - fs->first_data) % fs->bpg;
    for (uint32_t i = 0; i < fs->groups; i++) {
        uint32_t g = (g0 + i) % fs->groups;
        int err = balloc_group(fs, g, i == 0 ? start : 0, out);
        if (err != -FASTIX_ENOSPC) {
            return err;
        }
    }
    return -FASTIX_ENOSPC;
}

int ext2_bfree(struct ext2_fs *fs, uint32_t block)
{
    if (!ext2_block_ok(fs, block)) {
        return -FASTIX_EUCLEAN;
    }
    ext2_bforget(fs, block); /* its old contents must never be written over the next owner */
    uint32_t g = (block - fs->first_data) / fs->bpg;
    struct ebuf b;
    uint8_t *gd = NULL;
    int err = ext2_gd_get(fs, g, &b, &gd);
    if (err != 0) {
        return err;
    }
    uint32_t bitmap = ld32(gd + GD_BLOCK_BITMAP);
    ext2_bput(&b);
    err = drop_bit(fs, bitmap, (block - fs->first_data) % fs->bpg);
    if (err == 0) {
        err = gd_add(fs, g, GD_FREE_BLOCKS, 1);
    }
    if (err == 0) {
        fs->free_blocks++;
    }
    return err;
}

static int ialloc_group(struct ext2_fs *fs, uint32_t g, bool dir, uint32_t *out)
{
    struct ebuf b;
    uint8_t *gd = NULL;
    int err = ext2_gd_get(fs, g, &b, &gd);
    if (err != 0) {
        return err;
    }
    uint32_t free = ld16(gd + GD_FREE_INODES);
    uint32_t bitmap = ld32(gd + GD_INODE_BITMAP);
    ext2_bput(&b);
    if (free == 0) {
        return -FASTIX_ENOSPC;
    }
    /* Group 0 starts with the reserved inodes (1 .. first_ino - 1). */
    uint32_t start = g == 0 ? fs->first_ino - 1u : 0u;
    if (start >= fs->ipg) {
        return -FASTIX_ENOSPC;
    }
    uint32_t bit = 0;
    err = take_bit(fs, bitmap, start, fs->ipg, false, &bit);
    if (err == 0) {
        err = gd_add(fs, g, GD_FREE_INODES, -1);
    }
    if (err == 0 && dir) {
        err = gd_add(fs, g, GD_USED_DIRS, 1);
    }
    if (err == 0) {
        fs->free_inodes--;
        *out = g * fs->ipg + bit + 1u;
    }
    return err;
}

int ext2_ialloc(struct ext2_fs *fs, uint32_t near_ino, bool dir, uint32_t *out)
{
    if (fs->free_inodes == 0) {
        return -FASTIX_ENOSPC;
    }
    uint32_t g0 = near_ino >= 1u && near_ino <= fs->inodes_count ? (near_ino - 1u) / fs->ipg : 0;
    for (uint32_t i = 0; i < fs->groups; i++) {
        int err = ialloc_group(fs, (g0 + i) % fs->groups, dir, out);
        if (err != -FASTIX_ENOSPC) {
            return err;
        }
    }
    return -FASTIX_ENOSPC;
}

int ext2_ifree(struct ext2_fs *fs, uint32_t ino, bool dir)
{
    if (ino < fs->first_ino || ino > fs->inodes_count) {
        return -FASTIX_EUCLEAN;
    }
    uint32_t g = (ino - 1u) / fs->ipg;
    struct ebuf b;
    uint8_t *gd = NULL;
    int err = ext2_gd_get(fs, g, &b, &gd);
    if (err != 0) {
        return err;
    }
    uint32_t bitmap = ld32(gd + GD_INODE_BITMAP);
    ext2_bput(&b);
    err = drop_bit(fs, bitmap, (ino - 1u) % fs->ipg);
    if (err == 0) {
        err = gd_add(fs, g, GD_FREE_INODES, 1);
    }
    if (err == 0 && dir) {
        err = gd_add(fs, g, GD_USED_DIRS, -1);
    }
    if (err == 0) {
        fs->free_inodes++;
    }
    return err;
}
