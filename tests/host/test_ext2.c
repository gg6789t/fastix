/*
 * test_ext2.c - the ext2 driver (servers/vfsd/ext2_*.c) on a RAM disk under ASan+UBSan.
 * Images come from tools/ext2img.py (1, 2 and 4 KB blocks). 120 seeds of random writes,
 * truncates, renames and unlinks are checked against a model, with remounts and (odd seeds)
 * a tiny page cache that forces eviction and write-back. Also: the populated image, hard links
 * and unlinked-but-open files, directories, huge sparse files (triple indirect), ENOSPC, write
 * errors, mmap-style page writes into holes, and 200 damaged images (no crash, no leak).
 * After every clean unmount, `ext2img.py check` must find the disk consistent.
 */
#include <string.h>

#include <fastix/config.h>
#include <fastix/errno.h>

#include "../../servers/vfsd/ext2.h"
#include "../../servers/vfsd/pcache.h"
#include "ext2_disk.h"
#include "host_pcache.h"
#include "rng.h"

#define SEEDS        120u
#define OPS          400u
#define REMOUNT_EVRY 100u
#define CHECK_EVERY  4u /* run the Python checker after every 4th seed */
#define NFILES       16u
#define NDIRS        3u
#define MAXF         (600u * 1024u)
#define MAXW         9000u
#define SMALL_CACHE  32u
#define SMALL_PINNED 4u
#define BIG_CACHE    4096u
#define FUZZ_SEEDS   200u
#define FUZZ_BYTES   40u
#define FUZZ_AREA    (64u * 1024u)
#define WALK_MAX     64u
#define READ_MAX     (64u * 1024u)
#define MB           (1024u * 1024u)
#define NAME_LEN     64u

unsigned cur_seed, cur_step;
static uint64_t rs;
static struct image img[3]; /* 1, 2 and 4 KB blocks, empty */
static struct image pop[3]; /* the same, populated */
static const unsigned block_sizes[3] = { 1024u, 2048u, 4096u };
static const size_t image_sizes[3] = { 20u * MB, 40u * MB, 16u * MB };

/* ---- hosted shims for vfsd ---- */

static int host_page(void *ctx, void **out)
{
    (void)ctx;
    void *p = aligned_alloc(FASTIX_PAGE_SIZE, FASTIX_PAGE_SIZE);
    if (p == NULL) {
        return -FASTIX_ENOMEM;
    }
    memset(p, 0, FASTIX_PAGE_SIZE);
    *out = p; /* slab pages live until exit */
    return 0;
}

struct slab_provider vfs_page_provider(void)
{
    return (struct slab_provider){ host_page, NULL };
}

void vfs_now(struct fastix_timespec *ts)
{
    static int64_t t = 1700000000;
    ts->tv_sec = t++;
    ts->tv_nsec = 0;
}

static unsigned rnd(unsigned n)
{
    return (unsigned)(rng_next(&rs) % n);
}

/* ---- the model ---- */

static const char *const dir_path[NDIRS] = { "", "a", "a/b" };

struct mfile {
    bool used;
    unsigned dir;
    uint8_t *data; /* zero past size */
    size_t size;
};
static struct mfile files[NFILES];

static void file_path(unsigned i, char *out)
{
    unsigned d = files[i].dir;
    snprintf(out, NAME_LEN, "%s%sf%u", dir_path[d], d != 0 ? "/" : "", i);
}

static struct vnode *get(struct vnode *root, const char *path)
{
    struct vnode *v = NULL;
    if (path[0] == '\0') {
        vnode_get(root);
        return root;
    }
    CHECK(path_lookup(root, path, &v) == 0);
    return v;
}

static void verify_file(struct vnode *root, unsigned i)
{
    char p[NAME_LEN];
    file_path(i, p);
    struct vnode *v = get(root, p);
    CHECK((size_t)v->size == files[i].size);
    uint8_t *buf = NULL;
    CHECK(file_slurp(v, &buf) == (int64_t)files[i].size);
    CHECK(memcmp(buf, files[i].data, files[i].size) == 0);
    free(buf);
    vnode_put(v);
}

/* Entries of directory d other than . and .. */
static unsigned count_entries(struct vnode *root, unsigned d)
{
    struct vnode *dir = get(root, dir_path[d]);
    struct dir_entry e;
    unsigned n = 0;
    uint64_t cookie = 0;
    while (dir->ops->readdir(dir, cookie, &e) == 1) {
        CHECK(e.cookie > cookie);
        cookie = e.cookie;
        bool dots = (e.len == 1 && e.name[0] == '.') ||
                    (e.len == 2 && e.name[0] == '.' && e.name[1] == '.');
        n += dots ? 0u : 1u;
    }
    vnode_put(dir);
    return n;
}

static void verify_all(struct vnode *root)
{
    unsigned want[NDIRS] = { 2u, 1u, 0u }; /* lost+found and a; b */
    for (unsigned i = 0; i < NFILES; i++) {
        if (files[i].used) {
            verify_file(root, i);
            want[files[i].dir]++;
        }
    }
    for (unsigned d = 0; d < NDIRS; d++) {
        CHECK(count_entries(root, d) == want[d]);
    }
}

/* ---- random operations ---- */

static void op_write(struct vnode *root, unsigned i)
{
    struct mfile *f = &files[i];
    char p[NAME_LEN];
    struct vnode *v = NULL;
    if (!f->used) {
        f->dir = rnd(NDIRS);
        file_path(i, p);
        CHECK(path_create(root, p, FASTIX_S_IFREG | 0644u, NULL, &v) == 0);
        f->used = true;
        f->size = 0;
    } else {
        file_path(i, p);
        v = get(root, p);
    }
    size_t off = rnd(MAXF);
    size_t len = 1u + rnd(MAXW);
    len = len < MAXF - off ? len : MAXF - off;
    for (size_t k = 0; k < len; k++) {
        f->data[off + k] = (uint8_t)rng_next(&rs);
    }
    CHECK(v->ops->write(v, off, f->data + off, len) == (int64_t)len);
    f->size = off + len > f->size ? off + len : f->size;
    vnode_put(v);
}

static void op_truncate(struct vnode *root, unsigned i)
{
    struct mfile *f = &files[i];
    char p[NAME_LEN];
    file_path(i, p);
    struct vnode *v = get(root, p);
    size_t size = rnd(MAXF);
    CHECK(v->ops->truncate(v, size) == 0);
    if (size < f->size) {
        memset(f->data + size, 0, f->size - size);
    }
    f->size = size;
    vnode_put(v);
}

static void op_unlink(struct vnode *root, unsigned i)
{
    char p[NAME_LEN];
    file_path(i, p);
    CHECK(path_unlink(root, p) == 0);
    memset(files[i].data, 0, files[i].size);
    files[i].used = false;
}

/* Moves file i to slot j (another name, maybe another directory), replacing j if used. */
static void op_rename(struct vnode *root, unsigned i, unsigned j)
{
    char op[NAME_LEN], np[NAME_LEN];
    file_path(i, op);
    unsigned old_dir = files[i].dir;
    unsigned new_dir = files[j].used ? files[j].dir : rnd(NDIRS);
    files[j].dir = new_dir;
    file_path(j, np);
    struct vnode *od = get(root, dir_path[old_dir]), *nd = get(root, dir_path[new_dir]);
    const char *on = strrchr(op, '/') != NULL ? strrchr(op, '/') + 1 : op;
    const char *nn = strrchr(np, '/') != NULL ? strrchr(np, '/') + 1 : np;
    CHECK(od->ops->rename(od, on, strlen(on), nd, nn, strlen(nn)) == 0);
    vnode_put(od);
    vnode_put(nd);
    uint8_t *spare = files[j].data;
    memset(spare, 0, files[j].used ? files[j].size : 0u);
    files[j] = (struct mfile){ true, new_dir, files[i].data, files[i].size };
    files[i] = (struct mfile){ .data = spare };
}

/* Unmounts (optionally running the checker) and mounts again; random runs then compare
 * everything with the model. */
static struct vnode *remount(struct vnode *root, bool check, bool model)
{
    fs_umount(root);
    CHECK(pcache_stats().dirty_pages == 0);
    if (check) {
        CHECK(disk_consistent());
    }
    int err = 0;
    root = fs_mount_disk(&err);
    CHECK(root != NULL);
    if (model) {
        verify_all(root);
    }
    return root;
}

static void random_step(struct vnode **root)
{
    unsigned i = rnd(NFILES), j = rnd(NFILES), what = rnd(10);
    if (!files[i].used || what < 5) {
        op_write(*root, i);
    } else if (what < 7) {
        op_truncate(*root, i);
    } else if (what < 8) {
        op_unlink(*root, i);
    } else if (what < 9 && i != j) {
        op_rename(*root, i, j);
    } else {
        verify_file(*root, i);
    }
    if ((cur_step + 1u) % REMOUNT_EVRY == 0) {
        *root = remount(*root, false, true);
    }
}

static void model_reset(void)
{
    for (unsigned i = 0; i < NFILES; i++) {
        if (files[i].data == NULL) {
            files[i].data = calloc(MAXF, 1);
            CHECK(files[i].data != NULL);
        }
        memset(files[i].data, 0, MAXF);
        files[i].used = false;
        files[i].size = 0;
    }
}

/* Mounts a fresh copy of `im` with a big or tiny page cache. */
static struct vnode *fresh(const struct image *im, bool small)
{
    CHECK(pcache_stats().live_pages == 0);
    if (small) {
        host_pcache_init_limit(SMALL_CACHE, SMALL_PINNED);
    } else {
        host_pcache_init_limit(BIG_CACHE, BIG_CACHE);
    }
    disk_load(im);
    int err = 0;
    struct vnode *root = fs_mount_disk(&err);
    CHECK(root != NULL);
    return root;
}

static void finish(struct vnode *root, bool check)
{
    fs_umount(root);
    CHECK(pcache_stats().dirty_pages == 0);
    if (check) {
        CHECK(disk_consistent());
    }
    disk_load(&img[0]); /* drops the old disk's cached pages */
    CHECK(pcache_stats().live_pages == 0);
}

static void run_seed(unsigned seed)
{
    cur_seed = seed;
    rs = seed * 0x9E3779B97F4A7C15ULL + 1u;
    model_reset();
    struct vnode *root = fresh(&img[seed % 3u], seed % 2u == 1u);
    struct vnode *dir = NULL;
    CHECK(path_create(root, "a", FASTIX_S_IFDIR | 0755u, NULL, &dir) == 0);
    vnode_put(dir);
    CHECK(path_create(root, "a/b", FASTIX_S_IFDIR | 0755u, NULL, &dir) == 0);
    vnode_put(dir);
    for (cur_step = 0; cur_step < OPS; cur_step++) {
        random_step(&root);
    }
    verify_all(root);
    finish(root, seed % CHECK_EVERY == 0);
}

/* ---- targeted tests ---- */

static void t_populated(unsigned k)
{
    cur_seed = 1000u + k;
    struct vnode *root = fresh(&pop[k], k == 0);
    struct vnode *v = get(root, "hello.txt");
    uint8_t *buf = NULL;
    CHECK(file_slurp(v, &buf) == 20 && memcmp(buf, "hello from the host\n", 20) == 0);
    free(buf);
    vnode_put(v);
    v = get(root, "data/indirect.bin");
    CHECK(file_slurp(v, &buf) == 300 * 1024);
    for (size_t i = 0; i < 300u * 1024u; i++) {
        CHECK(buf[i] == (uint8_t)((i * 31u + 7u) & 0xFFu));
    }
    free(buf);
    vnode_put(v);
    char t[FASTIX_PATH_MAX];
    size_t n = 0;
    v = get(root, "data/fast-link");
    CHECK(v->ops->readlink(v, t, sizeof(t), &n) == 0 && n == 12 &&
          memcmp(t, "indirect.bin", 12) == 0);
    vnode_put(v);
    v = get(root, "data/slow-link");
    CHECK(v->ops->readlink(v, t, sizeof(t), &n) == 0 && n == 112 && memcmp(t, "/data/xx", 8) == 0);
    vnode_put(v);
    finish(root, true);
}

/* Hard links, an unlinked file that stays usable while open, and its space coming back. */
static void t_links(void)
{
    cur_seed = 2000u;
    struct vnode *root = fresh(&img[0], false);
    struct ext2_fs *fs = E(root)->fs;
    uint32_t free0 = fs->free_blocks, ifree0 = fs->free_inodes;
    struct vnode *f = NULL;
    CHECK(path_create(root, "f", FASTIX_S_IFREG | 0644u, NULL, &f) == 0);
    CHECK(f->ops->write(f, 0, "abc", 3) == 3);
    CHECK(root->ops->link(root, "g", 1, f) == 0 && f->nlink == 2);
    CHECK(root->ops->link(root, "g", 1, f) == -FASTIX_EEXIST);
    CHECK(path_unlink(root, "f") == 0 && f->nlink == 1);
    CHECK(path_unlink(root, "g") == 0 && f->nlink == 0);
    CHECK(path_lookup(root, "g", &(struct vnode *){ NULL }) == -FASTIX_ENOENT);
    CHECK(f->ops->write(f, 100000, "xyz", 3) == 3); /* still writable while open */
    char buf[3];
    CHECK(f->ops->read(f, 100000, buf, 3) == 3 && memcmp(buf, "xyz", 3) == 0);
    CHECK(fs->free_inodes == ifree0 - 1u);
    vnode_put(f); /* last reference: blocks and inode are freed */
    CHECK(fs->free_blocks == free0 && fs->free_inodes == ifree0);
    finish(root, true);
}

static void t_dirs(void)
{
    cur_seed = 3000u;
    struct vnode *root = fresh(&img[0], true);
    struct vnode *v = NULL;
    uint32_t nl = root->nlink;
    CHECK(path_create(root, "x", FASTIX_S_IFDIR | 0755u, NULL, &v) == 0 && v->nlink == 2);
    vnode_put(v);
    CHECK(root->nlink == nl + 1u);
    CHECK(path_create(root, "x/y", FASTIX_S_IFDIR | 0755u, NULL, &v) == 0);
    vnode_put(v);
    char name[NAME_LEN];
    for (unsigned i = 0; i < 300u; i++) { /* several directory blocks */
        snprintf(name, sizeof(name), "x/y/file-with-a-longish-name-%u", i);
        CHECK(path_create(root, name, FASTIX_S_IFREG | 0644u, NULL, &v) == 0);
        vnode_put(v);
    }
    struct vnode *x = get(root, "x"), *y = get(root, "x/y");
    CHECK(x->nlink == 3 && !y->ops->dir_empty(y) && y->size > 1024);
    const char *dn = NULL;
    size_t dl = 0;
    CHECK(y->ops->dir_name(y, &dn, &dl) == 0 && dl == 1 && dn[0] == 'y');
    CHECK(x->ops->rename(x, "y", 1, root, "z", 1) == 0); /* across parents: ".." follows */
    struct vnode *p = y->ops->parent(y);
    CHECK(p == root && x->nlink == 2 && root->nlink == nl + 2u);
    vnode_put(p);
    for (unsigned i = 0; i < 300u; i++) {
        snprintf(name, sizeof(name), "z/file-with-a-longish-name-%u", i);
        CHECK(path_unlink(root, name) == 0);
    }
    CHECK(y->ops->dir_empty(y));
    vnode_put(y);
    vnode_put(x);
    CHECK(path_unlink(root, "z") == 0 && root->nlink == nl + 1u);
    CHECK(path_unlink(root, "x") == 0 && root->nlink == nl);
    finish(root, true);
}

/* Bytes far out (triple indirect) read back; holes read as zeros; truncate frees it all. */
static void t_huge(unsigned k)
{
    cur_seed = 4000u + k;
    struct vnode *root = fresh(&img[k], k == 0);
    struct ext2_fs *fs = E(root)->fs;
    uint32_t free0 = fs->free_blocks;
    uint64_t p = fs->bs / 4u;
    uint64_t tind = (12u + p + p * p) * (uint64_t)fs->bs; /* first triple-indirect byte */
    struct vnode *f = NULL;
    CHECK(path_create(root, "huge", FASTIX_S_IFREG | 0644u, NULL, &f) == 0);
    CHECK(f->ops->write(f, tind + 5u, "far", 3) == 3);
    CHECK(f->ops->write(f, fs->max_size - 2u, "ab", 2) == 2);
    CHECK(f->ops->write(f, fs->max_size, "c", 1) == -FASTIX_EFBIG);
    vnode_put(f);
    root = remount(root, true, false);
    fs = E(root)->fs;
    f = get(root, "huge");
    char buf[8];
    CHECK(f->ops->read(f, tind + 3u, buf, 6) == 6 && memcmp(buf, "\0\0far\0", 6) == 0);
    CHECK(f->ops->read(f, fs->max_size - 2u, buf, 8) == 2 && memcmp(buf, "ab", 2) == 0);
    CHECK((uint64_t)f->size == fs->max_size);
    CHECK(f->ops->truncate(f, tind + 6u) == 0);
    CHECK(f->ops->read(f, tind + 5u, buf, 8) == 1 && buf[0] == 'f');
    CHECK(f->ops->truncate(f, 0) == 0 && E(f)->iblocks == 0);
    CHECK(fs->free_blocks == free0);
    vnode_put(f);
    finish(root, true);
}

/* Filling the disk gives a short write, then -ENOSPC; deleting brings the space back. */
static void t_enospc(void)
{
    cur_seed = 5000u;
    struct vnode *root = fresh(&img[0], true);
    struct ext2_fs *fs = E(root)->fs;
    uint32_t free0 = fs->free_blocks;
    struct vnode *f = NULL;
    CHECK(path_create(root, "big", FASTIX_S_IFREG | 0644u, NULL, &f) == 0);
    static uint8_t chunk[64u * 1024u];
    memset(chunk, 0x5A, sizeof(chunk));
    uint64_t off = 0;
    int64_t n;
    while ((n = f->ops->write(f, off, chunk, sizeof(chunk))) == (int64_t)sizeof(chunk)) {
        off += sizeof(chunk);
    }
    CHECK(n >= 0 || n == -FASTIX_ENOSPC);
    off += n > 0 ? (uint64_t)n : 0u;
    CHECK(fs->free_blocks == 0 && (uint64_t)f->size == off);
    CHECK(f->ops->write(f, off, chunk, 1) == -FASTIX_ENOSPC);
    CHECK(path_create(root, "dir", FASTIX_S_IFDIR | 0755u, NULL, &(struct vnode *){ NULL }) ==
          -FASTIX_ENOSPC);
    vnode_put(f);
    root = remount(root, true, false);
    f = get(root, "big");
    CHECK((uint64_t)f->size == off);
    uint8_t last = 0;
    CHECK(f->ops->read(f, off - 1u, &last, 1) == 1 && last == 0x5A);
    vnode_put(f);
    CHECK(path_unlink(root, "big") == 0);
    CHECK(E(root)->fs->free_blocks == free0);
    finish(root, true);
}

/* Write errors are reported by sync and nothing is lost once the disk works again. */
static void t_write_errors(void)
{
    cur_seed = 6000u;
    struct vnode *root = fresh(&img[1], false);
    struct vnode *f = NULL;
    CHECK(path_create(root, "e", FASTIX_S_IFREG | 0644u, NULL, &f) == 0);
    CHECK(f->ops->write(f, 0, "keep me", 7) == 7);
    disk_fail_writes(true);
    CHECK(root->ops->sync_fs(root) == -FASTIX_EIO);
    disk_fail_writes(false);
    CHECK(root->ops->sync_fs(root) == 0);
    vnode_put(f);
    root = remount(root, true, false);
    f = get(root, "e");
    char buf[8];
    CHECK(f->ops->read(f, 0, buf, 8) == 7 && memcmp(buf, "keep me", 7) == 0);
    vnode_put(f);
    finish(root, true);
}

/* What vfsd does on a shared-mapping write fault into a hole (fs_file.c fs_mmap_fault). */
static void t_mkwrite(unsigned k)
{
    cur_seed = 7000u + k;
    struct vnode *root = fresh(&img[k], true);
    struct vnode *f = NULL;
    CHECK(path_create(root, "m", FASTIX_S_IFREG | 0644u, NULL, &f) == 0);
    CHECK(f->ops->truncate(f, 3u * FASTIX_PAGE_SIZE + 100u) == 0); /* all holes */
    for (uint64_t pg = 0; pg < 4u; pg++) {
        struct pc_page *page = NULL;
        CHECK(pcache_get_page(f, pg, false, false, &page) == 0);
        pcache_pin(page);
        CHECK(f->ops->page_mkwrite(f, pg) == 0);
        pcache_unpin(page);
        pcache_mark_dirty(page);
        memset(page->data, (int)('A' + pg), FASTIX_PAGE_SIZE); /* also past the end */
    }
    CHECK(f->ops->truncate(f, 3u * FASTIX_PAGE_SIZE + 200u) == 0); /* bytes past 100 stay 0 */
    vnode_put(f);
    root = remount(root, true, false);
    f = get(root, "m");
    uint8_t buf[200];
    CHECK(f->ops->read(f, 3u * FASTIX_PAGE_SIZE, buf, 200) == 200);
    CHECK(buf[0] == 'D' && buf[99] == 'D' && buf[100] == 0 && buf[199] == 0);
    CHECK(f->ops->read(f, 4096u + 17u, buf, 1) == 1 && buf[0] == 'B');
    vnode_put(f);
    finish(root, true);
}

/* ---- damaged images ---- */

/* Reads everything reachable (bounded) and tries a few changes; errors are fine. */
static void fuzz_walk(struct vnode *root)
{
    struct vnode *stack[WALK_MAX];
    unsigned n = 0, seen = 0;
    vnode_get(root);
    stack[n++] = root;
    static uint8_t buf[READ_MAX];
    while (n > 0) {
        struct vnode *d = stack[--n];
        struct dir_entry e;
        uint64_t cookie = 0;
        while (seen < WALK_MAX * 4u && d->ops->readdir(d, cookie, &e) == 1 && e.cookie > cookie) {
            cookie = e.cookie;
            seen++;
            struct vnode *c = NULL;
            if ((e.len == 1 && e.name[0] == '.') ||
                (e.len == 2 && e.name[0] == '.' && e.name[1] == '.') ||
                d->ops->lookup(d, e.name, e.len, &c) != 0) {
                continue;
            }
            size_t got = 0;
            if (vnode_is_reg(c)) {
                (void)c->ops->read(c, 0, buf, sizeof(buf));
            } else if (vnode_is_lnk(c)) {
                (void)c->ops->readlink(c, (char *)buf, sizeof(buf), &got);
            }
            if (vnode_is_dir(c) && n < WALK_MAX && c != d) {
                stack[n++] = c;
            } else {
                vnode_put(c);
            }
        }
        vnode_put(d);
    }
}

static void fuzz_changes(struct vnode *root)
{
    struct vnode *f = NULL;
    if (path_create(root, "new", FASTIX_S_IFREG | 0644u, NULL, &f) == 0) {
        (void)f->ops->write(f, 0, "data", 4);
        (void)f->ops->truncate(f, 1);
        vnode_put(f);
        (void)path_unlink(root, "new");
    }
    (void)root->ops->sync_fs(root);
}

static void t_fuzz(unsigned seed)
{
    cur_seed = 8000u + seed;
    rs = seed + 77u;
    CHECK(pcache_stats().live_pages == 0);
    host_pcache_init_limit(seed % 2u ? SMALL_CACHE : BIG_CACHE, SMALL_PINNED);
    disk_load(&pop[seed % 3u]);
    uint8_t *b = disk_bytes();
    for (unsigned i = 0; i < FUZZ_BYTES; i++) {
        b[1024u + rnd(FUZZ_AREA)] ^= (uint8_t)(1u + rnd(255));
    }
    int err = 0;
    struct vnode *root = fs_mount_disk(&err);
    if (root != NULL) {
        fuzz_walk(root);
        fuzz_changes(root);
        fs_umount(root);
    } else {
        CHECK(err < 0);
    }
    disk_load(&img[0]);
    CHECK(pcache_stats().live_pages == 0);
}

static void t_statfs_setattr(unsigned k)
{
    cur_seed = 7500u + k;
    struct vnode *root = fresh(&img[k], false);
    CHECK(root->ops->statfs != NULL && root->ops->setattr != NULL);
    struct fastix_statfs sf1 = { 0 }, sf2 = { 0 };
    CHECK(root->ops->statfs(root, &sf1) == 0);
    CHECK(sf1.f_type == FASTIX_EXT2_SUPER_MAGIC && sf1.f_bsize == block_sizes[k] &&
          sf1.f_blocks > 0 && sf1.f_bfree > 0 && sf1.f_files > 0 && sf1.f_ffree > 0);
    struct vnode *f = NULL;
    CHECK(path_create(root, "meta", FASTIX_S_IFREG | 0644u, NULL, &f) == 0);
    CHECK(f->ops->write(f, 0, "hello", 5) == 5);
    f->uid = 1234u;
    f->gid = 5678u;
    f->mode = FASTIX_S_IFREG | 0750u;
    f->atime.tv_sec = 1711111111;
    f->mtime.tv_sec = 1722222222;
    CHECK(f->ops->setattr(f) == 0);
    CHECK(root->ops->statfs(root, &sf2) == 0 && sf2.f_ffree == sf1.f_ffree - 1u &&
          sf2.f_bfree < sf1.f_bfree);
    vnode_put(f);
    root = remount(root, true, false);
    CHECK(path_lookup(root, "meta", &f) == 0);
    CHECK(f->uid == 1234u && f->gid == 5678u && (f->mode & 07777u) == 0750u &&
          f->atime.tv_sec == 1711111111 && f->mtime.tv_sec == 1722222222);
    vnode_put(f);
    finish(root, true);
}

int main(void)
{
    host_pcache_init();
    ext2_module_init();
    for (unsigned k = 0; k < 3u; k++) {
        image_make(&img[k], image_sizes[k], block_sizes[k], false);
        image_make(&pop[k], image_sizes[k], block_sizes[k], true);
    }
    disk_load(&img[0]);
    for (unsigned k = 0; k < 3u; k++) {
        t_populated(k);
        t_huge(k);
        t_mkwrite(k);
        t_statfs_setattr(k);
    }
    t_links();
    t_dirs();
    t_enospc();
    t_write_errors();
    for (unsigned s = 0; s < SEEDS; s++) {
        run_seed(s);
    }
    for (unsigned s = 0; s < FUZZ_SEEDS; s++) {
        t_fuzz(s);
    }
    printf("test_ext2: OK (%u seeds x %u ops, %u damaged images)\n", SEEDS, OPS, FUZZ_SEEDS);
    return 0;
}
