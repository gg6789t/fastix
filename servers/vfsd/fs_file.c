/* fs_file.c - vfsd calls on open FDs, sync calls, and mmap work items (see fsops.h). */
#include <fastix/errno.h>
#include <fastix/mman.h>
#include <fastix/vfs_proto.h>
#include <libos/hashtab.h>
#include <libos/mem.h>

#include "devfs.h"
#include "fsops.h"
#include "pcache.h"
#include "vfsd.h"

#define DIRENT_HDR 19u /* offsetof(struct fastix_dirent64, d_name) */
#define MMAP_CAP   1024u

static struct hashtab mmap_tab;
static struct hashtab_slot mmap_slots[MMAP_CAP];
static uint64_t next_mmap_id = 1;

/* The vnode behind a vfsd-owned FD, or NULL with *err set. */
static struct vnode *fd_vnode(const struct client *c, int64_t fd, struct ofd **o, int64_t *err)
{
    *o = fd_get(c, fd);
    if (*o == NULL) {
        *err = -FASTIX_EBADF;
        return NULL;
    }
    if ((*o)->owner != FASTIX_OWNER_VFSD) {
        *err = -FASTIX_ESPIPE;
        return NULL;
    }
    return (*o)->v;
}

static int64_t do_read(struct ofd *o, struct vnode *v, uint32_t slot, uint64_t buf_u, uint64_t len,
                       uint64_t off)
{
    if ((o->flags & FASTIX_O_ACCMODE) == FASTIX_O_WRONLY) {
        return -FASTIX_EBADF;
    }
    if (vnode_is_dir(v)) {
        return -FASTIX_EISDIR;
    }
    if (len == 0) {
        return 0;
    }
    void *dst = uptr(slot, buf_u, len);
    return dst != NULL ? v->ops->read(v, off, dst, len) : -FASTIX_EFAULT;
}

static int64_t do_write(const struct client *c, struct ofd *o, struct vnode *v, uint64_t buf_u,
                        uint64_t len, uint64_t off)
{
    if ((o->flags & FASTIX_O_ACCMODE) == FASTIX_O_RDONLY) {
        return -FASTIX_EBADF;
    }
    if (len == 0) {
        return 0;
    }
    const void *src = uptr(c->slot, buf_u, len);
    if (src == NULL) {
        return -FASTIX_EFAULT;
    }
    int err = client_clear_suid(c, v);
    return err != 0 ? err : v->ops->write(v, off, src, len);
}

int64_t fs_read(struct client *c, const uint64_t a[6], uint32_t *owner)
{
    struct ofd *o = fd_get(c, (int64_t)a[0]);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    if (o->owner != FASTIX_OWNER_VFSD) {
        *owner = o->owner;
        return -FASTIX_ESTALEFD;
    }
    int64_t n = do_read(o, o->v, c->slot, a[1], a[2], o->pos);
    if (n > 0) {
        o->pos += (uint64_t)n;
    }
    return n;
}

int64_t fs_write(struct client *c, const uint64_t a[6], uint32_t *owner)
{
    struct ofd *o = fd_get(c, (int64_t)a[0]);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    if (o->owner != FASTIX_OWNER_VFSD) {
        *owner = o->owner;
        return -FASTIX_ESTALEFD;
    }
    if ((o->flags & FASTIX_O_APPEND) && vnode_is_reg(o->v)) {
        o->pos = (uint64_t)o->v->size; /* atomic: vfsd handles one call at a time */
    }
    int64_t n = do_write(c, o, o->v, a[1], a[2], o->pos);
    if (n > 0) {
        o->pos += (uint64_t)n;
    }
    return n;
}

int64_t fs_pread64(struct client *c, const uint64_t a[6])
{
    struct ofd *o;
    int64_t err;
    struct vnode *v = fd_vnode(c, (int64_t)a[0], &o, &err);
    if (v == NULL) {
        return err;
    }
    return (int64_t)a[3] < 0 ? -FASTIX_EINVAL : do_read(o, v, c->slot, a[1], a[2], a[3]);
}

int64_t fs_pwrite64(struct client *c, const uint64_t a[6])
{
    struct ofd *o;
    int64_t err;
    struct vnode *v = fd_vnode(c, (int64_t)a[0], &o, &err);
    if (v == NULL) {
        return err;
    }
    return (int64_t)a[3] < 0 ? -FASTIX_EINVAL : do_write(c, o, v, a[1], a[2], a[3]);
}

int64_t fs_lseek(struct client *c, const uint64_t a[6])
{
    struct ofd *o;
    int64_t err;
    struct vnode *v = fd_vnode(c, (int64_t)a[0], &o, &err);
    if (v == NULL) {
        return err;
    }
    if (vnode_is_chr(v)) {
        o->pos = 0;
        return 0;
    }
    int64_t off = (int64_t)a[1], base;
    switch (a[2]) {
    case FASTIX_SEEK_SET:
        base = 0;
        break;
    case FASTIX_SEEK_CUR:
        base = (int64_t)o->pos;
        break;
    case FASTIX_SEEK_END:
        base = v->size;
        break;
    default:
        return -FASTIX_EINVAL;
    }
    if ((off > 0 && base > INT64_MAX - off)) {
        return -FASTIX_EOVERFLOW;
    }
    if (base + off < 0) {
        return -FASTIX_EINVAL;
    }
    o->pos = (uint64_t)(base + off);
    return (int64_t)o->pos;
}

void fs_stat_ofd(const struct ofd *o, struct fastix_stat *st)
{
    if (o->owner == FASTIX_OWNER_VFSD) {
        vnode_stat(o->v, st);
        return;
    }
    if (o->owner == FASTIX_OWNER_TTYD) {
        devfs_stat_tty_obj(o->obj, st);
        return;
    }
    if (o->owner == FASTIX_OWNER_NETD) {
        memset(st, 0, sizeof(*st));
        st->st_ino = o->obj;
        st->st_mode = FASTIX_S_IFSOCK | 0777u;
        st->st_nlink = 1;
        st->st_blksize = FASTIX_PAGE_SIZE;
        return;
    }
    memset(st, 0, sizeof(*st));
    st->st_ino = o->obj;
    st->st_mode = 0600u | (o->kind == FASTIX_OBJ_PIPE ? FASTIX_S_IFIFO : 0u);
    st->st_nlink = 1;
    st->st_blksize = FASTIX_PAGE_SIZE;
}

int64_t fs_fstat(struct client *c, const uint64_t a[6])
{
    const struct ofd *o = fd_get(c, (int64_t)a[0]);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    struct fastix_stat *st = uptr(c->slot, a[1], sizeof(*st));
    if (st == NULL) {
        return -FASTIX_EFAULT;
    }
    fs_stat_ofd(o, st);
    return 0;
}

int64_t fs_getdents64(struct client *c, const uint64_t a[6])
{
    struct ofd *o = fd_get(c, (int64_t)a[0]);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    if (o->owner != FASTIX_OWNER_VFSD || !vnode_is_dir(o->v)) {
        return -FASTIX_ENOTDIR;
    }
    uint8_t *buf = uptr(c->slot, a[1], a[2]);
    if (buf == NULL) {
        return -FASTIX_EFAULT;
    }
    uint64_t used = 0;
    struct dir_entry e;
    while (o->v->ops->readdir(o->v, o->pos, &e) == 1) {
        uint64_t reclen = (DIRENT_HDR + e.len + 1u + 7u) & ~7ull;
        if (used + reclen > a[2]) {
            if (used == 0) {
                return -FASTIX_EINVAL; /* buffer too small for even one entry */
            }
            break;
        }
        struct fastix_dirent64 *d = (struct fastix_dirent64 *)(void *)(buf + used);
        memset(d, 0, (size_t)reclen);
        d->d_ino = e.ino;
        d->d_off = (int64_t)e.cookie;
        d->d_reclen = (uint16_t)reclen;
        d->d_type = e.type;
        memcpy(d->d_name, e.name, e.len);
        used += reclen;
        o->pos = e.cookie;
    }
    return (int64_t)used;
}

int64_t fs_ftruncate(struct client *c, const uint64_t a[6])
{
    struct ofd *o = fd_get(c, (int64_t)a[0]);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    if ((int64_t)a[1] < 0 || o->owner != FASTIX_OWNER_VFSD || !vnode_is_reg(o->v) ||
        (o->flags & FASTIX_O_ACCMODE) == FASTIX_O_RDONLY) {
        return -FASTIX_EINVAL;
    }
    int err = client_clear_suid(c, o->v);
    return err != 0 ? err : o->v->ops->truncate(o->v, a[1]);
}

int64_t fs_chmod_vnode(struct vnode *v, const struct cred *cr, uint64_t mode)
{
    if (v->mnt->read_only) {
        return -FASTIX_EROFS;
    }
    if (cr->uid != 0 && cr->uid != v->uid) {
        return -FASTIX_EPERM;
    }
    uint32_t m = (uint32_t)mode & FASTIX_S_IALLUGO;
    if (cr->uid != 0 && !cred_in_group(cr, v->gid)) {
        m &= ~FASTIX_S_ISGID; /* only group members may set set-group-ID */
    }
    v->mode = (v->mode & FASTIX_S_IFMT) | m;
    vfs_now(&v->ctime);
    return v->ops->setattr != NULL ? v->ops->setattr(v) : 0;
}

int64_t fs_fchmod(struct client *c, const uint64_t a[6])
{
    struct ofd *o = fd_get(c, (int64_t)a[0]);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    if (o->owner != FASTIX_OWNER_VFSD) {
        return -FASTIX_EINVAL;
    }
    struct cred cr = client_cred(c);
    return fs_chmod_vnode(o->v, &cr, a[1]);
}

/* ---- fsync / fdatasync / sync / syncfs ---- */

int64_t fs_fsync(struct client *c, const uint64_t a[6])
{
    const struct ofd *o = fd_get(c, (int64_t)a[0]);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    if (o->owner != FASTIX_OWNER_VFSD) {
        return -FASTIX_EINVAL;
    }
    return pcache_sync_vnode(o->v);
}

/* Lets a disk filesystem put what it keeps in memory into the cache and flush its metadata. */
static int sync_fs_of(const struct mount *m)
{
    struct vnode *root = m->root;
    return root->ops->sync_fs != NULL ? root->ops->sync_fs(root) : 0;
}

int64_t fs_sync(void)
{
    int first = pcache_sync_mount(NULL);
    for (uint32_t i = 0; i < VFS_MAX_MOUNTS; i++) {
        const struct mount *m = vfs_mount_at(i);
        int err = m != NULL ? sync_fs_of(m) : 0;
        first = first != 0 ? first : err;
    }
    return first;
}

int64_t fs_syncfs(struct client *c, const uint64_t a[6])
{
    const struct ofd *o = fd_get(c, (int64_t)a[0]);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    if (o->owner != FASTIX_OWNER_VFSD || o->v->mnt == NULL) {
        return -FASTIX_EINVAL;
    }
    int err = pcache_sync_mount(o->v->mnt);
    int serr = sync_fs_of(o->v->mnt);
    return err != 0 ? err : serr;
}

/* ---- file-backed mmap / msync work items (procd -> vfsd) ---- */

void fs_mmap_init(void)
{
    (void)hashtab_init(&mmap_tab, mmap_slots, MMAP_CAP);
}

int64_t fs_mmap_open(struct client *c, const uint64_t a[4], uint64_t out_extra[4])
{
    int64_t fd = (int64_t)(int32_t)a[0];
    uint32_t prot = (uint32_t)a[1];
    uint32_t flags = (uint32_t)a[2];
    const struct ofd *o = fd_get(c, fd);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    if (o->owner != FASTIX_OWNER_VFSD || !o->v->use_pcache) {
        return -FASTIX_ENODEV;
    }
    uint32_t acc = o->flags & FASTIX_O_ACCMODE;
    bool is_shared = (flags & FASTIX_MAP_TYPE) == FASTIX_MAP_SHARED;
    if (acc == FASTIX_O_WRONLY ||
        (is_shared && (prot & FASTIX_PROT_WRITE) && acc != FASTIX_O_RDWR)) {
        return -FASTIX_EACCES;
    }
    struct vnode *v = o->v;
    if (v->mmap_id == 0) {
        uint64_t id = next_mmap_id++;
        int err = hashtab_set(&mmap_tab, id, v, NULL);
        if (err != 0) {
            return -FASTIX_ENOMEM;
        }
        v->mmap_id = id;
    }
    v->mmap_refs++;
    vnode_get(v);
    out_extra[0] = v->mmap_id;
    out_extra[1] = (acc == FASTIX_O_RDWR) ? 1u : 0u;
    return 0;
}

int64_t fs_mmap_close(uint64_t vnode_id, uint64_t open_count)
{
    struct vnode *v = hashtab_get(&mmap_tab, vnode_id);
    if (v == NULL) {
        return 0;
    }
    for (uint64_t i = 0; i < open_count && v->mmap_refs > 0; i++) {
        v->mmap_refs--;
        if (v->mmap_refs == 0) {
            (void)hashtab_del(&mmap_tab, vnode_id);
            v->mmap_id = 0;
        }
        vnode_put(v);
    }
    return 0;
}

int64_t fs_mmap_fault(uint64_t vnode_id, uint64_t page_idx, uint64_t fault_flags,
                      uint64_t out_extra[4])
{
    struct vnode *v = hashtab_get(&mmap_tab, vnode_id);
    if (v == NULL) {
        return -FASTIX_EINVAL;
    }
    if (v->size <= 0 ||
        page_idx >= ((uint64_t)v->size + FASTIX_PAGE_SIZE - 1u) / FASTIX_PAGE_SIZE) {
        return -FASTIX_ERANGE; /* past EOF -> procd delivers SIGBUS */
    }
    bool is_write = (fault_flags & 1u) != 0;
    bool is_shared = (fault_flags & 2u) != 0;
    if (is_write && is_shared && v->mnt->read_only) {
        return -FASTIX_EROFS;
    }
    struct pc_page *pg = NULL;
    int err = pcache_get_page(v, page_idx, false, false, &pg);
    if (err == 0 && is_write && is_shared && v->ops->page_mkwrite != NULL) {
        pcache_pin(pg);
        err = v->ops->page_mkwrite(v, page_idx); /* disk blocks first, else SIGBUS */
        pcache_unpin(pg);
    }
    if (err != 0) {
        return err;
    }
    if (is_write && is_shared) {
        pcache_mark_dirty(pg);
        vfs_now(&v->ctime);
        v->mtime = v->ctime;
    }
    out_extra[0] = pg->pc_id;
    return 0;
}

int64_t fs_msync(uint64_t vnode_id, uint64_t start_page, uint64_t end_page)
{
    struct vnode *v = hashtab_get(&mmap_tab, vnode_id);
    if (v == NULL) {
        return 0;
    }
    return pcache_sync_range(v, start_page, end_page);
}
