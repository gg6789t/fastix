/*
 * test_pcache.c - 200-seed randomized model test for servers/vfsd/pcache.c under ASan+UBSan.
 * Verifies read/write coherency, mmap direct-frame sharing, LRU eviction (clean and dirty
 * writeback), truncate invalidation, sync/wrprotect callbacks, quota enforcement, the shared
 * RAM-only page limit (disk pages always find frames), no lost change while a page is being
 * written back, I/O error recovery, and exact zero frame leaks.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fastix/config.h>
#include <fastix/errno.h>
#include <libos/mem.h>

#include "../../servers/vfsd/pcache.h"
#include "rng.h"

#define SEEDS      200
#define OPS        600
#define PAGE       FASTIX_PAGE_SIZE
#define MAX_FRAMES 12u
#define MAX_PINNED 6u /* below 2 x RAM_QUOTA, so the shared RAM-only limit is reached too */
#define DISK_PAGES 16u
#define DISK_BYTES (DISK_PAGES * PAGE)
#define N_DISK_VN  2u
#define N_RAM_VN   2u
#define RAM_QUOTA  4u
#define TOTAL_VN   (N_DISK_VN + N_RAM_VN)
#define HOST_SLABS 4096

static unsigned cur_seed, cur_op;

#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            fprintf(stderr, "test_pcache: seed %u op %u failed: %s (line %d)\n", cur_seed, cur_op, \
                    #c, __LINE__);                                                                 \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

/* ---- hosted slab provider ---- */

static void *slab_pages[HOST_SLABS];
static size_t n_slab_pages;

static int host_page(void *ctx, void **out)
{
    (void)ctx;
    void *p = aligned_alloc(PAGE, PAGE);
    if (p == NULL || n_slab_pages == HOST_SLABS) {
        free(p);
        return -FASTIX_ENOMEM;
    }
    memset(p, 0, PAGE);
    slab_pages[n_slab_pages++] = p;
    *out = p;
    return 0;
}

struct slab_provider vfs_page_provider(void)
{
    return (struct slab_provider){ host_page, NULL };
}

void vfs_now(struct fastix_timespec *ts)
{
    *ts = (struct fastix_timespec){ 1, 0 };
}

/* ---- mock backend & backing disks ---- */

struct mock_frame {
    bool used;
    uint8_t data[PAGE];
};

static struct mock_frame frames[MAX_FRAMES];
static uint64_t live_backend_frames;
static uint64_t unmap_calls, inv_calls, wrprot_calls;
static bool fail_read, fail_write;
static bool race_write; /* tv_writepage changes the page mid-writeback, like a user */

static struct mount mounts[2];

struct test_vnode {
    struct vnode v;
    uint8_t disk[DISK_BYTES];
    uint8_t model[DISK_BYTES];
    uint64_t quota_used;
    bool is_disk;
};

static struct test_vnode tvnodes[TOTAL_VN];

static int be_alloc(void *ctx, uint32_t *pc_id_out, void **data_out)
{
    (void)ctx;
    for (uint32_t i = 0; i < MAX_FRAMES; i++) {
        if (!frames[i].used) {
            frames[i].used = true;
            memset(frames[i].data, 0, PAGE);
            live_backend_frames++;
            *pc_id_out = i + 1u;
            *data_out = frames[i].data;
            return 0;
        }
    }
    return -FASTIX_ENOMEM;
}

static void be_free(void *ctx, uint32_t pc_id, uint64_t mmap_id, uint64_t page_idx,
                    bool unmap_users)
{
    (void)ctx;
    (void)page_idx;
    CHECK(pc_id >= 1u && pc_id <= MAX_FRAMES && frames[pc_id - 1u].used);
    frames[pc_id - 1u].used = false;
    live_backend_frames--;
    if (unmap_users && mmap_id != 0) {
        unmap_calls++;
    }
}

static void be_invalidate(void *ctx, uint64_t mmap_id, uint64_t from_page)
{
    (void)ctx;
    (void)from_page;
    CHECK(mmap_id != 0);
    inv_calls++;
}

static void be_wrprotect(void *ctx, uint64_t mmap_id, uint64_t page_idx)
{
    (void)ctx;
    (void)page_idx;
    CHECK(mmap_id != 0);
    wrprot_calls++;
}

static int tv_readpage(struct vnode *v, uint64_t idx, uint32_t pc_id, void *buf)
{
    (void)pc_id;
    struct test_vnode *tv = (struct test_vnode *)(void *)v;
    if (fail_read) {
        return -FASTIX_EIO;
    }
    CHECK(idx < DISK_PAGES);
    memcpy(buf, tv->disk + idx * PAGE, PAGE);
    return 0;
}

static int tv_writepage(struct vnode *v, uint64_t idx, uint32_t pc_id, const void *buf,
                        uint8_t sects)
{
    (void)pc_id;
    struct test_vnode *tv = (struct test_vnode *)(void *)v;
    if (fail_write) {
        return -FASTIX_EIO;
    }
    CHECK(idx < DISK_PAGES && sects != 0);
    for (unsigned s = 0; s < PCACHE_SECTS; s++) { /* like a disk: only the changed sectors */
        size_t off = s * FASTIX_BLK_SECTOR_SIZE;
        if (sects & (1u << s)) {
            memcpy(tv->disk + idx * PAGE + off, (const uint8_t *)buf + off, FASTIX_BLK_SECTOR_SIZE);
        }
    }
    if (race_write) { /* a write fault arriving while the page is on its way to disk */
        race_write = false;
        struct pc_page *pg = NULL;
        CHECK(pcache_get_page(v, idx, true, false, &pg) == 0);
        pg->data[7] ^= 0xFFu;
        tv->model[idx * PAGE + 7] = pg->data[7];
    }
    return 0;
}

static int tv_charge(struct vnode *v, int64_t delta)
{
    struct test_vnode *tv = (struct test_vnode *)(void *)v;
    if (delta > 0) {
        if (tv->quota_used >= RAM_QUOTA) {
            return -FASTIX_ENOSPC;
        }
        tv->quota_used++;
    } else if (delta < 0) {
        CHECK(tv->quota_used > 0);
        tv->quota_used--;
    }
    return 0;
}

static const struct vnode_ops disk_ops = {
    .readpage = tv_readpage,
    .writepage = tv_writepage,
};

static const struct vnode_ops ram_ops = {
    .page_charge = tv_charge,
};

static void setup_seed(uint64_t *r)
{
    struct pcache_backend be = { be_alloc, be_free, be_invalidate, be_wrprotect, NULL };
    memset(frames, 0, sizeof(frames));
    live_backend_frames = 0;
    unmap_calls = inv_calls = wrprot_calls = 0;
    fail_read = fail_write = race_write = false;
    pcache_init(&be, MAX_FRAMES, MAX_PINNED);

    mounts[0] = (struct mount){ .id = 1 };
    mounts[1] = (struct mount){ .id = 2 };
    for (unsigned i = 0; i < TOTAL_VN; i++) {
        struct test_vnode *tv = &tvnodes[i];
        memset(tv, 0, sizeof(*tv));
        tv->is_disk = (i < N_DISK_VN);
        tv->v.ino = i + 1u;
        tv->v.mode = FASTIX_S_IFREG | 0644u;
        tv->v.mnt = &mounts[tv->is_disk ? 0 : 1];
        tv->v.ops = tv->is_disk ? &disk_ops : &ram_ops;
        tv->v.mmap_id = i + 100u;
        pcache_vnode_init(&tv->v, !tv->is_disk);
        if (tv->is_disk) {
            tv->v.size = DISK_BYTES;
            for (size_t b = 0; b < DISK_BYTES; b++) {
                uint8_t byte = (uint8_t)(rng_next(r) & 0xFFu);
                tv->disk[b] = byte;
                tv->model[b] = byte;
            }
        }
    }
}

static void op_read(struct test_vnode *tv, uint64_t *r)
{
    uint64_t off = rng_range(r, 0, DISK_BYTES + 127);
    size_t len = (size_t)rng_range(r, 0, PAGE * 2 + 299);
    uint8_t buf[PAGE * 2 + 300];
    int64_t got = pcache_read(&tv->v, off, buf, len);
    if (off >= (uint64_t)tv->v.size) {
        CHECK(got == 0);
        return;
    }
    uint64_t want = (uint64_t)tv->v.size - off;
    if (want > len) {
        want = len;
    }
    CHECK(got == (int64_t)want); /* RAM-only pages never take the frames disk reads need */
    CHECK(memcmp(buf, tv->model + off, (size_t)want) == 0);
}

static void op_write(struct test_vnode *tv, uint64_t *r)
{
    uint64_t off = rng_range(r, 0, DISK_BYTES - 1);
    size_t len = (size_t)rng_range(r, 0, PAGE * 2 + 127);
    if (off + len > DISK_BYTES) {
        len = (size_t)(DISK_BYTES - off);
    }
    uint8_t buf[PAGE * 2 + 128];
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)(rng_next(r) & 0xFFu);
    }
    int64_t wrote = pcache_write(&tv->v, off, buf, len, DISK_BYTES, !tv->is_disk);
    if (wrote > 0) {
        memcpy(tv->model + off, buf, (size_t)wrote);
    } else if (len > 0) {
        CHECK(wrote == -FASTIX_ENOSPC || wrote == -FASTIX_ENOMEM);
    }
}

static void op_mmap_mutate(struct test_vnode *tv, uint64_t *r)
{
    if (tv->v.size == 0) {
        return;
    }
    uint64_t max_pg = ((uint64_t)tv->v.size + PAGE - 1u) / PAGE;
    uint64_t idx = rng_range(r, 0, max_pg - 1u);
    struct pc_page *pg = NULL;
    int err = pcache_get_page(&tv->v, idx, true, false, &pg);
    if (err != 0) {
        CHECK(err == -FASTIX_ENOSPC || err == -FASTIX_ENOMEM);
        return;
    }
    size_t in = (size_t)rng_range(r, 0, PAGE - 1u);
    if (idx * PAGE + in < (uint64_t)tv->v.size) {
        uint8_t val = (uint8_t)(rng_next(r) & 0xFFu);
        pg->data[in] = val;
        tv->model[idx * PAGE + in] = val;
    }
}

static void op_truncate(struct test_vnode *tv, uint64_t *r)
{
    if (tv->is_disk) {
        return;
    }
    uint64_t nsz = rng_range(r, 0, DISK_BYTES);
    uint64_t old = (uint64_t)tv->v.size;
    pcache_truncate(&tv->v, nsz);
    tv->v.size = (int64_t)nsz;
    if (nsz < old) {
        memset(tv->model + nsz, 0, (size_t)(old - nsz));
    } else if (nsz > old) {
        memset(tv->model + old, 0, (size_t)(nsz - old));
    }
}

static void check_io_error_recovery(uint64_t *r)
{
    struct test_vnode *tv = &tvnodes[0];
    CHECK(pcache_sync_vnode(&tv->v) == 0);
    /* Force writeback failure on a dirty page and verify data is preserved. */
    struct pc_page *pg = NULL;
    CHECK(pcache_get_page(&tv->v, 0, true, false, &pg) == 0);
    uint8_t saved = (uint8_t)(rng_next(r) ^ 0x5Au);
    pg->data[0] = saved;
    tv->model[0] = saved;
    fail_write = true;
    CHECK(pcache_sync_vnode(&tv->v) == -FASTIX_EIO);
    CHECK(pg->dirty == 1);
    fail_write = false;
    CHECK(pcache_sync_vnode(&tv->v) == 0);
    CHECK(tv->disk[0] == saved);
    /* A failing page must not make sync of all mounts loop forever. */
    pg->data[1] ^= 0x33u;
    tv->model[1] = pg->data[1];
    pcache_mark_dirty(pg);
    fail_write = true;
    CHECK(pcache_sync_mount(NULL) == -FASTIX_EIO && pg->dirty == 1);
    fail_write = false;
    /* A change made while the page is being written back stays dirty and is saved next time. */
    race_write = true;
    CHECK(pcache_sync_vnode(&tv->v) == 0 && pg->dirty == 1);
    CHECK(pcache_sync_vnode(&tv->v) == 0 && pg->dirty == 0);
    CHECK(memcmp(tv->disk, tv->model, PAGE) == 0);
    /* Force readpage failure on an evicted page and verify zero frame leaks. */
    while (pcache_evict_one() == 0) {
    }
    uint64_t before = live_backend_frames;
    fail_read = true;
    CHECK(pcache_get_page(&tv->v, 1, false, false, &pg) == -FASTIX_EIO);
    CHECK(live_backend_frames == before);
    fail_read = false;
}

static void run_seed(unsigned seed)
{
    cur_seed = seed;
    uint64_t r = 0x9E3779B97F4A7C15ULL ^ ((uint64_t)seed * 0xBF58476D1CE4E5B9ULL);
    setup_seed(&r);

    for (cur_op = 0; cur_op < OPS; cur_op++) {
        struct test_vnode *tv = &tvnodes[rng_range(&r, 0, TOTAL_VN - 1u)];
        uint64_t kind = rng_range(&r, 0, 9);
        if (kind < 3) {
            op_read(tv, &r);
        } else if (kind < 6) {
            op_write(tv, &r);
        } else if (kind < 8) {
            op_mmap_mutate(tv, &r);
        } else if (kind == 8) {
            op_truncate(tv, &r);
        } else if (rng_range(&r, 0, 1) == 0) {
            CHECK(pcache_sync_vnode(&tv->v) == 0);
            if (tv->is_disk) {
                CHECK(memcmp(tv->disk, tv->model, DISK_BYTES) == 0);
            }
        } else {
            CHECK(pcache_sync_mount(NULL) == 0);
            for (unsigned i = 0; i < N_DISK_VN; i++) {
                CHECK(memcmp(tvnodes[i].disk, tvnodes[i].model, DISK_BYTES) == 0);
            }
        }
        CHECK(pcache_stats().live_pages == live_backend_frames);
        CHECK(live_backend_frames <= MAX_FRAMES);
        CHECK(pcache_stats().pinned_pages == tvnodes[2].quota_used + tvnodes[3].quota_used);
        CHECK(pcache_stats().pinned_pages <= MAX_PINNED);
    }

    check_io_error_recovery(&r);
    CHECK(pcache_sync_mount(NULL) == 0);
    for (unsigned i = 0; i < N_DISK_VN; i++) {
        CHECK(memcmp(tvnodes[i].disk, tvnodes[i].model, DISK_BYTES) == 0);
    }
    for (unsigned i = 0; i < TOTAL_VN; i++) {
        pcache_drop_vnode(&tvnodes[i].v);
        if (!tvnodes[i].is_disk) {
            CHECK(tvnodes[i].quota_used == 0);
        }
    }
    struct pcache_stats st = pcache_stats();
    CHECK(st.live_pages == 0 && st.dirty_pages == 0 && live_backend_frames == 0);
    CHECK(wrprot_calls > 0 && unmap_calls > 0 && inv_calls > 0);
}

int main(void)
{
    for (unsigned s = 0; s < SEEDS; s++) {
        run_seed(s);
    }
    for (size_t i = 0; i < n_slab_pages; i++) {
        free(slab_pages[i]);
    }
    printf("test_pcache: PASS (%d seeds x %d ops)\n", SEEDS, OPS);
    return 0;
}
