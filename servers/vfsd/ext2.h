/*
 * ext2.h - ext2 disk filesystem for vfsd (docs/adr/0006-ext2.md).
 *
 * Regular-file data lives in each file's own page-cache pages and moves to and from the disk
 * by direct DMA (blkio.h). Everything else (superblock, group descriptors, bitmaps, inode
 * table, indirect blocks, directories, long symlinks) is read and changed through the block
 * device's page cache, which writes back only the 512-byte sectors that changed. Host-testable:
 * no seL4.
 */
#ifndef VFSD_EXT2_H
#define VFSD_EXT2_H

#include <stdbool.h>
#include <stdint.h>

#include <libos/compiler.h>
#include <libos/radix.h>

#include "blkio.h"
#include "ext2_fmt.h"
#include "pcache.h"
#include "vnode.h"

void ext2_module_init(void);

/* Mounts the ext2 filesystem on block device `dev` (metadata through its page cache, file data
 * moved with `io`). Takes its own reference to `dev`; *root gets 1 reference (pass it to
 * vfs_mount_typed). -EINVAL: not ext2 or unsupported features; -EUCLEAN: damaged. */
LIBOS_MUST_CHECK int ext2_mount(struct vnode *dev, const struct blk_io *io, struct vnode **root);

/* In-memory ext2 inodes of all mounts (tests check that it drops back to 0 after umount). */
uint64_t ext2_live_nodes(void);

/* ---- internal (shared by the ext2_*.c files) ---- */

struct ext2_fs {
    struct vnode *dev; /* block device (reference held while mounted) */
    struct blk_io io;
    struct vnode scratch;       /* owns one page-cache frame used by ext2_peek_ptr */
    struct pc_page *scratch_pg; /* pinned for the life of the mount */
    struct radix_tree icache;   /* ino -> struct enode * of every in-memory inode */
    uint32_t bs, log_bs;        /* block size in bytes and its log2 */
    uint32_t spb;               /* 512-byte sectors per block */
    uint32_t ptrs;              /* block pointers per indirect block */
    uint32_t blocks_count, first_data, bpg, ipg, inodes_count, groups;
    uint32_t inode_size, first_ino, gdt_block;
    uint32_t free_blocks, free_inodes;
    uint32_t incompat, ro_compat;
    uint32_t generation;         /* for new inodes */
    uint64_t max_size;           /* largest file in bytes */
    int err;                     /* first write-back error not yet reported (sticky) */
    bool was_clean;              /* superblock said "cleanly unmounted" when mounted */
    char name[FASTIX_NAME_MAX];  /* dir_name result */
    char dname[FASTIX_NAME_MAX]; /* readdir result */
};

struct enode {
    struct vnode v; /* first member */
    struct ext2_fs *fs;
    uint32_t block[EXT2_NBLOCKS];
    uint32_t iblocks; /* 512-byte units, as on disk */
    uint32_t flags;
    uint32_t file_acl; /* extended-attribute block or 0 */
    uint32_t goal;     /* where to look for this file's next block */
};

static inline struct enode *E(struct vnode *v)
{
    return (struct enode *)(void *)v;
}

/* A metadata block held in the block device's page cache (pinned until ext2_bput). */
struct ebuf {
    struct pc_page *pg;
    uint8_t *p;   /* the block's bytes */
    uint32_t off; /* the block's offset inside the page */
};

/* ext2_super.c: metadata blocks */
LIBOS_MUST_CHECK int ext2_bget(struct ext2_fs *fs, uint32_t block, struct ebuf *b);
LIBOS_MUST_CHECK int ext2_bnew(struct ext2_fs *fs, uint32_t block, struct ebuf *b); /* zeroed */
void ext2_bput(struct ebuf *b);
void ext2_bdirty(struct ebuf *b, uint32_t off, uint32_t len);
void ext2_bforget(struct ext2_fs *fs, uint32_t block); /* drop unwritten changes of a freed block */
LIBOS_MUST_CHECK int ext2_peek_ptr(struct ext2_fs *fs, uint32_t block, uint32_t slot,
                                   uint32_t *out);
bool ext2_block_ok(const struct ext2_fs *fs, uint32_t block);
void ext2_note_err(struct ext2_fs *fs, int err);
LIBOS_MUST_CHECK int ext2_flush_meta(struct ext2_fs *fs); /* metadata pages + device cache */

/* ext2_alloc.c: group descriptors and bitmaps */
LIBOS_MUST_CHECK int ext2_gd_get(struct ext2_fs *fs, uint32_t g, struct ebuf *b, uint8_t **gd);
LIBOS_MUST_CHECK int ext2_balloc(struct ext2_fs *fs, uint32_t goal, uint32_t *out);
LIBOS_MUST_CHECK int ext2_bfree(struct ext2_fs *fs, uint32_t block);
LIBOS_MUST_CHECK int ext2_ialloc(struct ext2_fs *fs, uint32_t near_ino, bool dir, uint32_t *out);
LIBOS_MUST_CHECK int ext2_ifree(struct ext2_fs *fs, uint32_t ino, bool dir);

/* ext2_inode.c: inodes and block maps */
enum bmap_mode {
    BMAP_LOOKUP, /* 0 for a hole */
    BMAP_CREATE, /* allocates missing blocks */
    BMAP_PEEK,   /* like LOOKUP but never allocates cache memory (used by writepage) */
};
LIBOS_MUST_CHECK int ext2_iget(struct ext2_fs *fs, uint32_t ino, struct mount *mnt,
                               struct enode **out);
LIBOS_MUST_CHECK int ext2_inew(struct enode *dir, uint32_t mode, uint32_t uid, uint32_t gid,
                               struct enode **out);
LIBOS_MUST_CHECK int ext2_iwrite(struct enode *e);
LIBOS_MUST_CHECK int ext2_bmap(struct enode *e, uint64_t fb, enum bmap_mode mode, uint32_t *pb);
LIBOS_MUST_CHECK int ext2_free_blocks(struct enode *e, uint64_t keep);
bool ext2_has_blocks(const struct enode *e); /* false for fast symlinks and device inodes */
void ext2_touch(struct vnode *v, bool mtime);
extern const struct vnode_ops ext2_ops;

/* ext2_file.c: regular files and symlinks */
int64_t ext2_read(struct vnode *v, uint64_t off, void *buf, size_t len);
int64_t ext2_write(struct vnode *v, uint64_t off, const void *buf, size_t len);
int ext2_truncate(struct vnode *v, uint64_t size);
int ext2_readpage(struct vnode *v, uint64_t page_idx, uint32_t pc_id, void *buf);
int ext2_writepage(struct vnode *v, uint64_t page_idx, uint32_t pc_id, const void *buf,
                   uint8_t sects);
int ext2_page_mkwrite(struct vnode *v, uint64_t page_idx);
int ext2_readlink(struct vnode *v, char *buf, size_t cap, size_t *len);
LIBOS_MUST_CHECK int ext2_set_link(struct enode *e, const char *target, size_t tlen);
int ext2_sync(struct vnode *v);

/* ext2_dir.c: directories */
int ext2_lookup(struct vnode *dir, const char *name, size_t len, struct vnode **out);
int ext2_create(struct vnode *dir, const char *name, size_t len, uint32_t mode,
                const struct cred *cr, const char *target, size_t tlen, struct vnode **out);
int ext2_link(struct vnode *dir, const char *name, size_t len, struct vnode *v);
int ext2_unlink(struct vnode *dir, const char *name, size_t len);
int ext2_rename(struct vnode *odir, const char *oname, size_t olen, struct vnode *ndir,
                const char *nname, size_t nlen);
struct vnode *ext2_parent(struct vnode *dir);
int ext2_dir_name(struct vnode *dir, const char **name, size_t *len);
bool ext2_dir_empty(struct vnode *dir);
int ext2_readdir(struct vnode *dir, uint64_t cookie, struct dir_entry *out);

/* ext2_super.c: whole filesystem */
int ext2_sync_fs(struct vnode *root);
int ext2_statfs(struct vnode *root, struct fastix_statfs *out);
void ext2_destroy(struct vnode *root);
void ext2_free_node(struct vnode *v); /* ext2_inode.c */

#endif /* VFSD_EXT2_H */
