/*
 * fs_attr.c - vfsd attribute, statfs, ioctl, and getrandom calls (Phase 5 Step 5D).
 * Handles ioctl, statfs/fstatfs, utimensat (and futimens), fchown/fchownat, getrandom.
 */
#include <stdbool.h>
#include <stdint.h>

#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/sys_abi.h>
#include <fastix/time_abi.h>
#include <libos/mem.h>

#include "devfs.h"
#include "fsops.h"
#include "vfsd.h"

/* ---- ioctl ---- */

int64_t fs_ioctl(struct client *c, const uint64_t a[6], uint32_t *owner)
{
    int64_t fd = (int64_t)a[0];
    uint64_t req = (uint32_t)a[1];
    struct ofd *o = fd_get(c, fd);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    switch (req) {
    case FASTIX_FIOCLEX:
        return sys_fcntl(c, fd, FASTIX_F_SETFD, FASTIX_FD_CLOEXEC);
    case FASTIX_FIONCLEX:
        return sys_fcntl(c, fd, FASTIX_F_SETFD, 0);
    case FASTIX_FIONBIO: {
        const int32_t *vp = uptr(c->slot, a[2], sizeof(*vp));
        if (vp == NULL) {
            return -FASTIX_EFAULT;
        }
        uint32_t fl = *vp != 0 ? (o->flags | FASTIX_O_NONBLOCK) : (o->flags & ~FASTIX_O_NONBLOCK);
        return sys_fcntl(c, fd, FASTIX_F_SETFL, fl);
    }
    default:
        break;
    }
    if (o->owner == FASTIX_OWNER_TTYD || o->owner == FASTIX_OWNER_NETD) {
        *owner = o->owner;
        return -FASTIX_ESTALEFD;
    }
    if (req == FASTIX_FIONREAD) {
        int32_t *out = uptr(c->slot, a[2], sizeof(*out));
        if (out == NULL) {
            return -FASTIX_EFAULT;
        }
        if (o->owner != FASTIX_OWNER_VFSD || !vnode_is_reg(o->v)) {
            return -FASTIX_ENOTTY;
        }
        int64_t rem = (uint64_t)o->v->size > o->pos ? o->v->size - (int64_t)o->pos : 0;
        *out = rem > INT32_MAX ? INT32_MAX : (int32_t)rem;
        return 0;
    }
    return -FASTIX_ENOTTY;
}

/* ---- statfs / fstatfs ---- */

static bool is_procfs(const char *s)
{
    static const char tag[] = "procfs";
    if (s == NULL) {
        return false;
    }
    for (size_t i = 0; i < sizeof(tag); i++) {
        if (s[i] != tag[i]) {
            return false;
        }
    }
    return true;
}

static int64_t fill_statfs_mount(const struct mount *m, struct fastix_statfs *st)
{
    memset(st, 0, sizeof(*st));
    if (m != NULL && m->root->ops->statfs != NULL) {
        int err = m->root->ops->statfs(m->root, st);
        if (err != 0) {
            return err;
        }
    } else {
        st->f_type =
            (m != NULL && is_procfs(m->fs_type)) ? FASTIX_PROC_SUPER_MAGIC : FASTIX_TMPFS_MAGIC;
        st->f_bsize = FASTIX_PAGE_SIZE;
        st->f_frsize = FASTIX_PAGE_SIZE;
        st->f_namelen = FASTIX_NAME_MAX;
    }
    if (m != NULL && m->read_only) {
        st->f_flags |= FASTIX_ST_RDONLY;
    }
    st->f_fsid[0] = m != NULL ? (int32_t)m->id : 0;
    return 0;
}

int64_t fs_statfs(struct client *c, const uint64_t a[6])
{
    struct fastix_statfs *st = uptr(c->slot, a[1], sizeof(*st));
    if (st == NULL) {
        return -FASTIX_EFAULT;
    }
    struct walk w;
    int64_t err = fs_walk_at(c, FASTIX_AT_FDCWD, a[0], WALK_FOLLOW, &w);
    if (err == 0) {
        err = fill_statfs_mount(w.v->mnt, st);
    }
    walk_done(&w);
    return err;
}

int64_t fs_fstatfs(struct client *c, const uint64_t a[6])
{
    struct fastix_statfs *st = uptr(c->slot, a[1], sizeof(*st));
    if (st == NULL) {
        return -FASTIX_EFAULT;
    }
    const struct ofd *o = fd_get(c, (int64_t)a[0]);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    if (o->owner != FASTIX_OWNER_VFSD) {
        memset(st, 0, sizeof(*st));
        st->f_type =
            o->owner == FASTIX_OWNER_TTYD
                ? FASTIX_DEVFS_MAGIC
                : (o->owner == FASTIX_OWNER_NETD ? FASTIX_SOCKFS_MAGIC : FASTIX_PIPEFS_MAGIC);
        st->f_bsize = FASTIX_PAGE_SIZE;
        st->f_frsize = FASTIX_PAGE_SIZE;
        st->f_namelen = FASTIX_NAME_MAX;
        return 0;
    }
    return fill_statfs_mount(o->v->mnt, st);
}

/* ---- utimensat / futimens ---- */

static bool ts_spec_ok(const struct fastix_timespec *t)
{
    if (t->tv_nsec == FASTIX_UTIME_NOW || t->tv_nsec == FASTIX_UTIME_OMIT) {
        return true;
    }
    return t->tv_nsec >= 0 && t->tv_nsec < (int64_t)FASTIX_NSEC_PER_SEC;
}

static int64_t apply_utimes(struct vnode *v, const struct cred *cr,
                            const struct fastix_timespec *ts)
{
    if (ts != NULL && ts[0].tv_nsec == FASTIX_UTIME_OMIT && ts[1].tv_nsec == FASTIX_UTIME_OMIT) {
        return 0;
    }
    if (v->mnt->read_only) {
        return -FASTIX_EROFS;
    }
    bool to_now =
        ts == NULL || (ts[0].tv_nsec == FASTIX_UTIME_NOW && ts[1].tv_nsec == FASTIX_UTIME_NOW);
    if (cr->uid != 0 && cr->uid != v->uid) {
        if (!to_now) {
            return -FASTIX_EPERM;
        }
        int err = vnode_access(v, cr, FASTIX_W_OK);
        if (err != 0) {
            return err;
        }
    }
    struct fastix_timespec now;
    vfs_now(&now);
    if (ts == NULL) {
        v->atime = now;
        v->mtime = now;
    } else {
        if (ts[0].tv_nsec == FASTIX_UTIME_NOW) {
            v->atime = now;
        } else if (ts[0].tv_nsec != FASTIX_UTIME_OMIT) {
            v->atime = ts[0];
        }
        if (ts[1].tv_nsec == FASTIX_UTIME_NOW) {
            v->mtime = now;
        } else if (ts[1].tv_nsec != FASTIX_UTIME_OMIT) {
            v->mtime = ts[1];
        }
    }
    v->ctime = now;
    return v->ops->setattr != NULL ? v->ops->setattr(v) : 0;
}

int64_t fs_utimensat(struct client *c, const uint64_t a[6])
{
    uint64_t flags = a[3];
    if ((flags & ~(uint64_t)FASTIX_AT_SYMLINK_NOFOLLOW) != 0) {
        return -FASTIX_EINVAL;
    }
    const struct fastix_timespec *ts = NULL;
    if (a[2] != 0) {
        ts = uptr(c->slot, a[2], 2u * sizeof(*ts));
        if (ts == NULL) {
            return -FASTIX_EFAULT;
        }
        if (!ts_spec_ok(&ts[0]) || !ts_spec_ok(&ts[1])) {
            return -FASTIX_EINVAL;
        }
    }
    struct cred cr = client_cred(c);
    if (a[1] == 0) { /* Linux/musl futimens(fd, times) passes path == NULL */
        if (flags != 0) {
            return -FASTIX_EINVAL;
        }
        if ((int32_t)a[0] == FASTIX_AT_FDCWD) {
            return -FASTIX_EFAULT;
        }
        const struct ofd *o = fd_get(c, (int64_t)a[0]);
        if (o == NULL) {
            return -FASTIX_EBADF;
        }
        return o->owner != FASTIX_OWNER_VFSD ? 0 : apply_utimes(o->v, &cr, ts);
    }
    struct walk w;
    unsigned wf = (flags & FASTIX_AT_SYMLINK_NOFOLLOW) ? 0u : WALK_FOLLOW;
    int64_t err = fs_walk_at(c, (int64_t)a[0], a[1], wf, &w);
    if (err == 0) {
        err = apply_utimes(w.v, &cr, ts);
    }
    walk_done(&w);
    return err;
}

/* ---- fchown / fchownat ---- */

static int64_t chown_vnode(struct vnode *v, const struct cred *cr, uint32_t uid, uint32_t gid)
{
    if (cr->uid != 0) {
        if (uid != UINT32_MAX && uid != v->uid) {
            return -FASTIX_EPERM;
        }
        if (gid != UINT32_MAX && gid != v->gid && (cr->uid != v->uid || !cred_in_group(cr, gid))) {
            return -FASTIX_EPERM;
        }
    }
    if (uid == UINT32_MAX && gid == UINT32_MAX) {
        return 0;
    }
    if (v->mnt->read_only) {
        return -FASTIX_EROFS;
    }
    if (uid != UINT32_MAX) {
        v->uid = uid;
    }
    if (gid != UINT32_MAX) {
        v->gid = gid;
    }
    if (vnode_is_reg(v)) {
        v->mode &= ~FASTIX_S_ISUID;
        if ((v->mode & 0010u) != 0) {
            v->mode &= ~FASTIX_S_ISGID;
        }
    }
    vfs_now(&v->ctime);
    return v->ops->setattr != NULL ? v->ops->setattr(v) : 0;
}

int64_t fs_fchown(struct client *c, const uint64_t a[6])
{
    const struct ofd *o = fd_get(c, (int64_t)a[0]);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    if (o->owner != FASTIX_OWNER_VFSD) {
        return 0;
    }
    struct cred cr = client_cred(c);
    return chown_vnode(o->v, &cr, (uint32_t)a[1], (uint32_t)a[2]);
}

int64_t fs_fchownat(struct client *c, const uint64_t a[6])
{
    uint64_t flags = a[4];
    if ((flags & ~(uint64_t)(FASTIX_AT_SYMLINK_NOFOLLOW | FASTIX_AT_EMPTY_PATH)) != 0) {
        return -FASTIX_EINVAL;
    }
    struct cred cr = client_cred(c);
    const char *first = uptr(c->slot, a[1], 1);
    if ((flags & FASTIX_AT_EMPTY_PATH) && first != NULL && *first == '\0') {
        if ((int32_t)a[0] == FASTIX_AT_FDCWD) {
            return chown_vnode(c->cwd, &cr, (uint32_t)a[2], (uint32_t)a[3]);
        }
        const struct ofd *o = fd_get(c, (int64_t)a[0]);
        if (o == NULL) {
            return -FASTIX_EBADF;
        }
        return o->owner != FASTIX_OWNER_VFSD
                   ? 0
                   : chown_vnode(o->v, &cr, (uint32_t)a[2], (uint32_t)a[3]);
    }
    struct walk w;
    unsigned wf = (flags & FASTIX_AT_SYMLINK_NOFOLLOW) ? 0u : WALK_FOLLOW;
    int64_t err = fs_walk_at(c, (int64_t)a[0], a[1], wf, &w);
    if (err == 0) {
        err = chown_vnode(w.v, &cr, (uint32_t)a[2], (uint32_t)a[3]);
    }
    walk_done(&w);
    return err;
}

/* ---- getrandom ---- */

int64_t fs_getrandom(struct client *c, const uint64_t a[6])
{
    uint32_t flags = (uint32_t)a[2];
    if ((flags & ~(uint32_t)(FASTIX_GRND_NONBLOCK | FASTIX_GRND_RANDOM)) != 0) {
        return -FASTIX_EINVAL;
    }
    if (a[1] == 0) {
        return 0;
    }
    void *dst = uptr(c->slot, a[0], (size_t)a[1]);
    if (dst == NULL) {
        return -FASTIX_EFAULT;
    }
    return devfs_getrandom(dst, (size_t)a[1], flags);
}

/* ---- netd AF_UNIX socket vnode bind/resolve ---- */

static struct walk net_walk;

static uint64_t vnode_sock_key(const struct vnode *v)
{
    uint64_t mid = v->mnt != NULL ? (uint64_t)v->mnt->id : 0u;
    return (mid << 32) | (v->ino & 0xFFFFFFFFULL);
}

int64_t fs_netd_bind_sock(uint32_t slot, uint32_t pid, uint64_t path_u, uint64_t *key_out)
{
    struct client *c = client_find_slot(slot, pid);
    if (c == NULL) {
        return -FASTIX_ESRCH;
    }
    int64_t err = fs_walk_at(c, FASTIX_AT_FDCWD, path_u, WALK_PARENT, &net_walk);
    if (err == 0 &&
        (net_walk.len == 0 || net_walk.v != NULL || name_is_dot(net_walk.name, net_walk.len))) {
        err = -FASTIX_EADDRINUSE;
    } else if (err == 0 && net_walk.slash) {
        err = -FASTIX_ENOENT;
    }
    if (err == 0) {
        struct cred cr = client_cred(c);
        err = vnode_access(net_walk.dir, &cr, FASTIX_W_OK | FASTIX_X_OK);
        if (err == 0) {
            uint32_t mode = FASTIX_S_IFSOCK | (0777u & ~client_umask(c));
            struct vnode *v = NULL;
            err = net_walk.dir->ops->create(net_walk.dir, net_walk.name, net_walk.len, mode, &cr,
                                            NULL, 0, &v);
            if (err == 0) {
                *key_out = vnode_sock_key(v);
                vnode_put(v);
            }
        }
    }
    walk_done(&net_walk);
    return err;
}

int64_t fs_netd_resolve_sock(uint32_t slot, uint32_t pid, uint64_t path_u, uint64_t *key_out)
{
    struct client *c = client_find_slot(slot, pid);
    if (c == NULL) {
        return -FASTIX_ESRCH;
    }
    int64_t err = fs_walk_at(c, FASTIX_AT_FDCWD, path_u, WALK_FOLLOW, &net_walk);
    if (err == 0 && (net_walk.v->mode & FASTIX_S_IFMT) != FASTIX_S_IFSOCK) {
        err = -FASTIX_ECONNREFUSED;
    }
    if (err == 0) {
        struct cred cr = client_cred(c);
        err = vnode_access(net_walk.v, &cr, FASTIX_W_OK);
    }
    if (err == 0) {
        *key_out = vnode_sock_key(net_walk.v);
    }
    walk_done(&net_walk);
    return err;
}
