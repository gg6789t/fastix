/* devfs.c - /dev virtual filesystem backed by isolated drivers (see devfs.h). */
#include <stdbool.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix/cspace.h>
#include <fastix/dev_proto.h>
#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix_sys/sys.h>
#include <libos/mem.h>
#include <sel4/sel4.h>

#include "devfs.h"
#include "vfsd.h"

#define SECTOR_SIZE  FASTIX_BLK_SECTOR_SIZE
#define SECTOR_WORDS (SECTOR_SIZE / sizeof(uint64_t))

enum dev_kind {
    DEV_ROOT = 0,
    DEV_NULL,
    DEV_ZERO,
    DEV_FULL,
    DEV_RANDOM,
    DEV_URANDOM,
    DEV_CONSOLE,
    DEV_VDA,
    DEV_PTS,
    DEV_SHM,
    DEV_COUNT
};

struct dev_spec {
    const char *name;
    size_t name_len;
    uint32_t mode;
    uint32_t maj, min;
    uint8_t dtype;
};

/* clang-format off */ /* hand-aligned table */
static const struct dev_spec dev_specs[DEV_COUNT] = {
    [DEV_ROOT]    = { "",        0, FASTIX_S_IFDIR | 0755u,   0, 0, FASTIX_DT_DIR },
    [DEV_NULL]    = { "null",    4, FASTIX_S_IFCHR | 0666u,   1, 3, FASTIX_DT_CHR },
    [DEV_ZERO]    = { "zero",    4, FASTIX_S_IFCHR | 0666u,   1, 5, FASTIX_DT_CHR },
    [DEV_FULL]    = { "full",    4, FASTIX_S_IFCHR | 0666u,   1, 7, FASTIX_DT_CHR },
    [DEV_RANDOM]  = { "random",  6, FASTIX_S_IFCHR | 0666u,   1, 8, FASTIX_DT_CHR },
    [DEV_URANDOM] = { "urandom", 7, FASTIX_S_IFCHR | 0666u,   1, 9, FASTIX_DT_CHR },
    [DEV_CONSOLE] = { "console", 7, FASTIX_S_IFCHR | 0620u,   5, 1, FASTIX_DT_CHR },
    [DEV_VDA]     = { "vda",     3, FASTIX_S_IFBLK | 0660u, 254, 0, FASTIX_DT_BLK },
    [DEV_PTS]     = { "pts",     3, FASTIX_S_IFDIR | 0755u,   0, 0, FASTIX_DT_DIR },
    [DEV_SHM]     = { "shm",     3, FASTIX_S_IFDIR | 01777u,  0, 0, FASTIX_DT_DIR },
};
/* clang-format on */

struct dev_node {
    struct vnode v;
    enum dev_kind kind;
    struct devfs_inst *fs;
};

struct devfs_inst {
    struct dev_node nodes[DEV_COUNT];
};

static struct slab_cache devfs_cache;
static const struct vnode_ops devfs_ops;
static bool drv_have[FASTIX_DRV_COUNT];

/* ChaCha20 CSPRNG state for /dev/urandom, seeded from virtio_rng on first read. */
static uint32_t rng_key[8];
static uint64_t rng_counter;
static bool rng_seeded;

void devfs_module_init(void)
{
    slab_init(&devfs_cache, "devfs", sizeof(struct devfs_inst), vfs_page_provider());
}

static struct dev_node *D(struct vnode *v)
{
    return (struct dev_node *)(void *)v;
}

/* ---- driver capability acquisition & IPC (Rank 30 -> Rank 20 / Rank 10) ---- */

static seL4_CPtr drv_cptr(uint32_t kind)
{
    return (seL4_CPtr)fastix_cptr_l1(FASTIX_CAP_DRV_FIRST + kind);
}

static int ensure_drv(uint32_t kind)
{
    if (kind >= FASTIX_DRV_COUNT) {
        return -FASTIX_ENODEV;
    }
    if (drv_have[kind]) {
        return 0;
    }
    uint64_t arg = kind;
    int64_t rc = procd_call(FASTIX_SRV_GET_DRV_EP, 1, &arg);
    if (rc != 0) {
        return -FASTIX_ENODEV;
    }
    drv_have[kind] = true;
    return 0;
}

static int rng_hw_read(uint8_t *dst, size_t len)
{
    int err = ensure_drv(FASTIX_DRV_RNG);
    if (err != 0) {
        return err;
    }
    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done;
        if (chunk > FASTIX_IPC_INLINE_DATA_MAX) {
            chunk = FASTIX_IPC_INLINE_DATA_MAX;
        }
        seL4_SetMR(0, chunk);
        seL4_MessageInfo_t r =
            seL4_Call(drv_cptr(FASTIX_DRV_RNG), seL4_MessageInfo_new(RNG_OP_READ, 0, 0, 1));
        int64_t rc = (int64_t)seL4_GetMR(0);
        if (rc <= 0) {
            return done > 0 ? (int)done : (rc < 0 ? (int)rc : -FASTIX_EIO);
        }
        size_t got = (size_t)rc;
        size_t nw = (got + 7u) / 8u;
        if (seL4_MessageInfo_get_length(r) < 1u + nw) {
            return -FASTIX_EIO;
        }
        uint8_t tmp[FASTIX_IPC_INLINE_DATA_MAX];
        for (size_t i = 0; i < nw; i++) {
            uint64_t w = seL4_GetMR((int)(1u + i));
            memcpy(tmp + i * 8u, &w, 8u);
        }
        memcpy(dst + done, tmp, got);
        done += got;
    }
    return (int)done;
}

/* ---- ChaCha20 for /dev/urandom ---- */

static uint32_t rotl32(uint32_t x, unsigned n)
{
    return (x << n) | (x >> (32u - n));
}

static void qr(uint32_t s[16], unsigned a, unsigned b, unsigned c, unsigned d)
{
    s[a] += s[b];
    s[d] = rotl32(s[d] ^ s[a], 16);
    s[c] += s[d];
    s[b] = rotl32(s[b] ^ s[c], 12);
    s[a] += s[b];
    s[d] = rotl32(s[d] ^ s[a], 8);
    s[c] += s[d];
    s[b] = rotl32(s[b] ^ s[c], 7);
}

static void chacha20_block(uint8_t out[64])
{
    uint32_t init[16] = {
        0x61707865u,
        0x3320646eu,
        0x79622d32u,
        0x6b206574u,
        rng_key[0],
        rng_key[1],
        rng_key[2],
        rng_key[3],
        rng_key[4],
        rng_key[5],
        rng_key[6],
        rng_key[7],
        (uint32_t)rng_counter,
        (uint32_t)(rng_counter >> 32),
        0,
        0,
    };
    rng_counter++;
    uint32_t s[16];
    memcpy(s, init, sizeof(s));
    for (int i = 0; i < 10; i++) {
        qr(s, 0, 4, 8, 12);
        qr(s, 1, 5, 9, 13);
        qr(s, 2, 6, 10, 14);
        qr(s, 3, 7, 11, 15);
        qr(s, 0, 5, 10, 15);
        qr(s, 1, 6, 11, 12);
        qr(s, 2, 7, 8, 13);
        qr(s, 3, 4, 9, 14);
    }
    for (int i = 0; i < 16; i++) {
        s[i] += init[i];
    }
    memcpy(out, s, 64);
}

static void urandom_seed(void)
{
    if (rng_seeded) {
        return;
    }
    uint8_t seed[32];
    if (rng_hw_read(seed, sizeof(seed)) != (int)sizeof(seed)) {
        uint64_t t = fastix_clock_mono_ns();
        for (size_t i = 0; i < 4; i++) {
            t = t * 6364136223846793005ULL + 1442695040888963407ULL;
            memcpy(seed + i * 8u, &t, 8u);
        }
    }
    memcpy(rng_key, seed, sizeof(rng_key));
    rng_seeded = true;
}

static int64_t urandom_read(uint8_t *dst, size_t len)
{
    urandom_seed();
    size_t done = 0;
    while (done < len) {
        uint8_t blk[64];
        chacha20_block(blk);
        size_t n = len - done < sizeof(blk) ? len - done : sizeof(blk);
        memcpy(dst + done, blk, n);
        done += n;
    }
    return (int64_t)done;
}

static void urandom_mix(const uint8_t *src, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        rng_key[(i / 4u) & 7u] ^= ((uint32_t)src[i] << ((i & 3u) * 8u));
    }
}

/* ---- uart_pl011 (/dev/console) ---- */

static int64_t console_write(const uint8_t *src, size_t len)
{
    int err = ensure_drv(FASTIX_DRV_UART);
    if (err != 0) {
        return err;
    }
    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done;
        if (chunk > FASTIX_IPC_INLINE_DATA_MAX) {
            chunk = FASTIX_IPC_INLINE_DATA_MAX;
        }
        uint64_t words[6] = { 0 };
        memcpy(words, src + done, chunk);
        size_t nw = (chunk + 7u) / 8u;
        seL4_SetMR(0, chunk);
        for (size_t i = 0; i < nw; i++) {
            seL4_SetMR((int)(1u + i), words[i]);
        }
        (void)seL4_Call(drv_cptr(FASTIX_DRV_UART),
                        seL4_MessageInfo_new(UART_OP_WRITE, 0, 0, (seL4_Word)(1u + nw)));
        int64_t rc = (int64_t)seL4_GetMR(0);
        if (rc < 0) {
            return done > 0 ? (int64_t)done : rc;
        }
        done += (size_t)rc;
        if ((size_t)rc < chunk) {
            break;
        }
    }
    return (int64_t)done;
}

static int64_t console_read(uint8_t *dst, size_t len)
{
    int err = ensure_drv(FASTIX_DRV_UART);
    if (err != 0) {
        return err;
    }
    size_t chunk = len < FASTIX_IPC_INLINE_DATA_MAX ? len : FASTIX_IPC_INLINE_DATA_MAX;
    seL4_SetMR(0, chunk);
    seL4_MessageInfo_t r =
        seL4_Call(drv_cptr(FASTIX_DRV_UART), seL4_MessageInfo_new(UART_OP_READ, 0, 0, 1));
    int64_t rc = (int64_t)seL4_GetMR(0);
    if (rc <= 0) {
        return rc;
    }
    size_t got = (size_t)rc;
    size_t nw = (got + 7u) / 8u;
    if (seL4_MessageInfo_get_length(r) < 1u + nw) {
        return -FASTIX_EIO;
    }
    uint8_t tmp[FASTIX_IPC_INLINE_DATA_MAX];
    for (size_t i = 0; i < nw; i++) {
        uint64_t w = seL4_GetMR((int)(1u + i));
        memcpy(tmp + i * 8u, &w, 8u);
    }
    memcpy(dst, tmp, got);
    return (int64_t)got;
}

/* ---- virtio_blk (/dev/vda) ---- */

static int blk_refresh_size(struct vnode *v)
{
    if (v->size > 0) {
        return 0;
    }
    int err = ensure_drv(FASTIX_DRV_BLK);
    if (err != 0) {
        return err;
    }
    seL4_MessageInfo_t r =
        seL4_Call(drv_cptr(FASTIX_DRV_BLK), seL4_MessageInfo_new(BLK_OP_INFO, 0, 0, 0));
    if ((int64_t)seL4_GetMR(0) != 0 || seL4_MessageInfo_get_length(r) < 3) {
        return -FASTIX_EIO;
    }
    uint64_t sectors = seL4_GetMR(1);
    uint64_t ssz = seL4_GetMR(2);
    if (ssz != SECTOR_SIZE || sectors > (uint64_t)INT64_MAX / SECTOR_SIZE) {
        return -FASTIX_EIO;
    }
    v->size = (int64_t)(sectors * SECTOR_SIZE);
    return 0;
}

static int blk_read_sector(uint64_t sector, uint8_t buf[SECTOR_SIZE])
{
    seL4_SetMR(0, sector);
    seL4_MessageInfo_t r =
        seL4_Call(drv_cptr(FASTIX_DRV_BLK), seL4_MessageInfo_new(BLK_OP_READ, 0, 0, 1));
    int64_t rc = (int64_t)seL4_GetMR(0);
    if (rc != 0) {
        return (int)rc;
    }
    if (seL4_MessageInfo_get_length(r) < 1u + SECTOR_WORDS) {
        return -FASTIX_EIO;
    }
    for (size_t i = 0; i < SECTOR_WORDS; i++) {
        uint64_t w = seL4_GetMR((int)(1u + i));
        memcpy(buf + i * sizeof(uint64_t), &w, sizeof(uint64_t));
    }
    return 0;
}

static int blk_write_sector(uint64_t sector, const uint8_t buf[SECTOR_SIZE])
{
    seL4_SetMR(0, sector);
    for (size_t i = 0; i < SECTOR_WORDS; i++) {
        uint64_t w = 0;
        memcpy(&w, buf + i * sizeof(uint64_t), sizeof(uint64_t));
        seL4_SetMR((int)(1u + i), w);
    }
    (void)seL4_Call(drv_cptr(FASTIX_DRV_BLK),
                    seL4_MessageInfo_new(BLK_OP_WRITE, 0, 0, 1u + SECTOR_WORDS));
    return (int)(int64_t)seL4_GetMR(0);
}

static int64_t vda_read(struct vnode *v, uint64_t off, uint8_t *dst, size_t len)
{
    int err = blk_refresh_size(v);
    if (err != 0) {
        return err;
    }
    if (off >= (uint64_t)v->size) {
        return 0;
    }
    if (len > (uint64_t)v->size - off) {
        len = (size_t)((uint64_t)v->size - off);
    }
    uint8_t sec[SECTOR_SIZE];
    size_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint64_t sidx = pos / SECTOR_SIZE;
        size_t in = (size_t)(pos % SECTOR_SIZE);
        size_t n = SECTOR_SIZE - in < len - done ? SECTOR_SIZE - in : len - done;
        err = blk_read_sector(sidx, sec);
        if (err != 0) {
            return done > 0 ? (int64_t)done : err;
        }
        memcpy(dst + done, sec + in, n);
        done += n;
    }
    return (int64_t)done;
}

static int64_t vda_write(struct vnode *v, uint64_t off, const uint8_t *src, size_t len)
{
    int err = blk_refresh_size(v);
    if (err != 0) {
        return err;
    }
    if (off >= (uint64_t)v->size) {
        return -FASTIX_ENOSPC;
    }
    if (len > (uint64_t)v->size - off) {
        len = (size_t)((uint64_t)v->size - off);
    }
    uint8_t sec[SECTOR_SIZE];
    size_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        uint64_t sidx = pos / SECTOR_SIZE;
        size_t in = (size_t)(pos % SECTOR_SIZE);
        size_t n = SECTOR_SIZE - in < len - done ? SECTOR_SIZE - in : len - done;
        if (in != 0 || n != SECTOR_SIZE) {
            err = blk_read_sector(sidx, sec);
            if (err != 0) {
                return done > 0 ? (int64_t)done : err;
            }
            memcpy(sec + in, src + done, n);
            err = blk_write_sector(sidx, sec);
        } else {
            err = blk_write_sector(sidx, src + done);
        }
        if (err != 0) {
            return done > 0 ? (int64_t)done : err;
        }
        done += n;
    }
    return (int64_t)done;
}

/* ---- vnode_ops ---- */

static int d_lookup(struct vnode *dir, const char *name, size_t len, struct vnode **out)
{
    struct dev_node *dn = D(dir);
    if (dn->kind != DEV_ROOT) {
        return -FASTIX_ENOENT;
    }
    for (unsigned i = 1; i < DEV_COUNT; i++) {
        if (dev_specs[i].name_len == len && memcmp(dev_specs[i].name, name, len) == 0) {
            struct vnode *v = &dn->fs->nodes[i].v;
            v->mnt = dir->mnt;
            if (i == DEV_VDA) {
                (void)blk_refresh_size(v);
            }
            vnode_get(v);
            *out = v;
            return 0;
        }
    }
    return -FASTIX_ENOENT;
}

static int d_ro_create(struct vnode *dir, const char *name, size_t len, uint32_t mode,
                       const struct cred *cr, const char *target, size_t tlen, struct vnode **out)
{
    (void)dir;
    (void)name;
    (void)len;
    (void)mode;
    (void)cr;
    (void)target;
    (void)tlen;
    (void)out;
    return -FASTIX_EROFS;
}

static int d_ro_link(struct vnode *dir, const char *name, size_t len, struct vnode *v)
{
    (void)dir;
    (void)name;
    (void)len;
    (void)v;
    return -FASTIX_EROFS;
}

static int d_ro_unlink(struct vnode *dir, const char *name, size_t len)
{
    (void)dir;
    (void)name;
    (void)len;
    return -FASTIX_EROFS;
}

static int d_ro_rename(struct vnode *odir, const char *oname, size_t olen, struct vnode *ndir,
                       const char *nname, size_t nlen)
{
    (void)odir;
    (void)oname;
    (void)olen;
    (void)ndir;
    (void)nname;
    (void)nlen;
    return -FASTIX_EROFS;
}

static struct vnode *d_parent(struct vnode *dir)
{
    struct vnode *root = &D(dir)->fs->nodes[DEV_ROOT].v;
    vnode_get(root);
    return root;
}

static int d_dir_name(struct vnode *dir, const char **name, size_t *len)
{
    enum dev_kind k = D(dir)->kind;
    if (k == DEV_ROOT) {
        return -FASTIX_ENOENT;
    }
    *name = dev_specs[k].name;
    *len = dev_specs[k].name_len;
    return 0;
}

static bool d_dir_empty(struct vnode *dir)
{
    return D(dir)->kind != DEV_ROOT;
}

static int64_t d_read(struct vnode *v, uint64_t off, void *buf, size_t len)
{
    switch (D(v)->kind) {
    case DEV_NULL:
        return 0;
    case DEV_ZERO:
    case DEV_FULL:
        memset(buf, 0, len);
        return (int64_t)len;
    case DEV_RANDOM:
        return rng_hw_read(buf, len);
    case DEV_URANDOM:
        return urandom_read(buf, len);
    case DEV_CONSOLE:
        return console_read(buf, len);
    case DEV_VDA:
        return vda_read(v, off, buf, len);
    default:
        return -FASTIX_EINVAL;
    }
}

static int64_t d_write(struct vnode *v, uint64_t off, const void *buf, size_t len)
{
    switch (D(v)->kind) {
    case DEV_NULL:
    case DEV_ZERO:
        return (int64_t)len;
    case DEV_FULL:
        return -FASTIX_ENOSPC;
    case DEV_RANDOM:
    case DEV_URANDOM:
        urandom_mix(buf, len);
        return (int64_t)len;
    case DEV_CONSOLE:
        return console_write(buf, len);
    case DEV_VDA:
        return vda_write(v, off, buf, len);
    default:
        return -FASTIX_EINVAL;
    }
}

static int d_truncate(struct vnode *v, uint64_t size)
{
    (void)v;
    (void)size;
    return -FASTIX_EINVAL;
}

static int d_readlink(struct vnode *v, char *buf, size_t cap, size_t *len)
{
    (void)v;
    (void)buf;
    (void)cap;
    (void)len;
    return -FASTIX_EINVAL;
}

static int d_readdir(struct vnode *dir, uint64_t cookie, struct dir_entry *out)
{
    struct dev_node *dn = D(dir);
    if (cookie < 2u) {
        struct vnode *target = cookie == 0 ? dir : &dn->fs->nodes[DEV_ROOT].v;
        *out = (struct dir_entry){
            .ino = target->ino,
            .cookie = cookie + 1u,
            .type = FASTIX_DT_DIR,
            .name = "..",
            .len = cookie == 0 ? 1u : 2u,
        };
        return 1;
    }
    if (dn->kind != DEV_ROOT) {
        return 0;
    }
    uint64_t idx = cookie - 1u; /* cookie 2 -> idx 1 (DEV_NULL) */
    if (idx >= DEV_COUNT) {
        return 0;
    }
    *out = (struct dir_entry){
        .ino = dn->fs->nodes[idx].v.ino,
        .cookie = cookie + 1u,
        .type = dev_specs[idx].dtype,
        .name = dev_specs[idx].name,
        .len = dev_specs[idx].name_len,
    };
    return 1;
}

static void d_free(struct vnode *v)
{
    (void)v; /* owned by devfs_inst; freed in d_destroy */
}

static void d_destroy(struct vnode *root)
{
    slab_free(&devfs_cache, D(root)->fs);
}

static const struct vnode_ops devfs_ops = {
    .lookup = d_lookup,
    .create = d_ro_create,
    .link = d_ro_link,
    .unlink = d_ro_unlink,
    .rename = d_ro_rename,
    .parent = d_parent,
    .dir_name = d_dir_name,
    .dir_empty = d_dir_empty,
    .read = d_read,
    .write = d_write,
    .truncate = d_truncate,
    .readlink = d_readlink,
    .readdir = d_readdir,
    .free = d_free,
    .destroy = d_destroy,
};

int devfs_new(const struct cred *cr, struct vnode **root)
{
    struct devfs_inst *fs = slab_alloc(&devfs_cache);
    if (fs == NULL) {
        return -FASTIX_ENOMEM;
    }
    memset(fs, 0, sizeof(*fs));
    struct fastix_timespec now;
    vfs_now(&now);
    for (unsigned i = 0; i < DEV_COUNT; i++) {
        struct dev_node *n = &fs->nodes[i];
        n->kind = (enum dev_kind)i;
        n->fs = fs;
        n->v.ino = i + 1u;
        n->v.mode = dev_specs[i].mode;
        n->v.nlink = vnode_is_dir(&n->v) ? (i == DEV_ROOT ? 4u : 2u) : 1u;
        n->v.uid = cr->uid;
        n->v.gid = cr->gid;
        n->v.rdev = (vnode_is_chr(&n->v) || vnode_is_blk(&n->v))
                        ? fastix_makedev(dev_specs[i].maj, dev_specs[i].min)
                        : 0;
        n->v.atime = now;
        n->v.mtime = now;
        n->v.ctime = now;
        n->v.ops = &devfs_ops;
    }
    fs->nodes[DEV_ROOT].v.refs = 1;
    *root = &fs->nodes[DEV_ROOT].v;
    return 0;
}
