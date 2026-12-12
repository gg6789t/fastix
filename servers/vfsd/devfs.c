/* devfs.c - /dev virtual filesystem backed by isolated drivers (see devfs.h). */
#include <stdbool.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix/cspace.h>
#include <fastix/dev_proto.h>
#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/sys_abi.h>
#include <fastix/tty_proto.h>
#include <fastix_sys/sys.h>
#include <libos/mem.h>
#include <sel4/sel4.h>

#include "devfs.h"
#include "pcache.h"
#include "vfsd.h"

#define SECTOR_SIZE    FASTIX_BLK_SECTOR_SIZE
#define SECTS_PER_PAGE (FASTIX_PAGE_SIZE / SECTOR_SIZE)

enum dev_kind {
    DEV_ROOT = 0,
    DEV_NULL,
    DEV_ZERO,
    DEV_FULL,
    DEV_RANDOM,
    DEV_URANDOM,
    DEV_CONSOLE,
    DEV_TTY,
    DEV_PTMX,
    DEV_VDA,
    DEV_PTS,
    DEV_SHM,
    DEV_COUNT,
    DEV_PTS_SLAVE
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
    [DEV_TTY]     = { "tty",     3, FASTIX_S_IFCHR | 0666u,   5, 0, FASTIX_DT_CHR },
    [DEV_PTMX]    = { "ptmx",    4, FASTIX_S_IFCHR | 0666u,   5, 2, FASTIX_DT_CHR },
    [DEV_VDA]     = { "vda",     3, FASTIX_S_IFBLK | 0660u, 254, 0, FASTIX_DT_BLK },
    [DEV_PTS]     = { "pts",     3, FASTIX_S_IFDIR | 0755u,   0, 0, FASTIX_DT_DIR },
    [DEV_SHM]     = { "shm",     3, FASTIX_S_IFDIR | 01777u,  0, 0, FASTIX_DT_DIR },
};

static const char *const pts_names[FASTIX_MAX_PTYS] = {
    "0",  "1",  "2",  "3",  "4",  "5",  "6",  "7",  "8",  "9",  "10", "11", "12", "13", "14", "15",
    "16", "17", "18", "19", "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "30", "31",
};
/* clang-format on */

struct dev_node {
    struct vnode v;
    enum dev_kind kind;
    uint32_t pts_idx;
    struct devfs_inst *fs;
};

struct devfs_inst {
    struct dev_node nodes[DEV_COUNT];
};

static struct slab_cache devfs_cache;
static const struct vnode_ops devfs_ops;
static bool drv_have[FASTIX_DRV_COUNT];
static struct devfs_inst *primary_devfs;
static struct dev_node pts_nodes[FASTIX_MAX_PTYS];
static uint32_t pts_active_mask;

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
    uint32_t init[16] = { 0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u };
    memcpy(&init[4], rng_key, sizeof(rng_key));
    init[12] = (uint32_t)rng_counter;
    init[13] = (uint32_t)(rng_counter >> 32);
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

int64_t devfs_getrandom(void *dst, size_t len, uint32_t flags)
{
    if ((flags & ~(uint32_t)(FASTIX_GRND_NONBLOCK | FASTIX_GRND_RANDOM)) != 0) {
        return -FASTIX_EINVAL;
    }
    if (len == 0) {
        return 0;
    }
    return urandom_read((uint8_t *)dst, len);
}

/* ---- TTY/PTY devfs hooks (owned by ttyd, Rank 40) ---- */

void devfs_set_pts_mask(uint32_t mask)
{
    pts_active_mask = mask;
}

uint32_t devfs_tty_token(const struct vnode *v)
{
    if (v == NULL || v->ops != &devfs_ops) {
        return 0;
    }
    const struct dev_node *dn = (const struct dev_node *)(const void *)v;
    if (dn->kind == DEV_CONSOLE) {
        return FASTIX_TTYDEV_CONSOLE;
    }
    if (dn->kind == DEV_TTY) {
        return FASTIX_TTYDEV_CTTY;
    }
    if (dn->kind == DEV_PTMX) {
        return FASTIX_TTYDEV_PTMX;
    }
    if (dn->kind == DEV_PTS_SLAVE) {
        return FASTIX_TTYDEV_PTS_BASE + dn->pts_idx;
    }
    return 0;
}

void devfs_stat_tty_obj(uint32_t tty_obj, struct fastix_stat *st)
{
    uint32_t slot = fastix_tty_obj_slot(tty_obj);
    struct vnode *v = NULL;
    if (primary_devfs != NULL) {
        if (slot == FASTIX_TTY_SLOT_CONSOLE) {
            v = &primary_devfs->nodes[DEV_CONSOLE].v;
        } else if (slot >= 2u && (slot & 1u) == 0u) {
            v = &primary_devfs->nodes[DEV_PTMX].v;
        } else if (slot >= 3u && (slot & 1u) == 1u) {
            uint32_t idx = (slot - 3u) / 2u;
            if (idx < FASTIX_MAX_PTYS) {
                v = &pts_nodes[idx].v;
            }
        }
        if (v != NULL) {
            if (v->mnt == NULL) {
                v->mnt = primary_devfs->nodes[DEV_ROOT].v.mnt;
            }
            vnode_stat(v, st);
            return;
        }
    }
    memset(st, 0, sizeof(*st));
    st->st_mode = FASTIX_S_IFCHR | 0620u;
    st->st_nlink = 1;
    st->st_blksize = FASTIX_PAGE_SIZE;
}

/* ---- virtio_blk (/dev/vda, backed by unified page cache + direct DMA) ---- */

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

/* One DMA transfer of `count` sectors between disk `sector` and frame `pc_id` at `frame_off`:
 * procd lends vfsd the frame cap for the call, then virtio_blk moves the data (blkio.h). */
static int blk_xfer(void *ctx, uint32_t pc_id, uint8_t *page, uint32_t frame_off, uint64_t sector,
                    uint32_t count, bool is_write)
{
    (void)ctx;
    (void)page;
    if (count == 0 || count > SECTS_PER_PAGE || frame_off % SECTOR_SIZE != 0 ||
        frame_off + (uint64_t)count * SECTOR_SIZE > FASTIX_PAGE_SIZE) {
        return -FASTIX_EINVAL;
    }
    int err = ensure_drv(FASTIX_DRV_BLK);
    if (err != 0) {
        return err;
    }
    uint64_t pmr[2] = { pc_id, is_write ? 1u : 0u };
    int64_t brc = procd_call(FASTIX_SRV_PCACHE_DMA_BEGIN, 2, pmr);
    if (brc != 0) {
        return (int)brc;
    }
    seL4_SetCap(0, fastix_cptr_l1(FASTIX_CAP_PCACHE_XFER));
    seL4_SetMR(0, sector);
    seL4_SetMR(1, count);
    seL4_SetMR(2, frame_off);
    seL4_Word op = is_write ? BLK_OP_DMA_WRITE : BLK_OP_DMA_READ;
    (void)seL4_Call(drv_cptr(FASTIX_DRV_BLK), seL4_MessageInfo_new(op, 0, 1, 3));
    int64_t drc = (int64_t)seL4_GetMR(0);
    int64_t erc = procd_call(FASTIX_SRV_PCACHE_DMA_END, 2, pmr);
    return drc != 0 ? (int)drc : (int)erc;
}

static int blk_flush(void *ctx)
{
    (void)ctx;
    int err = ensure_drv(FASTIX_DRV_BLK);
    if (err != 0) {
        return err;
    }
    (void)seL4_Call(drv_cptr(FASTIX_DRV_BLK), seL4_MessageInfo_new(BLK_OP_FLUSH, 0, 0, 0));
    return (int)(int64_t)seL4_GetMR(0);
}

/* Moves the sectors of page `page_idx` set in `sects` (runs of neighbours in one transfer). */
static int blk_dma_page(struct vnode *v, uint64_t page_idx, uint32_t pc_id, bool is_write,
                        uint8_t sects)
{
    int err = blk_refresh_size(v);
    if (err != 0) {
        return err;
    }
    uint64_t total_sectors = (uint64_t)v->size / SECTOR_SIZE;
    uint64_t start_sector = page_idx * SECTS_PER_PAGE;
    if (start_sector >= total_sectors) {
        return -FASTIX_EINVAL;
    }
    uint64_t left = total_sectors - start_sector;
    unsigned n = left < SECTS_PER_PAGE ? (unsigned)left : SECTS_PER_PAGE;
    for (unsigned i = 0; i < n && err == 0;) {
        if (!(sects & (1u << i))) {
            i++;
            continue;
        }
        unsigned j = i;
        while (j < n && (sects & (1u << j))) {
            j++;
        }
        err = blk_xfer(NULL, pc_id, NULL, i * SECTOR_SIZE, start_sector + i, j - i, is_write);
        i = j;
    }
    return err;
}

static int d_readpage(struct vnode *v, uint64_t page_idx, uint32_t pc_id, void *buf)
{
    (void)buf;
    if (D(v)->kind != DEV_VDA) {
        return -FASTIX_EINVAL;
    }
    return blk_dma_page(v, page_idx, pc_id, false, (uint8_t)((1u << SECTS_PER_PAGE) - 1u));
}

static int d_writepage(struct vnode *v, uint64_t page_idx, uint32_t pc_id, const void *buf,
                       uint8_t sects)
{
    (void)buf;
    if (D(v)->kind != DEV_VDA) {
        return -FASTIX_EINVAL;
    }
    return blk_dma_page(v, page_idx, pc_id, true, sects);
}

static int d_sync(struct vnode *v)
{
    return D(v)->kind == DEV_VDA ? blk_flush(NULL) : 0;
}

int devfs_blk_io(struct vnode *v, struct blk_io *io)
{
    if (v->ops != &devfs_ops || D(v)->kind != DEV_VDA) {
        return -FASTIX_ENOTBLK;
    }
    int err = blk_refresh_size(v);
    if (err != 0) {
        return err;
    }
    *io = (struct blk_io){ .xfer = blk_xfer,
                           .flush = blk_flush,
                           .ctx = NULL,
                           .sectors = (uint64_t)v->size / SECTOR_SIZE };
    return 0;
}

static int64_t vda_read(struct vnode *v, uint64_t off, uint8_t *dst, size_t len)
{
    int err = blk_refresh_size(v);
    if (err != 0) {
        return err;
    }
    return pcache_read(v, off, dst, len);
}

static int64_t vda_write(struct vnode *v, uint64_t off, const uint8_t *src, size_t len)
{
    int err = blk_refresh_size(v);
    if (err != 0) {
        return err;
    }
    return pcache_write(v, off, src, len, (uint64_t)v->size, false);
}

/* ---- vnode_ops ---- */

static int parse_pts_idx(const char *name, size_t len)
{
    if (len == 0 || len > 2u || (len == 2u && name[0] == '0')) {
        return -1;
    }
    uint32_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (name[i] < '0' || name[i] > '9') {
            return -1;
        }
        v = v * 10u + (uint32_t)(name[i] - '0');
    }
    return v < FASTIX_MAX_PTYS ? (int)v : -1;
}

static int d_lookup(struct vnode *dir, const char *name, size_t len, struct vnode **out)
{
    struct dev_node *dn = D(dir);
    if (dn->kind == DEV_PTS) {
        int idx = parse_pts_idx(name, len);
        if (idx < 0 || (pts_active_mask & (1u << (uint32_t)idx)) == 0) {
            return -FASTIX_ENOENT;
        }
        struct vnode *v = &pts_nodes[idx].v;
        v->mnt = dir->mnt;
        vnode_get(v);
        *out = v;
        return 0;
    }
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
    enum dev_kind k = D(dir)->kind;
    if (k == DEV_PTS) {
        return pts_active_mask == 0;
    }
    return k != DEV_ROOT;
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
    if (dn->kind == DEV_PTS) {
        for (uint64_t idx = cookie - 2u; idx < FASTIX_MAX_PTYS; idx++) {
            if ((pts_active_mask & (1u << idx)) != 0) {
                const char *nm = pts_names[idx];
                *out = (struct dir_entry){
                    .ino = pts_nodes[idx].v.ino,
                    .cookie = idx + 3u,
                    .type = FASTIX_DT_CHR,
                    .name = nm,
                    .len = nm[1] == '\0' ? 1u : 2u,
                };
                return 1;
            }
        }
        return 0;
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
    struct devfs_inst *fs = D(root)->fs;
    if (primary_devfs == fs) {
        primary_devfs = NULL;
    }
    pcache_drop_vnode(&fs->nodes[DEV_VDA].v);
    slab_free(&devfs_cache, fs);
}

static int d_statfs(struct vnode *root, struct fastix_statfs *out)
{
    (void)root;
    out->f_type = FASTIX_DEVFS_MAGIC;
    out->f_bsize = FASTIX_PAGE_SIZE;
    out->f_namelen = FASTIX_NAME_MAX;
    out->f_frsize = FASTIX_PAGE_SIZE;
    return 0;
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
    .readpage = d_readpage,
    .writepage = d_writepage,
    .sync = d_sync,
    .statfs = d_statfs,
    .free = d_free,
    .destroy = d_destroy,
};

static void init_pts_nodes(struct devfs_inst *fs, const struct cred *cr,
                           const struct fastix_timespec *now)
{
    for (uint32_t i = 0; i < FASTIX_MAX_PTYS; i++) {
        struct dev_node *n = &pts_nodes[i];
        memset(n, 0, sizeof(*n));
        n->kind = DEV_PTS_SLAVE;
        n->pts_idx = i;
        n->fs = fs;
        n->v.ino = DEV_COUNT + 1u + i;
        n->v.mode = FASTIX_S_IFCHR | 0620u;
        n->v.nlink = 1;
        n->v.uid = cr->uid;
        n->v.gid = cr->gid;
        n->v.rdev = fastix_makedev(136u, i);
        n->v.atime = *now;
        n->v.mtime = *now;
        n->v.ctime = *now;
        n->v.ops = &devfs_ops;
    }
}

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
    if (primary_devfs == NULL) {
        primary_devfs = fs;
        init_pts_nodes(fs, cr, &now);
    }
    pcache_vnode_init(&fs->nodes[DEV_VDA].v, false); /* disk-backed, evictable */
    fs->nodes[DEV_ROOT].v.refs = 1;
    *root = &fs->nodes[DEV_ROOT].v;
    return 0;
}
