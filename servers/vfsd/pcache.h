/*
 * pcache.h - unified page cache for vfsd (docs/adr/0005-page-cache-and-blk-dma.md).
 * Serves both read/write and procd file-backed mmap from the same physical frames.
 * Host-testable: no seL4 dependency; frame allocation goes through struct pcache_backend.
 */
#ifndef VFSD_PCACHE_H
#define VFSD_PCACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/config.h>
#include <libos/compiler.h>
#include <libos/list.h>

#include "vnode.h"

/* Frame allocator & procd PTE sync callbacks supplied by vfsd (or host test harness). */
struct pcache_backend {
    /* Allocates a zeroed 4 KB frame; writes pc_id (>= 1) and vfsd VA in *data_out. */
    int (*alloc_frame)(void *ctx, uint32_t *pc_id_out, void **data_out);
    /* Frees frame pc_id; when unmap_users && mmap_id != 0, unmaps user PTEs sharing it. */
    void (*free_frame)(void *ctx, uint32_t pc_id, uint64_t mmap_id, uint64_t page_idx,
                       bool unmap_users);
    /* Unmaps all user PTEs of mmap_id at page >= from_page (after truncate shrink). */
    void (*invalidate)(void *ctx, uint64_t mmap_id, uint64_t from_page);
    /* Write-protects clean MAP_SHARED PTEs of (mmap_id, page_idx) after writeback. */
    void (*wrprotect)(void *ctx, uint64_t mmap_id, uint64_t page_idx);
    void *ctx;
};

/* 512-byte sectors per page; pc_page.dirty_sects has one bit per sector. */
#define PCACHE_SECTS (FASTIX_PAGE_SIZE / FASTIX_BLK_SECTOR_SIZE)
_Static_assert(PCACHE_SECTS <= 8, "dirty_sects is 8 bits");

struct pc_page {
    struct list_node lru_link;   /* in global lru_list when evictable */
    struct list_node dirty_link; /* in global dirty_list when dirty */
    struct vnode *v;             /* owning vnode */
    uint64_t index;              /* file page index (offset >> FASTIX_PAGE_SHIFT) */
    uint32_t pc_id;              /* backend frame ID (>= 1) */
    uint8_t *data;               /* vfsd mapping of this physical frame */
    uint8_t dirty;               /* modified since last writeback */
    uint8_t dirty_sects;         /* which sectors changed (bit i = sector i) while dirty */
    uint8_t evictable;           /* 1 for disk-backed pages, 0 for RAM-only (tmpfs) */
    uint16_t pin;                /* non-zero during active I/O (cannot be evicted) */
};

struct pcache_stats {
    uint64_t live_pages;
    uint64_t pinned_pages; /* RAM-only pages (never evicted) */
    uint64_t dirty_pages;
    uint64_t evictions;
    uint64_t hits;
    uint64_t misses;
};

/* Initializes (or re-initializes in host tests) the unified page cache with `be`: at most
 * `max_pages` frames, of which RAM-only (pinned, tmpfs) pages may take `max_pinned_pages`
 * (beyond that they fail with -ENOSPC, so disk pages always have frames left). */
void pcache_init(const struct pcache_backend *be, uint64_t max_pages, uint64_t max_pinned_pages);

/* Prepares a vnode to store its file data in the unified page cache. */
void pcache_vnode_init(struct vnode *v, bool pinned);

/*
 * Fetches (or loads/allocates) page `index` of vnode `v`.
 * If `mark_dirty` is true and v has writepage, marks the page dirty on dirty_list.
 * If `skip_read` is true, skips v->ops->readpage (caller will overwrite the whole page).
 */
LIBOS_MUST_CHECK int pcache_get_page(struct vnode *v, uint64_t index, bool mark_dirty,
                                     bool skip_read, struct pc_page **out);

/* Marks an already-resident page dirty (used by mmap write faults). */
void pcache_mark_dirty(struct pc_page *pg);

/* Marks only the sectors overlapping [off, off + len) of the page dirty. */
void pcache_mark_dirty_range(struct pc_page *pg, size_t off, size_t len);

/* Drops pending writes of the whole sectors in [off, off + len) (a freed disk block must not be
 * written back over its next owner). Clears the page's dirty state if nothing is left. */
void pcache_forget_range(struct pc_page *pg, size_t off, size_t len);

/* The cached page at `index`, or NULL; never reads from the backing store. */
struct pc_page *pcache_lookup(struct vnode *v, uint64_t index);

/* A pinned page is never evicted (keep it pinned while holding pointers into it). */
static inline void pcache_pin(struct pc_page *pg)
{
    pg->pin++;
}

static inline void pcache_unpin(struct pc_page *pg)
{
    pg->pin--;
}

/* Reads up to `len` bytes from `v` at `off` into `buf` (clamped at v->size). */
int64_t pcache_read(struct vnode *v, uint64_t off, void *buf, size_t len);

/*
 * Writes up to `len` bytes from `buf` into `v` at `off`.
 * If `grow_size` is true (regular files), checks max_size (-EFBIG) and extends v->size.
 * If `grow_size` is false (block devices), clamps at v->size (-ENOSPC if off >= size).
 */
int64_t pcache_write(struct vnode *v, uint64_t off, const void *buf, size_t len, uint64_t max_size,
                     bool grow_size);

/* Truncates cached pages of `v` for `new_size` (frees >= ceil(new_size/PAGE), zeroes tail). */
void pcache_truncate(struct vnode *v, uint64_t new_size);

/* Drops all cached pages of `v` (called when v is freed/destroyed). */
void pcache_drop_vnode(struct vnode *v);

/* Writes back dirty pages of `v` in [start_page, end_page) and calls v->ops->sync. */
int pcache_sync_range(struct vnode *v, uint64_t start_page, uint64_t end_page);

/* Writes back all dirty pages of `v` without calling v->ops->sync. */
LIBOS_MUST_CHECK int pcache_writeback(struct vnode *v);

/* Writes back all dirty pages of `v` and calls v->ops->sync. */
int pcache_sync_vnode(struct vnode *v);

/* Writes back all dirty pages belonging to mount `m` (or all mounts when `m == NULL`). */
int pcache_sync_mount(const struct mount *m);

/* Evicts one unpinned evictable page (writing back if dirty). Returns 0 or -ENOMEM/-EIO. */
int pcache_evict_one(void);

struct pcache_stats pcache_stats(void);

#endif /* VFSD_PCACHE_H */
