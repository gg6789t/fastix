/* cpiofs.c - unpacks SVR4 newc CPIO initramfs into root tmpfs (see cpiofs.h). */
#include <fastix/config.h>
#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <libos/cpio.h>
#include <libos/mem.h>

#include "cpiofs.h"

#define MAX_HARDLINKS 64

struct hlink_rec {
    uint32_t devmajor;
    uint32_t devminor;
    uint32_t ino;
    struct vnode *v;
};

struct unpack_ctx {
    struct hlink_rec links[MAX_HARDLINKS];
    size_t n_links;
};

static struct vnode *hlink_find(const struct unpack_ctx *ctx, const struct cpio_entry *e)
{
    for (size_t i = 0; i < ctx->n_links; i++) {
        if (ctx->links[i].ino == e->ino && ctx->links[i].devmajor == e->devmajor &&
            ctx->links[i].devminor == e->devminor) {
            return ctx->links[i].v;
        }
    }
    return NULL;
}

static void hlink_add(struct unpack_ctx *ctx, const struct cpio_entry *e, struct vnode *v)
{
    if (ctx->n_links >= MAX_HARDLINKS) {
        return;
    }
    vnode_get(v);
    ctx->links[ctx->n_links++] = (struct hlink_rec){
        .devmajor = e->devmajor,
        .devminor = e->devminor,
        .ino = e->ino,
        .v = v,
    };
}

static void hlink_release(struct unpack_ctx *ctx)
{
    for (size_t i = 0; i < ctx->n_links; i++) {
        vnode_put(ctx->links[i].v);
    }
    ctx->n_links = 0;
}

/* Walks/creates parent directories of `path` and returns the parent dir + leaf component. */
static int ensure_parent(struct vnode *root, const char *path, size_t len, struct vnode **dir_out,
                         const char **leaf_out, size_t *leaf_len_out)
{
    while (len > 0 && path[len - 1] == '/') {
        len--;
    }
    if (len == 0 || (len == 1 && path[0] == '.')) {
        *dir_out = NULL;
        *leaf_out = NULL;
        *leaf_len_out = 0;
        return 0;
    }

    struct vnode *cur = root;
    vnode_get(cur);
    struct cred root_cr = { .uid = 0, .gid = 0 };
    size_t i = 0;

    for (;;) {
        while (i < len && path[i] == '/') {
            i++;
        }
        size_t start = i;
        while (i < len && path[i] != '/') {
            i++;
        }
        size_t clen = i - start;
        if (clen == 0 || clen > FASTIX_NAME_MAX) {
            vnode_put(cur);
            return -FASTIX_EINVAL;
        }
        size_t next_i = i;
        while (next_i < len && path[next_i] == '/') {
            next_i++;
        }
        if (next_i >= len) {
            *dir_out = cur;
            *leaf_out = path + start;
            *leaf_len_out = clen;
            return 0;
        }
        if (clen == 1 && path[start] == '.') {
            i = next_i;
            continue;
        }
        struct vnode *child = NULL;
        int err = cur->ops->lookup(cur, path + start, clen, &child);
        if (err == -FASTIX_ENOENT) {
            err = cur->ops->create(cur, path + start, clen, FASTIX_S_IFDIR | 0755u, &root_cr, NULL,
                                   0, &child);
        }
        vnode_put(cur);
        if (err != 0) {
            return err;
        }
        child = vnode_cross_down(child);
        if (!vnode_is_dir(child)) {
            vnode_put(child);
            return -FASTIX_ENOTDIR;
        }
        cur = child;
        i = next_i;
    }
}

static int write_all(struct vnode *v, const uint8_t *data, size_t size)
{
    size_t off = 0;
    while (off < size) {
        int64_t n = v->ops->write(v, off, data + off, size - off);
        if (n < 0) {
            return (int)n;
        }
        if (n == 0) {
            return -FASTIX_ENOSPC;
        }
        off += (size_t)n;
    }
    return 0;
}

static int unpack_entry(struct unpack_ctx *ctx, struct vnode *root, const struct cpio_entry *e)
{
    struct vnode *dir = NULL;
    const char *leaf = NULL;
    size_t leaf_len = 0;
    int err = ensure_parent(root, e->name, e->name_len, &dir, &leaf, &leaf_len);
    if (err != 0 || dir == NULL) {
        return err;
    }
    if ((leaf_len == 1 && leaf[0] == '.') || (leaf_len == 2 && leaf[0] == '.' && leaf[1] == '.')) {
        vnode_put(dir);
        return 0;
    }

    uint32_t fmt = e->mode & FASTIX_S_IFMT;
    uint32_t perm = e->mode & FASTIX_S_IALLUGO;
    struct cred cr = { .uid = e->uid, .gid = e->gid };

    if (fmt == FASTIX_S_IFDIR) {
        struct vnode *v = NULL;
        err = dir->ops->lookup(dir, leaf, leaf_len, &v);
        if (err == -FASTIX_ENOENT) {
            err = dir->ops->create(dir, leaf, leaf_len, FASTIX_S_IFDIR | perm, &cr, NULL, 0, &v);
        } else if (err == 0) {
            v = vnode_cross_down(v);
            if (!vnode_is_dir(v)) {
                err = -FASTIX_EEXIST;
            } else {
                v->mode = FASTIX_S_IFDIR | perm;
                v->uid = e->uid;
                v->gid = e->gid;
            }
        }
        if (v != NULL) {
            vnode_put(v);
        }
    } else if (fmt == FASTIX_S_IFREG) {
        struct vnode *existing = e->nlink > 1 ? hlink_find(ctx, e) : NULL;
        if (existing != NULL) {
            err = dir->mnt == existing->mnt ? dir->ops->link(dir, leaf, leaf_len, existing)
                                            : -FASTIX_EXDEV;
            if (err == 0 && e->size > 0 && existing->size == 0) {
                err = write_all(existing, e->data, e->size);
            }
        } else {
            struct vnode *v = NULL;
            err = dir->ops->create(dir, leaf, leaf_len, FASTIX_S_IFREG | perm, &cr, NULL, 0, &v);
            if (err == 0 && e->size > 0) {
                err = write_all(v, e->data, e->size);
            }
            if (err == 0 && e->nlink > 1) {
                hlink_add(ctx, e, v);
            }
            if (v != NULL) {
                vnode_put(v);
            }
        }
    } else if (fmt == FASTIX_S_IFLNK) {
        if (e->size == 0 || e->size >= FASTIX_PATH_MAX) {
            err = -FASTIX_EINVAL;
        } else {
            struct vnode *v = NULL;
            err = dir->ops->create(dir, leaf, leaf_len, FASTIX_S_IFLNK | 0777u, &cr,
                                   (const char *)e->data, e->size, &v);
            if (v != NULL) {
                vnode_put(v);
            }
        }
    } else {
        /* Ignore unsupported special node types (devfs provides /dev nodes). */
        err = 0;
    }

    vnode_put(dir);
    return err;
}

int cpio_unpack(struct vnode *root, const void *archive, size_t len)
{
    if (root == NULL || !vnode_is_dir(root) || archive == NULL) {
        return -FASTIX_EINVAL;
    }
    struct unpack_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));

    size_t cursor = 0;
    struct cpio_entry e;
    int err = 0;
    for (;;) {
        int r = cpio_next(archive, len, &cursor, &e);
        if (r < 0) {
            err = r;
            break;
        }
        if (r == 0) {
            break;
        }
        err = unpack_entry(&ctx, root, &e);
        if (err != 0) {
            break;
        }
    }
    hlink_release(&ctx);
    return err;
}
