/* ext2_file.c - ext2 regular-file data (page cache + direct DMA) and symlinks (see ext2.h). */
#include <fastix/errno.h>
#include <libos/mem.h>

#include "ext2.h"

#define PAGE   FASTIX_PAGE_SIZE
#define SECTOR FASTIX_BLK_SECTOR_SIZE

/* Number of file blocks that hold bytes below the file size. */
static uint64_t eof_blocks(const struct enode *e)
{
    return ((uint64_t)e->v.size + e->fs->bs - 1u) >> e->fs->log_bs;
}

int64_t ext2_read(struct vnode *v, uint64_t off, void *buf, size_t len)
{
    if (!vnode_is_reg(v)) {
        return -FASTIX_EINVAL;
    }
    return pcache_read(v, off, buf, len);
}

int ext2_readpage(struct vnode *v, uint64_t page_idx, uint32_t pc_id, void *buf)
{
    struct enode *e = E(v);
    struct ext2_fs *fs = e->fs;
    uint32_t per_page = PAGE >> fs->log_bs;
    uint64_t eof = eof_blocks(e);
    for (uint32_t i = 0; i < per_page; i++) {
        uint64_t fb = page_idx * per_page + i;
        uint8_t *dst = (uint8_t *)buf + i * fs->bs;
        uint32_t pb = 0;
        int err = fb < eof ? ext2_bmap(e, fb, BMAP_LOOKUP, &pb) : 0;
        if (err == 0 && pb != 0) {
            err = fs->io.xfer(fs->io.ctx, pc_id, buf, i * fs->bs, (uint64_t)pb * fs->spb, fs->spb,
                              false);
        } else if (err == 0) {
            memset(dst, 0, fs->bs); /* a hole, or past the end */
        }
        if (err != 0) {
            return err;
        }
    }
    return 0;
}

/* Writes the sectors of block `i` of the page that are set in `want` to disk block pb. */
static int write_block_sects(struct ext2_fs *fs, uint32_t pc_id, const void *buf, uint32_t i,
                             uint32_t pb, uint32_t want)
{
    uint32_t first = i * fs->spb;
    for (uint32_t s = first; s < first + fs->spb;) {
        if (!(want & (1u << s))) {
            s++;
            continue;
        }
        uint32_t t = s;
        while (t < first + fs->spb && (want & (1u << t))) {
            t++;
        }
        uint64_t sector = (uint64_t)pb * fs->spb + (s - first);
        int err = fs->io.xfer(fs->io.ctx, pc_id, (uint8_t *)(uintptr_t)buf, s * SECTOR, sector,
                              t - s, true);
        if (err != 0) {
            return err;
        }
        s = t;
    }
    return 0;
}

/* Called while the cache may be evicting: maps blocks with BMAP_PEEK (no allocation) and
 * skips holes and blocks past the end (their bytes are not part of the file). */
int ext2_writepage(struct vnode *v, uint64_t page_idx, uint32_t pc_id, const void *buf,
                   uint8_t sects)
{
    struct enode *e = E(v);
    struct ext2_fs *fs = e->fs;
    uint32_t per_page = PAGE >> fs->log_bs;
    uint32_t block_mask = (1u << fs->spb) - 1u;
    uint64_t eof = eof_blocks(e);
    for (uint32_t i = 0; i < per_page; i++) {
        uint64_t fb = page_idx * per_page + i;
        uint32_t want = sects & (block_mask << (i * fs->spb));
        if (fb >= eof || want == 0) {
            continue;
        }
        uint32_t pb = 0;
        int err = ext2_bmap(e, fb, BMAP_PEEK, &pb);
        if (err == 0 && pb != 0) {
            err = write_block_sects(fs, pc_id, buf, i, pb, want);
        }
        if (err != 0) {
            return err;
        }
    }
    return 0;
}

int ext2_page_mkwrite(struct vnode *v, uint64_t page_idx)
{
    struct enode *e = E(v);
    uint32_t per_page = PAGE >> e->fs->log_bs;
    uint64_t eof = eof_blocks(e);
    for (uint32_t i = 0; i < per_page; i++) {
        uint64_t fb = page_idx * per_page + i;
        uint32_t pb = 0;
        int err = fb < eof ? ext2_bmap(e, fb, BMAP_CREATE, &pb) : 0;
        if (err != 0) {
            return err;
        }
    }
    return 0;
}

/* Zeroes the cached bytes from `size` to the end of its page, so bytes a shared mapping
 * wrote past the old end never show up inside the file when it grows. */
static int zero_tail(struct enode *e, uint64_t size)
{
    size_t in = (size_t)(size % PAGE);
    if (in == 0) {
        return 0;
    }
    struct pc_page *pg = NULL;
    int err = pcache_get_page(&e->v, size / PAGE, false, false, &pg);
    if (err == 0) {
        memset(pg->data + in, 0, PAGE - in);
        pcache_mark_dirty_range(pg, in, PAGE - in);
    }
    return err;
}

/* Writes up to the end of the page at `pos`, allocating blocks one by one, so a full disk
 * gives a short write. The page stays pinned (not evictable) until the size covers what was
 * written: write-back skips blocks past the end. Returns bytes written or -errno. */
static int64_t write_page(struct enode *e, uint64_t pos, const uint8_t *src, size_t n)
{
    struct ext2_fs *fs = e->fs;
    struct pc_page *pg = NULL;
    int err = pcache_get_page(&e->v, pos / PAGE, false, false, &pg);
    if (err != 0) {
        return err;
    }
    pcache_pin(pg);
    size_t done = 0;
    while (done < n) {
        uint64_t p = pos + done;
        size_t in_blk = (size_t)(p & (fs->bs - 1u));
        size_t m = fs->bs - in_blk < n - done ? fs->bs - in_blk : n - done;
        uint32_t pb = 0;
        err = ext2_bmap(e, p >> fs->log_bs, BMAP_CREATE, &pb);
        if (err != 0) {
            break;
        }
        size_t at = (size_t)(p % PAGE);
        memcpy(pg->data + at, src + done, m);
        pcache_mark_dirty_range(pg, at - in_blk, fs->bs); /* the whole block: new ones too */
        done += m;
        if (p + m > (uint64_t)e->v.size) {
            e->v.size = (int64_t)(p + m);
        }
    }
    pcache_unpin(pg);
    return done > 0 ? (int64_t)done : err;
}

int64_t ext2_write(struct vnode *v, uint64_t off, const void *buf, size_t len)
{
    struct enode *e = E(v);
    if (!vnode_is_reg(v)) {
        return -FASTIX_EINVAL;
    }
    if (off > e->fs->max_size || len > e->fs->max_size - off) {
        return -FASTIX_EFBIG;
    }
    if (off > (uint64_t)v->size) {
        int err = zero_tail(e, (uint64_t)v->size);
        if (err != 0) {
            return err;
        }
    }
    const uint8_t *src = buf;
    size_t done = 0;
    int64_t last = 0;
    while (done < len) {
        uint64_t pos = off + done;
        size_t room = PAGE - (size_t)(pos % PAGE);
        size_t n = room < len - done ? room : len - done;
        last = write_page(e, pos, src + done, n);
        if (last <= 0) {
            break;
        }
        done += (size_t)last;
        if ((size_t)last < n) {
            break;
        }
    }
    if (done > 0) {
        ext2_touch(v, true);
        return (int64_t)done;
    }
    return len == 0 ? 0 : last;
}

int ext2_truncate(struct vnode *v, uint64_t size)
{
    struct enode *e = E(v);
    if (!vnode_is_reg(v)) {
        return -FASTIX_EINVAL;
    }
    if (size > e->fs->max_size) {
        return -FASTIX_EFBIG;
    }
    uint64_t old = (uint64_t)v->size;
    int err = 0;
    if (size > old) {
        err = zero_tail(e, old);
        if (err == 0) {
            v->size = (int64_t)size;
        }
    } else if (size < old) {
        pcache_truncate(v, size);
        v->size = (int64_t)size;
        err = ext2_free_blocks(e, eof_blocks(e));
    }
    ext2_touch(v, true);
    return err;
}

int ext2_readlink(struct vnode *v, char *buf, size_t cap, size_t *len)
{
    struct enode *e = E(v);
    size_t n = (size_t)v->size < cap ? (size_t)v->size : cap;
    if (!ext2_has_blocks(e)) {
        uint8_t raw[EXT2_FAST_LINK_MAX];
        for (uint32_t i = 0; i < EXT2_NBLOCKS; i++) {
            st32(raw + 4u * i, e->block[i]);
        }
        memcpy(buf, raw, n);
        *len = n;
        return 0;
    }
    uint32_t pb = 0;
    int err = ext2_bmap(e, 0, BMAP_LOOKUP, &pb);
    struct ebuf b;
    if (err == 0) {
        err = pb != 0 ? ext2_bget(e->fs, pb, &b) : -FASTIX_EUCLEAN;
    }
    if (err == 0) {
        memcpy(buf, b.p, n);
        ext2_bput(&b);
        *len = n;
    }
    return err;
}

/* Stores the target of new symlink `e`: in the inode when short, else in one block. */
int ext2_set_link(struct enode *e, const char *target, size_t tlen)
{
    struct ext2_fs *fs = e->fs;
    if (tlen == 0 || tlen >= fs->bs) {
        return -FASTIX_ENAMETOOLONG;
    }
    e->v.size = (int64_t)tlen;
    if (tlen < EXT2_FAST_LINK_MAX) {
        uint8_t raw[EXT2_FAST_LINK_MAX] = { 0 };
        memcpy(raw, target, tlen);
        for (uint32_t i = 0; i < EXT2_NBLOCKS; i++) {
            e->block[i] = ld32(raw + 4u * i);
        }
        return 0;
    }
    uint32_t pb = 0;
    int err = ext2_bmap(e, 0, BMAP_CREATE, &pb);
    struct ebuf b;
    if (err == 0) {
        err = ext2_bnew(fs, pb, &b);
    }
    if (err == 0) {
        memcpy(b.p, target, tlen);
        ext2_bput(&b);
    }
    return err;
}

/* fsync: the file's pages were written by the caller; now its inode and all metadata. */
int ext2_sync(struct vnode *v)
{
    struct enode *e = E(v);
    int err = ext2_iwrite(e);
    int ferr = ext2_flush_meta(e->fs);
    return err != 0 ? err : ferr;
}
