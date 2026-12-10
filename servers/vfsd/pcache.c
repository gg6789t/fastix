/* pcache.c - unified page cache for vfsd (see pcache.h). */
#include <fastix/config.h>
#include <fastix/errno.h>
#include <libos/mem.h>
#include <libos/slab.h>

#include "pcache.h"

#define PAGE FASTIX_PAGE_SIZE

static struct pcache_backend backend;
static bool initialized;
static bool slabs_ready;
static struct slab_cache pc_page_cache;
static struct slab_cache pc_radix_nodes;
static struct slab_cache default_frame_cache;
static struct list_node lru_list;
static struct list_node dirty_list;
static uint64_t max_frames;
static struct pcache_stats stats;

/* ---- default slab backend (used by hosted tmpfs tests when no backend is given) ---- */

static uint32_t default_next_id = 1;
static void *default_frames[4096];

static int default_alloc(void *ctx, uint32_t *pc_id_out, void **data_out)
{
    (void)ctx;
    for (uint32_t i = 0; i < 4096u; i++) {
        uint32_t idx = (default_next_id + i - 1u) % 4096u;
        if (default_frames[idx] == NULL) {
            void *p = slab_alloc(&default_frame_cache);
            if (p == NULL) {
                return -FASTIX_ENOMEM;
            }
            memset(p, 0, PAGE);
            default_frames[idx] = p;
            default_next_id = (idx + 1u) % 4096u + 1u;
            *pc_id_out = idx + 1u;
            *data_out = p;
            return 0;
        }
    }
    return -FASTIX_ENOMEM;
}

static void default_free(void *ctx, uint32_t pc_id, uint64_t mmap_id, uint64_t page_idx,
                         bool unmap_users)
{
    (void)ctx;
    (void)mmap_id;
    (void)page_idx;
    (void)unmap_users;
    if (pc_id >= 1u && pc_id <= 4096u && default_frames[pc_id - 1u] != NULL) {
        slab_free(&default_frame_cache, default_frames[pc_id - 1u]);
        default_frames[pc_id - 1u] = NULL;
    }
}

static void init_slabs(void)
{
    if (slabs_ready) {
        return;
    }
    struct slab_provider pp = vfs_page_provider();
    slab_init(&pc_page_cache, "pc_page", sizeof(struct pc_page), pp);
    slab_init(&pc_radix_nodes, "pc_radix", radix_node_size(), pp);
    slab_init(&default_frame_cache, "pc_def_frame", PAGE, pp);
    slabs_ready = true;
}

void pcache_init(const struct pcache_backend *be, uint64_t max_pages)
{
    init_slabs();
    backend = *be;
    max_frames = max_pages;
    list_init(&lru_list);
    list_init(&dirty_list);
    stats = (struct pcache_stats){ 0 };
    initialized = true;
}

void pcache_ensure_init(void)
{
    if (initialized) {
        return;
    }
    struct pcache_backend def = {
        .alloc_frame = default_alloc,
        .free_frame = default_free,
    };
    pcache_init(&def, 4096u);
}

void pcache_vnode_init(struct vnode *v, bool pinned)
{
    pcache_ensure_init();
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

void pcache_mark_dirty(struct pc_page *pg)
{
    if (pg->dirty || pg->v->ops->writepage == NULL) {
        return;
    }
    pg->dirty = 1;
    list_push_back(&dirty_list, &pg->dirty_link);
    stats.dirty_pages++;
}

static void clear_dirty(struct pc_page *pg)
{
    if (!pg->dirty) {
        return;
    }
    pg->dirty = 0;
    list_remove(&pg->dirty_link);
    stats.dirty_pages--;
}

static int flush_one(struct pc_page *pg)
{
    if (!pg->dirty || pg->v->ops->writepage == NULL) {
        return 0;
    }
    pg->pin++;
    int err = pg->v->ops->writepage(pg->v, pg->index, pg->pc_id, pg->data);
    pg->pin--;
    if (err != 0) {
        return err;
    }
    clear_dirty(pg);
    if (pg->v->mmap_id != 0 && backend.wrprotect != NULL) {
        backend.wrprotect(backend.ctx, pg->v->mmap_id, pg->index);
    }
    return 0;
}

static void detach_and_free(struct pc_page *pg, bool unmap_users)
{
    struct vnode *v = pg->v;
    (void)radix_del(&v->pc_pages, pg->index);
    clear_dirty(pg);
    if (pg->evictable) {
        list_remove(&pg->lru_link);
    }
    if (v->ops->page_charge != NULL) {
        (void)v->ops->page_charge(v, -1);
    }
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
    if (v->ops->page_charge != NULL) {
        int cerr = v->ops->page_charge(v, 1);
        if (cerr != 0) {
            return cerr;
        }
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
        if (v->ops->page_charge != NULL) {
            (void)v->ops->page_charge(v, -1);
        }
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
        if (v->ops->page_charge != NULL) {
            (void)v->ops->page_charge(v, -1);
        }
        return err;
    }
    pg->pin = 0;
    stats.live_pages++;
    stats.misses++;
    if (pg->evictable) {
        list_push_back(&lru_list, &pg->lru_link);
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
        last_err = pcache_get_page(v, pos / PAGE, true, full_page, &pg);
        if (last_err != 0) {
            break;
        }
        memcpy(pg->data + in, src + done, n);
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

int pcache_sync_range(struct vnode *v, uint64_t start_page, uint64_t end_page)
{
    int first_err = 0;
    if (v->use_pcache && v->ops->writepage != NULL) {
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
    }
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
    int first_err = 0;
    struct list_node *n = dirty_list.next;
    while (n != &dirty_list) {
        struct list_node *next = n->next;
        struct pc_page *pg = LIST_ENTRY(n, struct pc_page, dirty_link);
        if (m == NULL || pg->v->mnt == m) {
            struct vnode *v = pg->v;
            int err = flush_one(pg);
            if (err != 0 && first_err == 0) {
                first_err = err;
            }
            if (err == 0 && v->ops->sync != NULL) {
                err = v->ops->sync(v);
                if (err != 0 && first_err == 0) {
                    first_err = err;
                }
            }
        }
        n = next;
    }
    return first_err;
}
