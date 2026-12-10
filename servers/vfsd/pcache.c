/* pcache.c - unified page cache for vfsd (see pcache.h). */
#include <fastix/config.h>
#include <fastix/errno.h>
#include <libos/assert.h>
#include <libos/mem.h>
#include <libos/slab.h>

#include "pcache.h"

#define PAGE FASTIX_PAGE_SIZE

static struct pcache_backend backend;
static bool initialized;
static bool slabs_ready;
static struct slab_cache pc_page_cache;
static struct slab_cache pc_radix_nodes;
static struct list_node lru_list;
static struct list_node dirty_list;
static uint64_t max_frames;
static uint64_t max_pinned; /* RAM-only pages may not take the frames kept for disk pages */
static struct pcache_stats stats;

static void init_slabs(void)
{
    if (slabs_ready) {
        return;
    }
    struct slab_provider pp = vfs_page_provider();
    slab_init(&pc_page_cache, "pc_page", sizeof(struct pc_page), pp);
    slab_init(&pc_radix_nodes, "pc_radix", radix_node_size(), pp);
    slabs_ready = true;
}

void pcache_init(const struct pcache_backend *be, uint64_t max_pages, uint64_t max_pinned_pages)
{
    init_slabs();
    backend = *be;
    max_frames = max_pages;
    max_pinned = max_pinned_pages;
    list_init(&lru_list);
    list_init(&dirty_list);
    stats = (struct pcache_stats){ 0 };
    initialized = true;
}

void pcache_vnode_init(struct vnode *v, bool pinned)
{
    libos_assert(initialized);
    radix_init(&v->pc_pages, &pc_radix_nodes);
    v->use_pcache = true;
    v->pcache_pinned = pinned;
}

struct pcache_stats pcache_stats(void)
{
    return stats;
}

/* ---- internal page helpers ---- */

static void touch_lru(struct pc_page *pg)
{
    if (!pg->evictable) {
        return;
    }
    list_remove(&pg->lru_link);
    list_push_back(&lru_list, &pg->lru_link);
}

/* Bits of the sectors overlapping [off, off + len) of a page. */
static uint8_t sect_bits(size_t off, size_t len)
{
    if (len == 0 || off >= FASTIX_PAGE_SIZE) {
        return 0;
    }
    size_t end = off + len < FASTIX_PAGE_SIZE ? off + len : FASTIX_PAGE_SIZE;
    unsigned first = (unsigned)(off / FASTIX_BLK_SECTOR_SIZE);
    unsigned last = (unsigned)((end - 1u) / FASTIX_BLK_SECTOR_SIZE);
    return (uint8_t)(((1u << (last + 1u)) - 1u) & ~((1u << first) - 1u));
}

static void mark_sects(struct pc_page *pg, uint8_t bits)
{
    if (bits == 0 || pg->v->ops->writepage == NULL) {
        return;
    }
    if (!pg->dirty) {
        pg->dirty = 1;
        list_push_back(&dirty_list, &pg->dirty_link);
        stats.dirty_pages++;
    }
    pg->dirty_sects |= bits;
}

void pcache_mark_dirty(struct pc_page *pg)
{
    mark_sects(pg, sect_bits(0, FASTIX_PAGE_SIZE));
}

void pcache_mark_dirty_range(struct pc_page *pg, size_t off, size_t len)
{
    mark_sects(pg, sect_bits(off, len));
}

static void clear_dirty(struct pc_page *pg)
{
    if (!pg->dirty) {
        return;
    }
    pg->dirty = 0;
    pg->dirty_sects = 0;
    list_remove(&pg->dirty_link);
    stats.dirty_pages--;
}

void pcache_forget_range(struct pc_page *pg, size_t off, size_t len)
{
    size_t s = FASTIX_BLK_SECTOR_SIZE;
    size_t first = (off + s - 1u) / s * s; /* whole sectors only */
    size_t end = (off + len) / s * s;
    if (!pg->dirty || end <= first) {
        return;
    }
    pg->dirty_sects &= (uint8_t)~sect_bits(first, end - first);
    if (pg->dirty_sects == 0) {
        clear_dirty(pg);
    }
}

struct pc_page *pcache_lookup(struct vnode *v, uint64_t index)
{
    return v->use_pcache ? radix_get(&v->pc_pages, index) : NULL;
}

/* Charges one new page of `v`: the shared RAM-only limit, then the filesystem's own quota. */
static int charge_page(struct vnode *v)
{
    if (v->pcache_pinned && stats.pinned_pages >= max_pinned) {
        return -FASTIX_ENOSPC; /* all RAM-only filesystems together are full */
    }
    return v->ops->page_charge != NULL ? v->ops->page_charge(v, 1) : 0;
}

static void uncharge_page(struct vnode *v)
{
    if (v->ops->page_charge != NULL) {
        (void)v->ops->page_charge(v, -1);
    }
}

static int flush_one(struct pc_page *pg)
{
    if (!pg->dirty || pg->v->ops->writepage == NULL) {
        return 0;
    }
    /* Mark clean and write-protect BEFORE writing: a change made while the page goes to
     * disk then faults, marks it dirty again and is saved next time instead of being lost. */
    uint8_t sects = pg->dirty_sects;
    clear_dirty(pg);
    if (pg->v->mmap_id != 0 && backend.wrprotect != NULL) {
        backend.wrprotect(backend.ctx, pg->v->mmap_id, pg->index);
    }
    pg->pin++;
    int err = pg->v->ops->writepage(pg->v, pg->index, pg->pc_id, pg->data, sects);
    pg->pin--;
    if (err != 0) {
        mark_sects(pg, sects);
    }
    return err;
}

static void detach_and_free(struct pc_page *pg, bool unmap_users)
{
    struct vnode *v = pg->v;
    (void)radix_del(&v->pc_pages, pg->index);
    clear_dirty(pg);
    if (pg->evictable) {
        list_remove(&pg->lru_link);
    } else {
        stats.pinned_pages--;
    }
    uncharge_page(v);
    backend.free_frame(backend.ctx, pg->pc_id, v->mmap_id, pg->index, unmap_users);
    stats.live_pages--;
    slab_free(&pc_page_cache, pg);
}

static struct pc_page *pick_victim(bool allow_dirty)
{
    struct list_node *n;
    LIST_FOREACH(n, &lru_list)
    {
        struct pc_page *pg = LIST_ENTRY(n, struct pc_page, lru_link);
        if (pg->pin == 0 && (allow_dirty || !pg->dirty)) {
            return pg;
        }
    }
    return NULL;
}

int pcache_evict_one(void)
{
    struct pc_page *victim = pick_victim(false);
    if (victim == NULL) {
        victim = pick_victim(true);
    }
    if (victim == NULL) {
        return -FASTIX_ENOMEM;
    }
    int err = flush_one(victim);
    if (err != 0) {
        return err;
    }
    detach_and_free(victim, true);
    stats.evictions++;
    return 0;
}

static int alloc_frame_slot(uint32_t *pc_id_out, void **data_out)
{
    if (max_frames > 0 && stats.live_pages >= max_frames) {
        int err = pcache_evict_one();
        if (err != 0) {
            return err;
        }
    }
    int err = backend.alloc_frame(backend.ctx, pc_id_out, data_out);
    if (err == -FASTIX_ENOMEM && pcache_evict_one() == 0) {
        err = backend.alloc_frame(backend.ctx, pc_id_out, data_out);
    }
    return err;
}

/* ---- public lookup / read / write ---- */

/* Allocates, optionally loads from backing store, and inserts a new page at `index`. */
static int load_new_page(struct vnode *v, uint64_t index, bool skip_read, struct pc_page **out)
{
    int cerr = charge_page(v);
    if (cerr != 0) {
        return cerr;
    }
    uint32_t pc_id = 0;
    void *data = NULL;
    struct pc_page *pg = NULL;
    int err = alloc_frame_slot(&pc_id, &data);
    if (err == 0 && (pg = slab_alloc(&pc_page_cache)) == NULL) {
        backend.free_frame(backend.ctx, pc_id, 0, 0, false);
        err = -FASTIX_ENOMEM;
    }
    if (err != 0) {
        uncharge_page(v);
        return err;
    }
    *pg = (struct pc_page){
        .v = v,
        .index = index,
        .pc_id = pc_id,
        .data = data,
        .evictable = v->pcache_pinned ? 0u : 1u,
        .pin = 1u,
    };
    if (!skip_read && v->ops->readpage != NULL) {
        err = v->ops->readpage(v, index, pc_id, data);
    }
    if (err == 0) {
        err = radix_set(&v->pc_pages, index, pg, NULL);
    }
    if (err != 0) {
        backend.free_frame(backend.ctx, pc_id, 0, 0, false);
        slab_free(&pc_page_cache, pg);
        uncharge_page(v);
        return err;
    }
    pg->pin = 0;
    stats.live_pages++;
    stats.misses++;
    if (pg->evictable) {
        list_push_back(&lru_list, &pg->lru_link);
    } else {
        stats.pinned_pages++;
    }
    *out = pg;
    return 0;
}

int pcache_get_page(struct vnode *v, uint64_t index, bool mark_dirty, bool skip_read,
                    struct pc_page **out)
{
    struct pc_page *pg = radix_get(&v->pc_pages, index);
    if (pg != NULL) {
        stats.hits++;
        touch_lru(pg);
    } else {
        int err = load_new_page(v, index, skip_read, &pg);
        if (err != 0) {
            return err;
        }
    }
    if (mark_dirty) {
        pcache_mark_dirty(pg);
    }
    *out = pg;
    return 0;
}

int64_t pcache_read(struct vnode *v, uint64_t off, void *buf, size_t len)
{
    if (off >= (uint64_t)v->size) {
        return 0;
    }
    uint64_t avail = (uint64_t)v->size - off;
    uint64_t want = len < avail ? (uint64_t)len : avail;
    uint8_t *dst = buf;
    uint64_t done = 0;

    while (done < want) {
        uint64_t pos = off + done;
        uint64_t idx = pos / PAGE;
        size_t in = (size_t)(pos % PAGE);
        size_t n = PAGE - in < want - done ? PAGE - in : (size_t)(want - done);
        if (v->ops->readpage == NULL) {
            struct pc_page *pg = radix_get(&v->pc_pages, idx);
            if (pg != NULL) {
                stats.hits++;
                memcpy(dst + done, pg->data + in, n);
            } else {
                memset(dst + done, 0, n); /* sparse hole */
            }
        } else {
            struct pc_page *pg = NULL;
            int err = pcache_get_page(v, idx, false, false, &pg);
            if (err != 0) {
                return done > 0 ? (int64_t)done : err;
            }
            memcpy(dst + done, pg->data + in, n);
        }
        done += n;
    }
    return (int64_t)done;
}

int64_t pcache_write(struct vnode *v, uint64_t off, const void *buf, size_t len, uint64_t max_size,
                     bool grow_size)
{
    if (grow_size) {
        if (off > max_size || len > max_size - off) {
            return -FASTIX_EFBIG;
        }
    } else {
        if (off >= (uint64_t)v->size) {
            return -FASTIX_ENOSPC;
        }
        if (len > (uint64_t)v->size - off) {
            len = (size_t)((uint64_t)v->size - off);
        }
    }
    const uint8_t *src = buf;
    uint64_t done = 0;
    int last_err = 0;
    while (done < len) {
        uint64_t pos = off + done;
        size_t in = (size_t)(pos % PAGE);
        size_t n = PAGE - in < len - done ? PAGE - in : (size_t)(len - done);
        bool full_page = (in == 0 && n == PAGE);
        struct pc_page *pg = NULL;
        last_err = pcache_get_page(v, pos / PAGE, false, full_page, &pg);
        if (last_err != 0) {
            break;
        }
        memcpy(pg->data + in, src + done, n);
        pcache_mark_dirty_range(pg, in, n);
        done += n;
    }
    if (done == 0 && len > 0) {
        return last_err != 0 ? last_err : -FASTIX_ENOSPC;
    }
    if (grow_size && off + done > (uint64_t)v->size) {
        v->size = (int64_t)(off + done);
    }
    return (int64_t)done;
}

/* ---- truncate / drop / sync ---- */

void pcache_truncate(struct vnode *v, uint64_t new_size)
{
    if (new_size >= (uint64_t)v->size) {
        return;
    }
    uint64_t first = (new_size + PAGE - 1u) / PAGE;
    uint64_t idx;
    struct pc_page *pg;

    while ((pg = radix_next(&v->pc_pages, first, &idx)) != NULL) {
        detach_and_free(pg, false);
    }
    if (v->mmap_id != 0 && backend.invalidate != NULL) {
        backend.invalidate(backend.ctx, v->mmap_id, first);
    }
    if (new_size % PAGE != 0) {
        pg = radix_get(&v->pc_pages, new_size / PAGE);
        if (pg != NULL) {
            memset(pg->data + new_size % PAGE, 0, PAGE - new_size % PAGE);
            pcache_mark_dirty(pg);
        }
    }
}

void pcache_drop_vnode(struct vnode *v)
{
    if (!v->use_pcache) {
        return;
    }
    uint64_t idx;
    struct pc_page *pg;
    while ((pg = radix_next(&v->pc_pages, 0, &idx)) != NULL) {
        detach_and_free(pg, false);
    }
    radix_clear(&v->pc_pages);
}

/* Writes back the dirty pages of `v` in [start_page, end_page); returns the first error. */
static int writeback_range(struct vnode *v, uint64_t start_page, uint64_t end_page)
{
    int first_err = 0;
    if (!v->use_pcache || v->ops->writepage == NULL) {
        return 0;
    }
    uint64_t cur = start_page, idx = 0;
    struct pc_page *pg;
    while (cur < end_page && (pg = radix_next(&v->pc_pages, cur, &idx)) != NULL) {
        if (idx >= end_page) {
            break;
        }
        int err = flush_one(pg);
        if (err != 0 && first_err == 0) {
            first_err = err;
        }
        if (idx == UINT64_MAX) {
            break;
        }
        cur = idx + 1u;
    }
    return first_err;
}

int pcache_writeback(struct vnode *v)
{
    return writeback_range(v, 0, UINT64_MAX);
}

int pcache_sync_range(struct vnode *v, uint64_t start_page, uint64_t end_page)
{
    int first_err = writeback_range(v, start_page, end_page);
    if (v->ops->sync != NULL) {
        int serr = v->ops->sync(v);
        if (serr != 0 && first_err == 0) {
            first_err = serr;
        }
    }
    return first_err;
}

int pcache_sync_vnode(struct vnode *v)
{
    return pcache_sync_range(v, 0, UINT64_MAX);
}

int pcache_sync_mount(const struct mount *m)
{
    /* Work from a private list: a page whose write fails goes back on dirty_list, not here,
     * so the loop always ends. */
    struct list_node todo;
    struct list_node *n;
    list_init(&todo);
    while ((n = list_pop(&dirty_list)) != NULL) {
        list_push_back(&todo, n);
    }
    int first_err = 0;
    while ((n = list_pop(&todo)) != NULL) {
        list_push_back(&dirty_list, n); /* still dirty until flush_one says otherwise */
        struct pc_page *pg = LIST_ENTRY(n, struct pc_page, dirty_link);
        if (m != NULL && pg->v->mnt != m) {
            continue;
        }
        struct vnode *v = pg->v;
        int err = flush_one(pg);
        if (err == 0 && v->ops->sync != NULL) {
            err = v->ops->sync(v);
        }
        if (err != 0 && first_err == 0) {
            first_err = err;
        }
    }
    return first_err;
}
