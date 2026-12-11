/* ext2_super.c - ext2 mount, sync and unmount, and the metadata block helpers (see ext2.h). */
#include <fastix/errno.h>
#include <libos/mem.h>
#include <libos/slab.h>

#include "ext2.h"

#define PAGE          FASTIX_PAGE_SIZE
#define SECTOR        FASTIX_BLK_SECTOR_SIZE
#define MNT_COUNT_MAX 0xFFFFu /* s_mnt_count is 16 bits: stop counting at the top */

static struct slab_cache fs_cache;
static struct slab_cache icache_nodes;
static const struct vnode_ops scratch_ops; /* no file operations: the frame is only a buffer */

void ext2_module_init(void)
{
    struct slab_provider pp = vfs_page_provider();
    slab_init(&fs_cache, "ext2_fs", sizeof(struct ext2_fs), pp);
    slab_init(&icache_nodes, "ext2_icache", radix_node_size(), pp);
}

void ext2_note_err(struct ext2_fs *fs, int err)
{
    if (err != 0 && fs->err == 0) {
        fs->err = err;
    }
}

/* ---- metadata blocks (through the block device's page cache) ---- */

bool ext2_block_ok(const struct ext2_fs *fs, uint32_t block)
{
    return block >= fs->first_data && block < fs->blocks_count;
}

static int bget_page(struct ext2_fs *fs, uint32_t block, bool fresh, struct ebuf *b)
{
    if (!ext2_block_ok(fs, block)) {
        return -FASTIX_EUCLEAN;
    }
    uint64_t off = (uint64_t)block << fs->log_bs;
    struct pc_page *pg = NULL;
    /* A whole-page block that is about to be zeroed need not be read first. */
    int err = pcache_get_page(fs->dev, off / PAGE, false, fresh && fs->bs == PAGE, &pg);
    if (err != 0) {
        return err;
    }
    pcache_pin(pg);
    *b = (struct ebuf){ .pg = pg, .p = pg->data + off % PAGE, .off = (uint32_t)(off % PAGE) };
    return 0;
}

int ext2_bget(struct ext2_fs *fs, uint32_t block, struct ebuf *b)
{
    return bget_page(fs, block, false, b);
}

int ext2_bnew(struct ext2_fs *fs, uint32_t block, struct ebuf *b)
{
    int err = bget_page(fs, block, true, b);
    if (err == 0) {
        memset(b->p, 0, fs->bs);
        ext2_bdirty(b, 0, fs->bs);
    }
    return err;
}

void ext2_bput(struct ebuf *b)
{
    pcache_unpin(b->pg);
}

void ext2_bdirty(struct ebuf *b, uint32_t off, uint32_t len)
{
    pcache_mark_dirty_range(b->pg, b->off + off, len);
}

void ext2_bforget(struct ext2_fs *fs, uint32_t block)
{
    uint64_t off = (uint64_t)block << fs->log_bs;
    struct pc_page *pg = pcache_lookup(fs->dev, off / PAGE);
    if (pg != NULL) {
        pcache_forget_range(pg, off % PAGE, fs->bs);
    }
}

/* Reads one pointer of an indirect block without allocating cache memory (writepage runs
 * while the cache may be evicting): the cached copy if there is one, which is always the
 * newest, else one sector straight from disk into the mount's scratch frame. */
int ext2_peek_ptr(struct ext2_fs *fs, uint32_t block, uint32_t slot, uint32_t *out)
{
    if (!ext2_block_ok(fs, block) || slot >= fs->ptrs) {
        return -FASTIX_EUCLEAN;
    }
    uint64_t off = ((uint64_t)block << fs->log_bs) + (uint64_t)slot * 4u;
    struct pc_page *pg = pcache_lookup(fs->dev, off / PAGE);
    if (pg != NULL) {
        *out = ld32(pg->data + off % PAGE);
        return 0;
    }
    struct pc_page *sp = fs->scratch_pg;
    int err = fs->io.xfer(fs->io.ctx, sp->pc_id, sp->data, 0, off / SECTOR, 1, false);
    if (err == 0) {
        *out = ld32(sp->data + off % SECTOR);
    }
    return err;
}

int ext2_flush_meta(struct ext2_fs *fs)
{
    int err = pcache_sync_mount(fs->dev->mnt);
    int ferr = fs->io.flush(fs->io.ctx);
    return err != 0 ? err : ferr;
}

/* ---- superblock ---- */

/* The superblock lives in the first page of the disk, at byte 1024. */
static int sb_get(struct ext2_fs *fs, struct pc_page **pg)
{
    int err = pcache_get_page(fs->dev, 0, false, false, pg);
    if (err == 0) {
        pcache_pin(*pg);
    }
    return err;
}

/* Copies the in-memory counts and `state` into the cached superblock. */
static int sb_write(struct ext2_fs *fs, uint32_t state, bool mounting)
{
    struct pc_page *pg = NULL;
    int err = sb_get(fs, &pg);
    if (err != 0) {
        return err;
    }
    uint8_t *sb = pg->data + EXT2_SUPER_OFF;
    struct fastix_timespec now;
    vfs_now(&now);
    st32(sb + SB_FREE_BLOCKS, fs->free_blocks);
    st32(sb + SB_FREE_INODES, fs->free_inodes);
    st16(sb + SB_STATE, state);
    st32(sb + SB_WTIME, (uint32_t)now.tv_sec);
    if (mounting) {
        st32(sb + SB_MTIME, (uint32_t)now.tv_sec);
        uint32_t n = ld16(sb + SB_MNT_COUNT);
        st16(sb + SB_MNT_COUNT, n < MNT_COUNT_MAX ? n + 1u : n);
    }
    if (ld32(sb + SB_REV) >= 1u) {
        st32(sb + SB_FEAT_RO, fs->ro_compat);
    }
    pcache_mark_dirty_range(pg, EXT2_SUPER_OFF, EXT2_SUPER_SIZE);
    pcache_unpin(pg);
    return 0;
}

/* Fills the geometry from superblock `sb`; -EINVAL if it is not an ext2 we can write. */
static int sb_parse(struct ext2_fs *fs, const uint8_t *sb)
{
    uint32_t log = ld32(sb + SB_LOG_BS) + EXT2_MIN_LOG_BS;
    if (ld16(sb + SB_MAGIC) != EXT2_MAGIC || log > EXT2_MAX_LOG_BS) {
        return -FASTIX_EINVAL;
    }
    uint32_t rev = ld32(sb + SB_REV);
    fs->log_bs = log;
    fs->bs = 1u << log;
    fs->spb = fs->bs / SECTOR;
    fs->ptrs = fs->bs / 4u;
    fs->blocks_count = ld32(sb + SB_BLOCKS_COUNT);
    fs->inodes_count = ld32(sb + SB_INODES_COUNT);
    fs->first_data = ld32(sb + SB_FIRST_DATA);
    fs->bpg = ld32(sb + SB_BPG);
    fs->ipg = ld32(sb + SB_IPG);
    fs->free_blocks = ld32(sb + SB_FREE_BLOCKS);
    fs->free_inodes = ld32(sb + SB_FREE_INODES);
    fs->inode_size = rev >= 1u ? ld16(sb + SB_INODE_SIZE) : EXT2_OLD_INODE_SZ;
    fs->first_ino = rev >= 1u ? ld32(sb + SB_FIRST_INO) : EXT2_GOOD_OLD_INO;
    fs->incompat = rev >= 1u ? ld32(sb + SB_FEAT_INCOMPAT) : 0u;
    fs->ro_compat = rev >= 1u ? ld32(sb + SB_FEAT_RO) : 0u;
    fs->was_clean = (ld16(sb + SB_STATE) & EXT2_STATE_VALID) != 0;
    if ((fs->incompat & ~EXT2_INCOMPAT_OK) != 0 || (fs->ro_compat & ~EXT2_RO_OK) != 0) {
        return -FASTIX_EINVAL; /* journal recovery, extents, checksums...: not ext2 */
    }
    return 0;
}

/* Checks that the geometry is self-consistent and fits on the disk. */
static int sb_check(struct ext2_fs *fs)
{
    uint32_t bits = fs->bs * 8u;
    if (fs->first_data != (fs->log_bs == EXT2_MIN_LOG_BS ? 1u : 0u) || fs->bpg == 0 ||
        fs->bpg > bits || fs->ipg == 0 || fs->ipg > bits || fs->blocks_count <= fs->first_data ||
        fs->inode_size < EXT2_OLD_INODE_SZ || fs->inode_size > fs->bs ||
        (fs->inode_size & (fs->inode_size - 1u)) != 0 || fs->first_ino <= EXT2_ROOT_INO) {
        return -FASTIX_EUCLEAN;
    }
    uint64_t groups = ((uint64_t)fs->blocks_count - fs->first_data + fs->bpg - 1u) / fs->bpg;
    fs->groups = (uint32_t)groups;
    fs->gdt_block = fs->first_data + 1u;
    uint64_t gdt_end = fs->gdt_block + (groups * EXT2_GD_SIZE + fs->bs - 1u) / fs->bs;
    if ((uint64_t)fs->ipg * groups != fs->inodes_count || fs->first_ino >= fs->inodes_count ||
        gdt_end > fs->blocks_count || fs->free_blocks > fs->blocks_count ||
        fs->free_inodes > fs->inodes_count ||
        (uint64_t)fs->blocks_count * fs->spb > fs->io.sectors) {
        return -FASTIX_EUCLEAN;
    }
    uint64_t p = fs->ptrs;
    uint64_t addressable = (EXT2_NDIR + p + p * p + p * p * p) << fs->log_bs;
    uint64_t by_iblocks = (uint64_t)UINT32_MAX * SECTOR / 2u; /* room for indirect blocks */
    fs->max_size = addressable < by_iblocks ? addressable : by_iblocks;
    return 0;
}

/* Checks every group descriptor's bitmaps and inode table lie inside the filesystem. */
static int gd_check(struct ext2_fs *fs)
{
    uint32_t itb = (uint32_t)(((uint64_t)fs->ipg * fs->inode_size + fs->bs - 1u) / fs->bs);
    for (uint32_t g = 0; g < fs->groups; g++) {
        struct ebuf b;
        uint8_t *gd = NULL;
        int err = ext2_gd_get(fs, g, &b, &gd);
        if (err != 0) {
            return err;
        }
        uint32_t it = ld32(gd + GD_INODE_TABLE);
        bool ok = ext2_block_ok(fs, ld32(gd + GD_BLOCK_BITMAP)) &&
                  ext2_block_ok(fs, ld32(gd + GD_INODE_BITMAP)) && ext2_block_ok(fs, it) &&
                  (uint64_t)it + itb <= fs->blocks_count;
        ext2_bput(&b);
        if (!ok) {
            return -FASTIX_EUCLEAN;
        }
    }
    return 0;
}

/* Reads and checks the superblock and group descriptors of fs->dev. */
static int load_super(struct ext2_fs *fs)
{
    if (fs->io.sectors * SECTOR < EXT2_SUPER_OFF + EXT2_SUPER_SIZE) {
        return -FASTIX_EINVAL;
    }
    struct pc_page *pg = NULL;
    int err = sb_get(fs, &pg);
    if (err != 0) {
        return err;
    }
    err = sb_parse(fs, pg->data + EXT2_SUPER_OFF);
    pcache_unpin(pg);
    if (err == 0) {
        err = sb_check(fs);
    }
    if (err == 0) {
        err = gd_check(fs);
    }
    return err;
}

/* ---- mount / sync / unmount ---- */

static int setup_scratch(struct ext2_fs *fs)
{
    fs->scratch.ops = &scratch_ops;
    pcache_vnode_init(&fs->scratch, true);
    int err = pcache_get_page(&fs->scratch, 0, false, true, &fs->scratch_pg);
    if (err == 0) {
        pcache_pin(fs->scratch_pg);
    }
    return err;
}

static void fs_release(struct ext2_fs *fs)
{
    if (fs->scratch_pg != NULL) {
        pcache_unpin(fs->scratch_pg);
    }
    if (fs->scratch.use_pcache) {
        pcache_drop_vnode(&fs->scratch);
    }
    radix_clear(&fs->icache);
    vnode_put(fs->dev);
    slab_free(&fs_cache, fs);
}

int ext2_mount(struct vnode *dev, const struct blk_io *io, struct vnode **root)
{
    struct ext2_fs *fs = slab_alloc(&fs_cache);
    if (fs == NULL) {
        return -FASTIX_ENOMEM;
    }
    memset(fs, 0, sizeof(*fs));
    vnode_get(dev);
    fs->dev = dev;
    fs->io = *io;
    radix_init(&fs->icache, &icache_nodes);
    int err = load_super(fs);
    if (err == 0) {
        err = setup_scratch(fs);
    }
    struct enode *r = NULL;
    if (err == 0) {
        err = ext2_iget(fs, EXT2_ROOT_INO, NULL, &r);
    }
    if (err == 0 && !vnode_is_dir(&r->v)) {
        err = -FASTIX_EUCLEAN;
    }
    if (err == 0) {
        err = sb_write(fs, 0, true); /* "in use" until a clean unmount */
    }
    if (err == 0) {
        err = ext2_flush_meta(fs);
    }
    if (err != 0) {
        if (r != NULL) {
            r->v.refs = 0;
            ext2_free_node(&r->v);
        }
        fs_release(fs);
        return err;
    }
    *root = &r->v;
    return 0;
}

/* Copies every in-memory inode and the superblock into the cache. */
static int write_all(struct ext2_fs *fs, uint32_t state)
{
    int first = 0;
    uint64_t idx = 0, cur = 0;
    struct enode *e;
    while ((e = radix_next(&fs->icache, cur, &idx)) != NULL) {
        int err = ext2_iwrite(e);
        first = first != 0 ? first : err;
        cur = idx + 1u;
    }
    int err = sb_write(fs, state, false);
    return first != 0 ? first : err;
}

int ext2_sync_fs(struct vnode *root)
{
    struct ext2_fs *fs = E(root)->fs;
    int err = pcache_sync_mount(root->mnt); /* file data first */
    int werr = write_all(fs, 0);
    int ferr = ext2_flush_meta(fs);
    err = err != 0 ? err : werr != 0 ? werr : ferr;
    if (err == 0 && fs->err != 0) {
        err = fs->err; /* report a background write-back failure once */
    }
    fs->err = 0;
    return err;
}

int ext2_statfs(struct vnode *root, struct fastix_statfs *out)
{
    const struct ext2_fs *fs = E(root)->fs;
    out->f_type = FASTIX_EXT2_SUPER_MAGIC;
    out->f_bsize = fs->bs;
    out->f_blocks = fs->blocks_count;
    out->f_bfree = fs->free_blocks;
    out->f_bavail = fs->free_blocks;
    out->f_files = fs->inodes_count;
    out->f_ffree = fs->free_inodes;
    out->f_namelen = FASTIX_NAME_MAX;
    out->f_frsize = fs->bs;
    return 0;
}

void ext2_destroy(struct vnode *root)
{
    struct ext2_fs *fs = E(root)->fs;
    root->refs = 0;
    ext2_free_node(root); /* the last in-memory inode: writes it to the cache */
    uint32_t state = fs->was_clean && fs->err == 0 ? EXT2_STATE_VALID : 0u;
    ext2_note_err(fs, write_all(fs, state));
    ext2_note_err(fs, ext2_flush_meta(fs));
    fs_release(fs);
}
