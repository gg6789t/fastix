/*
 * test_cpio.c - host unit and 200-seed fuzz tests for libos/cpio and vfsd/cpiofs:
 * verifies newc parsing, path normalization, hardlinks, symlinks, tmpfs unpacking,
 * zero leaks on both valid and malformed archives, and random byte-corruption safety.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <libos/cpio.h>

#include "../../servers/vfsd/cpiofs.h"
#include "../../servers/vfsd/namei.h"
#include "../../servers/vfsd/tmpfs.h"
#include "rng.h"
#include "host_pcache.h"

#define SEEDS     200
#define MUTATIONS 1000
#define ARCH_CAP  16384

static unsigned cur_seed, cur_op;

#define CHECK(c)                                                                                 \
    do {                                                                                         \
        if (!(c)) {                                                                              \
            fprintf(stderr, "test_cpio: seed %u op %u failed: %s (line %d)\n", cur_seed, cur_op, \
                    #c, __LINE__);                                                               \
            exit(1);                                                                             \
        }                                                                                        \
    } while (0)

/* ---- hosted shims for vfsd ---- */

static void *pages[4096];
static size_t n_pages;

static int host_page(void *ctx, void **out)
{
    (void)ctx;
    void *p = aligned_alloc(FASTIX_PAGE_SIZE, FASTIX_PAGE_SIZE);
    if (p == NULL || n_pages == sizeof(pages) / sizeof(pages[0])) {
        free(p);
        return -FASTIX_ENOMEM;
    }
    memset(p, 0, FASTIX_PAGE_SIZE);
    pages[n_pages++] = p;
    *out = p;
    return 0;
}

struct slab_provider vfs_page_provider(void)
{
    return (struct slab_provider){ host_page, NULL };
}

void vfs_now(struct fastix_timespec *ts)
{
    static int64_t t = 1000;
    *ts = (struct fastix_timespec){ ++t, 0 };
}

/* ---- minimal newc CPIO builder ---- */

struct cpio_buf {
    uint8_t data[ARCH_CAP];
    size_t len;
};

static void pad4(struct cpio_buf *b)
{
    while ((b->len & 3u) != 0) {
        CHECK(b->len < ARCH_CAP);
        b->data[b->len++] = 0;
    }
}

static void add_entry(struct cpio_buf *b, const char *name, uint32_t mode, uint32_t uid,
                      uint32_t gid, uint32_t ino, uint32_t nlink, const void *payload,
                      uint32_t size)
{
    size_t namesize = strlen(name) + 1u;
    CHECK(b->len + 110u + namesize + 4u + size + 4u <= ARCH_CAP);
    char hdr[111];
    int n = snprintf(hdr, sizeof(hdr), "070701%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X",
                     ino, mode, uid, gid, nlink, 0u, size, 0u, 0u, 0u, 0u, (unsigned)namesize, 0u);
    CHECK(n == 110);
    memcpy(b->data + b->len, hdr, 110);
    b->len += 110;
    memcpy(b->data + b->len, name, namesize);
    b->len += namesize;
    pad4(b);
    if (size > 0) {
        memcpy(b->data + b->len, payload, size);
        b->len += size;
        pad4(b);
    }
}

static void finish_archive(struct cpio_buf *b)
{
    add_entry(b, "TRAILER!!!", 0, 0, 0, 0, 1, NULL, 0);
}

static void build_sample(struct cpio_buf *b)
{
    b->len = 0;
    add_entry(b, ".", FASTIX_S_IFDIR | 0755u, 0, 0, 1, 2, NULL, 0);
    add_entry(b, "./bin", FASTIX_S_IFDIR | 0755u, 0, 0, 2, 2, NULL, 0);
    add_entry(b, "./bin/hello", FASTIX_S_IFREG | 0755u, 0, 0, 3, 1, "HELLO-ELF", 9);
    /* File whose parent dir ("etc/sub") wasn't explicitly listed first. */
    add_entry(b, "etc/sub/msg", FASTIX_S_IFREG | 0644u, 10, 20, 4, 1, "fastix\n", 7);
    /* Symlink. */
    add_entry(b, "bin/hi", FASTIX_S_IFLNK | 0777u, 0, 0, 5, 1, "hello", 5);
    /* Hardlink pair (newc deferred payload: first has size 0, second carries bytes). */
    add_entry(b, "bin/hard1", FASTIX_S_IFREG | 0640u, 0, 0, 99, 2, NULL, 0);
    add_entry(b, "bin/hard2", FASTIX_S_IFREG | 0640u, 0, 0, 99, 2, "SHARED-DATA", 11);
    finish_archive(b);
}

static void test_boot_mount(struct vnode *root, const struct cred *cr)
{
    struct vnode *dir = NULL;
    struct vnode *bin = NULL;
    CHECK(root->ops->create(root, "bin", 3, FASTIX_S_IFDIR | 0755u, cr, NULL, 0, &dir) == 0);
    CHECK(tmpfs_new(FASTIX_PAGE_SIZE, 0755u, cr, &bin) == 0);
    CHECK(vfs_mount(dir, bin) == 0);
    struct cpio_buf b = { .len = 0 };
    add_entry(&b, "bin", FASTIX_S_IFDIR | 0555u, 0, 0, 1, 2, NULL, 0);
    add_entry(&b, "bin/tool", FASTIX_S_IFREG | 0755u, 0, 0, 2, 2, "x", 1);
    add_entry(&b, "alias", FASTIX_S_IFREG | 0755u, 0, 0, 2, 2, NULL, 0);
    finish_archive(&b);
    CHECK(cpio_unpack(root, b.data, b.len) == -FASTIX_EXDEV);
    CHECK((bin->mode & 0777u) == 0555u && (dir->mode & 0777u) == 0755u);
    struct vnode *tool = NULL;
    CHECK(bin->ops->lookup(bin, "tool", 4, &tool) == 0 && tool->mnt == bin->mnt);
    vnode_put(tool);
    vnode_get(bin);
    CHECK(vfs_umount(bin) == 0);
    vnode_put(dir);
    CHECK(root->ops->unlink(root, "bin", 3) == 0);
    CHECK(tmpfs_stats().nodes == 1 && tmpfs_stats().pages == 0);
}

static void test_parse_and_unpack(void)
{
    struct cpio_buf arch;
    build_sample(&arch);

    /* cpio_find normalizes leading '/' and "./". */
    struct cpio_entry e;
    CHECK(cpio_find(arch.data, arch.len, "/bin/hello", &e) == 0);
    CHECK(e.size == 9 && memcmp(e.data, "HELLO-ELF", 9) == 0);
    CHECK(cpio_find(arch.data, arch.len, "./etc/sub/msg", &e) == 0);
    CHECK(e.uid == 10 && e.gid == 20 && e.size == 7);
    CHECK(cpio_find(arch.data, arch.len, "bin/missing", &e) == -FASTIX_ENOENT);

    /* Unpack into a mounted tmpfs and verify every unpacked file, symlink, and hardlink. */
    struct cred root_cr = { .uid = 0, .gid = 0 };
    struct vnode *root = NULL;
    struct mount *m = NULL;
    CHECK(tmpfs_new(1ULL << 20, 0755u, &root_cr, &root) == 0);
    CHECK(vfs_mount_root(root, &m) == 0);
    test_boot_mount(root, &root_cr);

    struct vnode *sub = NULL;
    CHECK(root->ops->create(root, "unp", 3, FASTIX_S_IFDIR | 0755u, &root_cr, NULL, 0, &sub) == 0);
    struct vnode *troot = NULL;
    CHECK(tmpfs_new(1ULL << 20, 0755u, &root_cr, &troot) == 0);
    CHECK(vfs_mount(sub, troot) == 0);
    CHECK(cpio_unpack(troot, arch.data, arch.len) == 0);

    struct walk w;
    char buf[64];
    CHECK(vfs_walk(&root_cr, troot, troot, "/bin/hello", WALK_FOLLOW, &w) == 0);
    CHECK((w.v->mode & 0777u) == 0755u && w.v->size == 9);
    CHECK(w.v->ops->read(w.v, 0, buf, sizeof(buf)) == 9 && memcmp(buf, "HELLO-ELF", 9) == 0);
    walk_done(&w);

    /* Symlink bin/hi -> hello resolves to the same vnode. */
    CHECK(vfs_walk(&root_cr, troot, troot, "/bin/hi", WALK_FOLLOW, &w) == 0);
    CHECK(w.v->size == 9 && w.v->ops->read(w.v, 0, buf, sizeof(buf)) == 9);
    CHECK(memcmp(buf, "HELLO-ELF", 9) == 0);
    walk_done(&w);

    /* Hardlinks share the same inode and deferred payload. */
    struct walk w2;
    CHECK(vfs_walk(&root_cr, troot, troot, "/bin/hard1", WALK_FOLLOW, &w) == 0);
    CHECK(vfs_walk(&root_cr, troot, troot, "/bin/hard2", WALK_FOLLOW, &w2) == 0);
    CHECK(w.v == w2.v && w.v->nlink == 2 && w.v->size == 11);
    CHECK(w.v->ops->read(w.v, 0, buf, sizeof(buf)) == 11 && memcmp(buf, "SHARED-DATA", 11) == 0);
    walk_done(&w);
    walk_done(&w2);

    /* Auto-created parent dir etc/sub/msg with uid/gid preserved. */
    CHECK(vfs_walk(&root_cr, troot, troot, "/etc/sub/msg", WALK_FOLLOW, &w) == 0);
    CHECK(w.v->uid == 10 && w.v->gid == 20 && w.v->size == 7);
    walk_done(&w);

    /* Unmount proves 0 leaked vnode references in the unpacked tmpfs. */
    vnode_get(troot);
    CHECK(vfs_umount(troot) == 0);
    vnode_put(sub);
    CHECK(root->ops->unlink(root, "unp", 3) == 0);

    /* Reject ".." traversal in archive. */
    struct cpio_buf bad = { .len = 0 };
    add_entry(&bad, "bin/../escape", FASTIX_S_IFREG | 0644u, 0, 0, 1, 1, "x", 1);
    finish_archive(&bad);
    size_t cur = 0;
    CHECK(cpio_next(bad.data, bad.len, &cur, &e) == -FASTIX_EINVAL);

    /* Reject truncated archive. */
    CHECK(cpio_find(arch.data, arch.len - 5, "bin/hello", &e) == 0);
    CHECK(cpio_find(arch.data, arch.len - 5, "bin/missing", &e) == -FASTIX_EINVAL);
    CHECK(cpio_unpack(root, bad.data, bad.len) == -FASTIX_EINVAL);
    CHECK(tmpfs_stats().nodes == 1 && tmpfs_stats().pages == 0);
}

static void test_fuzz(void)
{
    struct cpio_buf sample;
    build_sample(&sample);
    uint8_t buf[ARCH_CAP];

    for (cur_seed = 1; cur_seed <= SEEDS; cur_seed++) {
        uint64_t rng = cur_seed;
        for (cur_op = 0; cur_op < MUTATIONS; cur_op++) {
            size_t len = (size_t)rng_range(&rng, 0, sample.len);
            memcpy(buf, sample.data, len);
            if (len > 0) {
                unsigned flips = (unsigned)rng_range(&rng, 1, 6);
                for (unsigned f = 0; f < flips; f++) {
                    buf[rng_range(&rng, 0, len - 1)] = (uint8_t)rng_next(&rng);
                }
            }
            size_t cursor = 0;
            struct cpio_entry e;
            for (unsigned guard = 0; guard < 256; guard++) {
                int r = cpio_next(buf, len, &cursor, &e);
                if (r <= 0) {
                    break;
                }
                CHECK(cursor <= len);
                CHECK(e.data >= buf && (size_t)(e.data - buf) + e.size <= len);
                CHECK(e.name[e.name_len] == '\0');
            }
        }
    }
}

int main(void)
{
    host_pcache_init();
    tmpfs_module_init();
    test_parse_and_unpack();
    test_fuzz();
    for (size_t i = 0; i < n_pages; i++) {
        free(pages[i]);
    }
    printf("test_cpio: parse/unpack/hardlink/symlink/leak + %d seeds x %d fuzz mutations passed\n",
           SEEDS, MUTATIONS);
    return 0;
}
