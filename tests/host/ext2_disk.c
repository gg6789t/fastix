/* ext2_disk.c - RAM-disk block device and mount helpers for test_ext2.c (see ext2_disk.h). */
#include <string.h>

#include <fastix/config.h>
#include <fastix/errno.h>

#include "../../servers/vfsd/ext2.h"
#include "../../servers/vfsd/pcache.h"
#include "ext2_disk.h"

#define PAGE   FASTIX_PAGE_SIZE
#define SECTOR FASTIX_BLK_SECTOR_SIZE
#define CMD    1024

static struct {
    struct vnode v;
    uint8_t *bytes;
    size_t size;
    bool fail;
} disk;
static struct mount dev_mnt = { .id = 1, .fs_type = "devfs" };
static struct mount fs_mnt;

static int d_readpage(struct vnode *v, uint64_t idx, uint32_t pc_id, void *buf)
{
    (void)v;
    (void)pc_id;
    CHECK((idx + 1u) * PAGE <= disk.size);
    memcpy(buf, disk.bytes + idx * PAGE, PAGE);
    return 0;
}

static int d_writepage(struct vnode *v, uint64_t idx, uint32_t pc_id, const void *buf,
                       uint8_t sects)
{
    (void)v;
    (void)pc_id;
    CHECK((idx + 1u) * PAGE <= disk.size && sects != 0);
    if (disk.fail) {
        return -FASTIX_EIO;
    }
    for (unsigned s = 0; s < PCACHE_SECTS; s++) { /* only the changed sectors, like devfs */
        if (sects & (1u << s)) {
            memcpy(disk.bytes + idx * PAGE + s * SECTOR, (const uint8_t *)buf + s * SECTOR, SECTOR);
        }
    }
    return 0;
}

static const struct vnode_ops disk_ops = { .readpage = d_readpage, .writepage = d_writepage };

static int d_xfer(void *ctx, uint32_t pc_id, uint8_t *page, uint32_t frame_off, uint64_t sector,
                  uint32_t count, bool write)
{
    (void)ctx;
    (void)pc_id;
    CHECK(count >= 1u && count <= PCACHE_SECTS && frame_off % SECTOR == 0);
    CHECK(frame_off + count * SECTOR <= PAGE);
    CHECK((sector + count) * SECTOR <= disk.size);
    if (write && disk.fail) {
        return -FASTIX_EIO;
    }
    uint8_t *d = disk.bytes + sector * SECTOR;
    if (write) {
        memcpy(d, page + frame_off, count * SECTOR);
    } else {
        memcpy(page + frame_off, d, count * SECTOR);
    }
    return 0;
}

static int d_flush(void *ctx)
{
    (void)ctx;
    return disk.fail ? -FASTIX_EIO : 0;
}

uint8_t *disk_bytes(void)
{
    return disk.bytes;
}

size_t disk_size(void)
{
    return disk.size;
}

void disk_fail_writes(bool fail)
{
    disk.fail = fail;
}

static void run(const char *cmd)
{
    if (system(cmd) != 0) {
        fprintf(stderr, "test_ext2: command failed: %s\n", cmd);
        exit(1);
    }
}

void image_make(struct image *img, size_t size, unsigned block_size, bool populate)
{
    char path[CMD], cmd[CMD];
    snprintf(path, sizeof(path), "%s/ext2_%u_%zu_%d.img", FASTIX_TEST_TMP, block_size, size,
             populate ? 1 : 0);
    snprintf(cmd, sizeof(cmd), "%s %s mkfs %s --size %zu --block-size %u %s", FASTIX_PYTHON,
             FASTIX_EXT2IMG, path, size, block_size, populate ? "--populate" : "");
    run(cmd);
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    img->bytes = malloc(size);
    CHECK(img->bytes != NULL && fread(img->bytes, 1, size, f) == size);
    img->size = size;
    fclose(f);
}

void disk_load(const struct image *img)
{
    if (disk.v.use_pcache) {
        pcache_drop_vnode(&disk.v); /* a new disk: nothing cached may survive */
    }
    free(disk.bytes);
    disk.bytes = malloc(img->size);
    CHECK(disk.bytes != NULL);
    memcpy(disk.bytes, img->bytes, img->size);
    disk.size = img->size;
    disk.fail = false;
    disk.v = (struct vnode){ .ino = 1, .mode = FASTIX_S_IFBLK | 0600u, .ops = &disk_ops };
    disk.v.size = (int64_t)img->size;
    disk.v.mnt = &dev_mnt;
    disk.v.refs = 1;
    dev_mnt.refs = 1;
    pcache_vnode_init(&disk.v, false);
}

struct vnode *fs_mount_disk(int *err)
{
    struct blk_io io = { d_xfer, d_flush, NULL, disk.size / SECTOR };
    struct vnode *root = NULL;
    *err = ext2_mount(&disk.v, &io, &root);
    if (*err != 0) {
        CHECK(dev_mnt.refs == 1 && ext2_live_nodes() == 0);
        return NULL;
    }
    fs_mnt = (struct mount){ .id = 2, .root = root, .fs_type = "ext2" };
    fs_mnt.refs = root->refs;
    root->mnt = &fs_mnt;
    return root;
}

void fs_umount(struct vnode *root)
{
    CHECK(fs_mnt.refs == 1 && root->refs == 1); /* only the mount's own reference is left */
    root->refs = 0;
    fs_mnt.refs = 0;
    root->ops->destroy(root);
    CHECK(ext2_live_nodes() == 0);
    CHECK(dev_mnt.refs == 1);
}

bool disk_consistent(void)
{
    char path[CMD], cmd[CMD];
    snprintf(path, sizeof(path), "%s/ext2_check.img", FASTIX_TEST_TMP);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(disk.bytes, 1, disk.size, f) == disk.size);
    fclose(f);
    snprintf(cmd, sizeof(cmd), "%s %s check %s --expect-clean >/dev/null", FASTIX_PYTHON,
             FASTIX_EXT2IMG, path);
    if (system(cmd) == 0) {
        return true;
    }
    snprintf(cmd, sizeof(cmd), "%s %s check %s --expect-clean", FASTIX_PYTHON, FASTIX_EXT2IMG,
             path);
    if (system(cmd) != 0) { /* run again to show what is wrong */
        fprintf(stderr, "test_ext2: %s found problems (image kept at %s)\n", FASTIX_EXT2IMG, path);
    }
    return false;
}

/* Walks to the parent of `path`; *name is the last component. New reference. */
static int walk_parent(struct vnode *root, const char *path, struct vnode **dir, const char **name)
{
    struct vnode *cur = root;
    vnode_get(cur);
    const char *p = path;
    const char *slash;
    while ((slash = strchr(p, '/')) != NULL) {
        struct vnode *next = NULL;
        int err = cur->ops->lookup(cur, p, (size_t)(slash - p), &next);
        vnode_put(cur);
        if (err != 0) {
            return err;
        }
        cur = next;
        p = slash + 1;
    }
    *dir = cur;
    *name = p;
    return 0;
}

int path_lookup(struct vnode *root, const char *path, struct vnode **out)
{
    struct vnode *dir = NULL;
    const char *name = NULL;
    int err = walk_parent(root, path, &dir, &name);
    if (err == 0) {
        err = dir->ops->lookup(dir, name, strlen(name), out);
        vnode_put(dir);
    }
    return err;
}

int path_create(struct vnode *root, const char *path, uint32_t mode, const char *target,
                struct vnode **out)
{
    struct vnode *dir = NULL;
    const char *name = NULL;
    struct cred cr = { .uid = 0, .gid = 0 };
    int err = walk_parent(root, path, &dir, &name);
    if (err == 0) {
        size_t tlen = target != NULL ? strlen(target) : 0;
        err = dir->ops->create(dir, name, strlen(name), mode, &cr, target, tlen, out);
        vnode_put(dir);
    }
    return err;
}

int path_unlink(struct vnode *root, const char *path)
{
    struct vnode *dir = NULL;
    const char *name = NULL;
    int err = walk_parent(root, path, &dir, &name);
    if (err == 0) {
        err = dir->ops->unlink(dir, name, strlen(name));
        vnode_put(dir);
    }
    return err;
}

int64_t file_slurp(struct vnode *v, uint8_t **out)
{
    size_t size = (size_t)v->size;
    uint8_t *buf = malloc(size + 1u);
    CHECK(buf != NULL);
    int64_t n = size > 0 ? v->ops->read(v, 0, buf, size) : 0;
    if (n < 0) {
        free(buf);
        return n;
    }
    *out = buf;
    return n;
}
