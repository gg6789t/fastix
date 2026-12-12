/* ext2_inode.c - ext2 inodes: loading and storing them, block maps and freeing (see ext2.h). */
#include <fastix/errno.h>
#include <libos/mem.h>
#include <libos/slab.h>

#include "ext2.h"

#define SECTOR        FASTIX_BLK_SECTOR_SIZE
#define LOW16         0xFFFFu
#define LARGE_FILE_AT 0x80000000ull /* files this big need the LARGE_FILE feature flag */
#define MAX_DEPTH     4u            /* inode slot + up to three indirect levels */

static struct slab_cache node_cache;
static bool node_cache_ready;
static uint64_t live_nodes;

uint64_t ext2_live_nodes(void)
{
    return live_nodes;
}

static struct slab_cache *nodes(void)
{
    if (!node_cache_ready) {
        slab_init(&node_cache, "ext2_node", sizeof(struct enode), vfs_page_provider());
        node_cache_ready = true;
    }
    return &node_cache;
}

void ext2_touch(struct vnode *v, bool mtime)
{
    vfs_now(&v->ctime);
    if (mtime) {
        v->mtime = v->ctime;
    }
}

bool ext2_has_blocks(const struct enode *e)
{
    uint32_t fmt = e->v.mode & FASTIX_S_IFMT;
    if (fmt == FASTIX_S_IFREG || fmt == FASTIX_S_IFDIR) {
        return true;
    }
    uint32_t acl = e->file_acl != 0 ? e->fs->spb : 0u;
    return fmt == FASTIX_S_IFLNK && e->iblocks != acl; /* a fast symlink has no data block */
}

/* Finds inode `ino` in the inode table: *p points at it inside the pinned block *b. */
static int inode_loc(struct ext2_fs *fs, uint32_t ino, struct ebuf *b, uint8_t **p)
{
    if (ino == 0 || ino > fs->inodes_count) {
        return -FASTIX_EUCLEAN;
    }
    uint32_t g = (ino - 1u) / fs->ipg;
    uint64_t off = (uint64_t)((ino - 1u) % fs->ipg) * fs->inode_size;
    struct ebuf gb;
    uint8_t *gd = NULL;
    int err = ext2_gd_get(fs, g, &gb, &gd);
    if (err != 0) {
        return err;
    }
    uint32_t table = ld32(gd + GD_INODE_TABLE);
    ext2_bput(&gb);
    err = ext2_bget(fs, table + (uint32_t)(off >> fs->log_bs), b);
    if (err == 0) {
        *p = b->p + (off & (fs->bs - 1u));
    }
    return err;
}

static bool type_ok(uint32_t fmt)
{
    return fmt == FASTIX_S_IFREG || fmt == FASTIX_S_IFDIR || fmt == FASTIX_S_IFLNK ||
           fmt == FASTIX_S_IFCHR || fmt == FASTIX_S_IFBLK || fmt == FASTIX_S_IFIFO ||
           fmt == EXT2_S_IFSOCK;
}

/* Checks the sizes of a loaded inode so later code can trust them. */
static int inode_check(const struct enode *e)
{
    const struct ext2_fs *fs = e->fs;
    uint64_t size = (uint64_t)e->v.size;
    if (size > fs->max_size || (e->file_acl != 0 && !ext2_block_ok(fs, e->file_acl))) {
        return -FASTIX_EUCLEAN;
    }
    if (vnode_is_dir(&e->v) && (size == 0 || size % fs->bs != 0)) {
        return -FASTIX_EUCLEAN;
    }
    if (vnode_is_lnk(&e->v)) {
        size_t max = ext2_has_blocks(e) ? fs->bs : EXT2_FAST_LINK_MAX;
        if (size == 0 || size >= max) {
            return -FASTIX_EUCLEAN;
        }
    }
    return 0;
}

static int inode_decode(struct enode *e, uint32_t ino, const uint8_t *p)
{
    struct vnode *v = &e->v;
    v->ino = ino;
    v->mode = ld16(p + I_MODE);
    v->nlink = ld16(p + I_LINKS);
    if (!type_ok(v->mode & FASTIX_S_IFMT) || v->nlink == 0) {
        return -FASTIX_EUCLEAN; /* a name points at a free inode */
    }
    v->uid = ld16(p + I_UID) | ((uint32_t)ld16(p + I_UID_HIGH) << 16);
    v->gid = ld16(p + I_GID) | ((uint32_t)ld16(p + I_GID_HIGH) << 16);
    uint64_t size = ld32(p + I_SIZE);
    if (vnode_is_reg(v)) {
        size |= (uint64_t)ld32(p + I_SIZE_HIGH) << 32;
    }
    v->size = (int64_t)(size <= INT64_MAX ? size : INT64_MAX);
    v->atime = (struct fastix_timespec){ .tv_sec = ld32(p + I_ATIME) };
    v->mtime = (struct fastix_timespec){ .tv_sec = ld32(p + I_MTIME) };
    v->ctime = (struct fastix_timespec){ .tv_sec = ld32(p + I_CTIME) };
    for (uint32_t i = 0; i < EXT2_NBLOCKS; i++) {
        e->block[i] = ld32(p + I_BLOCK + 4u * i);
    }
    if (vnode_is_chr(v) || vnode_is_blk(v)) {
        uint32_t d = e->block[0] != 0 ? e->block[0] : e->block[1];
        uint32_t maj = e->block[0] != 0 ? (d >> 8) & 0xFFu : (d >> 8) & 0xFFFu;
        uint32_t min = e->block[0] != 0 ? (d & 0xFFu) : ((d & 0xFFu) | ((d >> 12) & ~0xFFu));
        v->rdev = fastix_makedev(maj, min);
    }
    e->iblocks = ld32(p + I_BLOCKS);
    e->flags = ld32(p + I_FLAGS);
    e->file_acl = ld32(p + I_FILE_ACL);
    return inode_check(e);
}

/* Puts a new in-memory inode into the inode cache with one reference. */
static int node_publish(struct enode *e, struct mount *mnt)
{
    struct vnode *v = &e->v;
    v->ops = &ext2_ops;
    v->transient = true; /* freed (and written back) when the last reference goes */
    if (vnode_is_reg(v)) {
        pcache_vnode_init(v, false);
    }
    int err = radix_set(&e->fs->icache, v->ino, e, NULL);
    if (err != 0) {
        return err;
    }
    v->refs = 1;
    v->mnt = mnt;
    if (mnt != NULL) {
        mnt->refs++;
    }
    live_nodes++;
    return 0;
}

int ext2_iget(struct ext2_fs *fs, uint32_t ino, struct mount *mnt, struct enode **out)
{
    if (ino < EXT2_ROOT_INO || ino > fs->inodes_count ||
        (ino < fs->first_ino && ino != EXT2_ROOT_INO)) {
        return -FASTIX_EUCLEAN;
    }
    struct enode *e = radix_get(&fs->icache, ino);
    if (e != NULL) {
        vnode_get(&e->v);
        *out = e;
        return 0;
    }
    e = slab_alloc(nodes());
    if (e == NULL) {
        return -FASTIX_ENOMEM;
    }
    memset(e, 0, sizeof(*e));
    e->fs = fs;
    struct ebuf b;
    uint8_t *p = NULL;
    int err = inode_loc(fs, ino, &b, &p);
    if (err == 0) {
        err = inode_decode(e, ino, p);
        ext2_bput(&b);
    }
    if (err == 0) {
        err = node_publish(e, mnt);
    }
    if (err != 0) {
        slab_free(&node_cache, e);
        return err;
    }
    *out = e;
    return 0;
}

/* Zeroes inode `ino` on disk and gives it a new generation number. */
static int inode_clear(struct ext2_fs *fs, uint32_t ino)
{
    struct ebuf b;
    uint8_t *p = NULL;
    int err = inode_loc(fs, ino, &b, &p);
    if (err == 0) {
        memset(p, 0, fs->inode_size);
        st32(p + I_GENERATION, fs->generation++);
        ext2_bdirty(&b, (uint32_t)(p - b.p), fs->inode_size);
        ext2_bput(&b);
    }
    return err;
}

int ext2_inew(struct enode *dir, uint32_t mode, uint32_t uid, uint32_t gid, struct enode **out)
{
    struct ext2_fs *fs = dir->fs;
    bool is_dir = (mode & FASTIX_S_IFMT) == FASTIX_S_IFDIR;
    uint32_t ino = 0;
    int err = ext2_ialloc(fs, dir->v.ino, is_dir, &ino);
    if (err != 0) {
        return err;
    }
    struct enode *e = slab_alloc(nodes());
    err = e == NULL ? -FASTIX_ENOSPC : inode_clear(fs, ino);
    if (err == 0) {
        *e = (struct enode){ .fs = fs, .goal = fs->first_data + (ino - 1u) / fs->ipg * fs->bpg };
        e->v = (struct vnode){ .ino = ino, .mode = mode, .uid = uid, .gid = gid };
        e->v.nlink = is_dir ? 2u : 1u;
        ext2_touch(&e->v, true);
        e->v.atime = e->v.ctime;
        err = node_publish(e, dir->v.mnt);
    }
    if (err != 0) {
        if (e != NULL) {
            slab_free(&node_cache, e);
        }
        ext2_note_err(fs, ext2_ifree(fs, ino, is_dir));
        return err;
    }
    *out = e;
    return 0;
}

/* Builds the first 128 bytes of the on-disk inode from `e` into `n` (other bytes kept). */
static void inode_encode(struct enode *e, uint8_t *n)
{
    struct vnode *v = &e->v;
    uint64_t size = (uint64_t)v->size;
    st16(n + I_MODE, v->mode);
    st16(n + I_UID, v->uid & LOW16);
    st16(n + I_UID_HIGH, v->uid >> 16);
    st16(n + I_GID, v->gid & LOW16);
    st16(n + I_GID_HIGH, v->gid >> 16);
    st32(n + I_SIZE, (uint32_t)size);
    if (vnode_is_reg(v)) {
        st32(n + I_SIZE_HIGH, (uint32_t)(size >> 32));
    }
    st32(n + I_ATIME, (uint32_t)v->atime.tv_sec);
    st32(n + I_MTIME, (uint32_t)v->mtime.tv_sec);
    st32(n + I_CTIME, (uint32_t)v->ctime.tv_sec);
    st32(n + I_DTIME, v->nlink == 0 ? (uint32_t)v->ctime.tv_sec : 0u);
    st16(n + I_LINKS, v->nlink);
    st32(n + I_BLOCKS, e->iblocks);
    st32(n + I_FLAGS, e->flags);
    if (vnode_is_chr(v) || vnode_is_blk(v)) {
        uint32_t maj = fastix_major(v->rdev), min = fastix_minor(v->rdev);
        if (maj < 256u && min < 256u) {
            e->block[0] = (maj << 8) | min;
            e->block[1] = 0;
        } else {
            e->block[0] = 0;
            e->block[1] = (min & 0xFFu) | ((maj & 0xFFFu) << 8) | ((min & ~0xFFu) << 12);
        }
    }
    for (uint32_t i = 0; i < EXT2_NBLOCKS; i++) {
        st32(n + I_BLOCK + 4u * i, e->block[i]);
    }
    st32(n + I_FILE_ACL, e->file_acl);
}

int ext2_iwrite(struct enode *e)
{
    struct ext2_fs *fs = e->fs;
    if ((uint64_t)e->v.size >= LARGE_FILE_AT) {
        fs->ro_compat |= EXT2_RO_LARGE_FILE; /* written with the superblock */
    }
    struct ebuf b;
    uint8_t *p = NULL;
    int err = inode_loc(fs, (uint32_t)e->v.ino, &b, &p);
    if (err != 0) {
        return err;
    }
    uint8_t n[EXT2_OLD_INODE_SZ];
    memcpy(n, p, sizeof(n));
    inode_encode(e, n);
    if (memcmp(n, p, sizeof(n)) != 0) { /* clean pages stay clean */
        memcpy(p, n, sizeof(n));
        ext2_bdirty(&b, (uint32_t)(p - b.p), sizeof(n));
    }
    ext2_bput(&b);
    return 0;
}

/* ---- block maps ---- */

/* Path from the inode to file block fb: off[0] is the i_block slot, then one slot per
 * indirect level. Returns the number of steps (1..4) or -EFBIG. */
static int bmap_path(const struct ext2_fs *fs, uint64_t fb, uint32_t off[MAX_DEPTH])
{
    uint64_t p = fs->ptrs;
    if (fb < EXT2_NDIR) {
        off[0] = (uint32_t)fb;
        return 1;
    }
    fb -= EXT2_NDIR;
    if (fb < p) {
        off[0] = EXT2_IND;
        off[1] = (uint32_t)fb;
        return 2;
    }
    fb -= p;
    if (fb < p * p) {
        off[0] = EXT2_DIND;
        off[1] = (uint32_t)(fb / p);
        off[2] = (uint32_t)(fb % p);
        return 3;
    }
    fb -= p * p;
    if (fb < p * p * p) {
        off[0] = EXT2_TIND;
        off[1] = (uint32_t)(fb / (p * p));
        off[2] = (uint32_t)(fb / p % p);
        off[3] = (uint32_t)(fb % p);
        return 4;
    }
    return -FASTIX_EFBIG;
}

/* Allocates a block for `e` near its goal; indirect blocks are zeroed before anyone can
 * reach them, so a concurrent write-back never follows garbage pointers. */
static int new_block(struct enode *e, bool zero, uint32_t *out)
{
    struct ext2_fs *fs = e->fs;
    if (e->iblocks > UINT32_MAX - fs->spb) {
        return -FASTIX_EFBIG;
    }
    uint32_t b = 0;
    int err = ext2_balloc(fs, e->goal, &b);
    if (err != 0) {
        return err;
    }
    if (zero) {
        struct ebuf buf;
        err = ext2_bnew(fs, b, &buf);
        if (err != 0) {
            ext2_note_err(fs, ext2_bfree(fs, b));
            return err;
        }
        ext2_bput(&buf);
    }
    e->iblocks += fs->spb;
    e->goal = b + 1u;
    *out = b;
    return 0;
}

/* One step down: pointer `slot` of indirect block `ind` (allocating it for BMAP_CREATE). */
static int bmap_step(struct enode *e, uint32_t ind, uint32_t slot, enum bmap_mode mode,
                     bool child_is_ind, uint32_t *out)
{
    struct ext2_fs *fs = e->fs;
    if (mode == BMAP_PEEK) {
        return ext2_peek_ptr(fs, ind, slot, out);
    }
    struct ebuf b;
    int err = ext2_bget(fs, ind, &b);
    if (err != 0) {
        return err;
    }
    uint32_t v = ld32(b.p + 4u * slot);
    if (v == 0 && mode == BMAP_CREATE) {
        err = new_block(e, child_is_ind, &v);
        if (err == 0) {
            st32(b.p + 4u * slot, v);
            ext2_bdirty(&b, 4u * slot, 4u);
        }
    }
    ext2_bput(&b);
    *out = v;
    return err;
}

int ext2_bmap(struct enode *e, uint64_t fb, enum bmap_mode mode, uint32_t *pb)
{
    uint32_t off[MAX_DEPTH];
    int depth = bmap_path(e->fs, fb, off);
    if (depth < 0) {
        return depth;
    }
    uint32_t cur = e->block[off[0]];
    int err = 0;
    if (cur == 0 && mode == BMAP_CREATE) {
        err = new_block(e, depth > 1, &cur);
        if (err != 0) {
            return err;
        }
        e->block[off[0]] = cur;
    }
    for (int i = 1; i < depth && cur != 0 && err == 0; i++) {
        if (!ext2_block_ok(e->fs, cur)) {
            return -FASTIX_EUCLEAN;
        }
        err = bmap_step(e, cur, off[i], mode, i + 1 < depth, &cur);
    }
    if (err == 0 && cur != 0 && !ext2_block_ok(e->fs, cur)) {
        err = -FASTIX_EUCLEAN;
    }
    *pb = err == 0 ? cur : 0u;
    return err;
}

/* ---- freeing blocks ---- */

static int free_one(struct enode *e, uint32_t b)
{
    e->iblocks = e->iblocks >= e->fs->spb ? e->iblocks - e->fs->spb : 0u;
    return ext2_bfree(e->fs, b);
}

/* Frees the file blocks >= keep under indirect block `b` (level 1..3, mapping file blocks
 * from `first`). *empty says whether `b` no longer points anywhere. Recursion is bounded by
 * the level (at most 3 deep), never by the disk contents. */
static int trunc_ind(struct enode *e, uint32_t b, uint32_t level, uint64_t first, uint64_t keep,
                     bool *empty)
{
    struct ext2_fs *fs = e->fs;
    struct ebuf buf;
    int err = ext2_bget(fs, b, &buf);
    if (err != 0) {
        return err;
    }
    uint64_t span = 1;
    for (uint32_t l = 1; l < level; l++) {
        span *= fs->ptrs;
    }
    bool any = false;
    for (uint32_t i = 0; i < fs->ptrs && err == 0; i++) {
        uint32_t c = ld32(buf.p + 4u * i);
        uint64_t cf = first + i * span;
        if (c == 0 || cf + span <= keep) {
            any = any || c != 0;
            continue;
        }
        bool drop = cf >= keep;
        if (level > 1) {
            err = ext2_block_ok(fs, c) ? trunc_ind(e, c, level - 1u, cf, keep, &drop)
                                       : -FASTIX_EUCLEAN;
        }
        if (err == 0 && drop) {
            st32(buf.p + 4u * i, 0);
            ext2_bdirty(&buf, 4u * i, 4u);
            err = free_one(e, c);
        }
        any = any || !drop;
    }
    ext2_bput(&buf);
    *empty = !any;
    return err;
}

int ext2_free_blocks(struct enode *e, uint64_t keep)
{
    int err = 0;
    for (uint32_t i = 0; i < EXT2_NDIR && err == 0; i++) {
        if (i >= keep && e->block[i] != 0) {
            err = free_one(e, e->block[i]);
            e->block[i] = 0;
        }
    }
    uint64_t first = EXT2_NDIR, span = e->fs->ptrs;
    for (uint32_t level = 1; level <= 3 && err == 0; level++) {
        uint32_t slot = EXT2_IND + level - 1u;
        uint32_t b = e->block[slot];
        if (b != 0 && first + span > keep) {
            bool empty = false;
            err = ext2_block_ok(e->fs, b) ? trunc_ind(e, b, level, first, keep, &empty)
                                          : -FASTIX_EUCLEAN;
            if (err == 0 && empty) {
                err = free_one(e, b);
                e->block[slot] = 0;
            }
        }
        first += span;
        span *= e->fs->ptrs;
    }
    return err;
}

/* Drops this inode's use of its extended-attribute block (shared blocks are counted). */
static int drop_xattr(struct enode *e)
{
    struct ext2_fs *fs = e->fs;
    uint32_t blk = e->file_acl;
    if (blk == 0) {
        return 0;
    }
    e->file_acl = 0;
    struct ebuf b;
    int err = ext2_bget(fs, blk, &b);
    if (err != 0) {
        return err;
    }
    uint32_t refs = ld32(b.p + XATTR_REFCOUNT);
    bool ok = ld32(b.p) == XATTR_MAGIC && refs > 0;
    if (ok && refs > 1u) {
        st32(b.p + XATTR_REFCOUNT, refs - 1u);
        ext2_bdirty(&b, XATTR_REFCOUNT, 4u);
    }
    ext2_bput(&b);
    e->iblocks = e->iblocks >= fs->spb ? e->iblocks - fs->spb : 0u;
    if (!ok) {
        return -FASTIX_EUCLEAN;
    }
    return refs == 1u ? ext2_bfree(fs, blk) : 0;
}

/* Last name and last reference gone: frees the data, the inode and its number. */
static int delete_inode(struct enode *e)
{
    struct vnode *v = &e->v;
    if (v->use_pcache) {
        pcache_drop_vnode(v); /* unwritten data of a deleted file is not needed */
    }
    int err = ext2_has_blocks(e) ? ext2_free_blocks(e, 0) : 0;
    int xerr = drop_xattr(e);
    v->size = 0;
    ext2_touch(v, false);
    int ierr = ext2_iwrite(e);
    int ferr = ext2_ifree(e->fs, (uint32_t)v->ino, vnode_is_dir(v));
    return err != 0 ? err : xerr != 0 ? xerr : ierr != 0 ? ierr : ferr;
}

void ext2_free_node(struct vnode *v)
{
    struct enode *e = E(v);
    struct ext2_fs *fs = e->fs;
    if (v->nlink == 0) {
        ext2_note_err(fs, delete_inode(e));
    } else {
        if (v->use_pcache) {
            ext2_note_err(fs, pcache_writeback(v));
        }
        ext2_note_err(fs, ext2_iwrite(e));
    }
    if (v->use_pcache) {
        pcache_drop_vnode(v);
    }
    (void)radix_del(&fs->icache, v->ino);
    slab_free(&node_cache, e);
    live_nodes--;
}

static int ext2_setattr(struct vnode *v)
{
    return ext2_iwrite(E(v));
}

const struct vnode_ops ext2_ops = {
    .lookup = ext2_lookup,
    .create = ext2_create,
    .link = ext2_link,
    .unlink = ext2_unlink,
    .rename = ext2_rename,
    .parent = ext2_parent,
    .dir_name = ext2_dir_name,
    .dir_empty = ext2_dir_empty,
    .read = ext2_read,
    .write = ext2_write,
    .truncate = ext2_truncate,
    .readlink = ext2_readlink,
    .readdir = ext2_readdir,
    .readpage = ext2_readpage,
    .writepage = ext2_writepage,
    .sync = ext2_sync,
    .page_mkwrite = ext2_page_mkwrite,
    .sync_fs = ext2_sync_fs,
    .setattr = ext2_setattr,
    .statfs = ext2_statfs,
    .free = ext2_free_node,
    .destroy = ext2_destroy,
};
