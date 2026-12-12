/* ext2_dir.c - ext2 directories: linear entry lists in directory blocks (see ext2.h). */
#include <fastix/errno.h>
#include <libos/mem.h>

#include "ext2.h"

#define NO_PREV  UINT32_MAX
#define DOT_REC  12u /* "." record: header + 1 name byte, 4-byte aligned */
#define DOT_SLOT 0u
#define DD_SLOT  DOT_REC

/* What to look for: a name, or (ino != 0) the entry naming inode `ino` other than . and .. */
struct dmatch {
    const char *name;
    size_t len;
    uint32_t ino;
};

/* A found entry: its block stays pinned until ext2_bput(&s->b). */
struct dslot {
    struct ebuf b;
    uint32_t off;
    uint32_t prev; /* previous record in the block, or NO_PREV */
};

static bool is_dots(const uint8_t *name, uint32_t nl)
{
    return (nl == 1u && name[0] == '.') || (nl == 2u && name[0] == '.' && name[1] == '.');
}

/* Length of the record at `off` of a directory block, or 0 if it is damaged. */
static uint32_t rec_check(const struct ext2_fs *fs, const uint8_t *blk, uint32_t off)
{
    if (off > fs->bs - DE_HDR) {
        return 0;
    }
    uint32_t rec = ld16(blk + off + DE_REC_LEN);
    uint32_t nl = blk[off + DE_NAME_LEN];
    if (rec < DE_HDR || (rec & 3u) != 0 || rec > fs->bs - off || de_need(nl) > rec ||
        ld32(blk + off + DE_INODE) > fs->inodes_count) {
        return 0;
    }
    return rec;
}

static int dir_block(struct enode *d, uint64_t fb, struct ebuf *b)
{
    uint32_t pb = 0;
    int err = ext2_bmap(d, fb, BMAP_LOOKUP, &pb);
    if (err == 0 && pb == 0) {
        err = -FASTIX_EUCLEAN; /* directories have no holes */
    }
    return err == 0 ? ext2_bget(d->fs, pb, b) : err;
}

static bool rec_matches(const uint8_t *de, const struct dmatch *m)
{
    uint32_t ino = ld32(de + DE_INODE);
    uint32_t nl = de[DE_NAME_LEN];
    if (ino == 0) {
        return false;
    }
    if (m->ino != 0) {
        return ino == m->ino && !is_dots(de + DE_HDR, nl);
    }
    return nl == m->len && memcmp(de + DE_HDR, m->name, nl) == 0;
}

static int dfind(struct enode *d, const struct dmatch *m, struct dslot *s)
{
    struct ext2_fs *fs = d->fs;
    uint64_t nblk = (uint64_t)d->v.size >> fs->log_bs;
    for (uint64_t fb = 0; fb < nblk; fb++) {
        int err = dir_block(d, fb, &s->b);
        if (err != 0) {
            return err;
        }
        uint32_t off = 0, prev = NO_PREV;
        while (off < fs->bs) {
            uint32_t rec = rec_check(fs, s->b.p, off);
            if (rec == 0) {
                ext2_bput(&s->b);
                return -FASTIX_EUCLEAN;
            }
            if (rec_matches(s->b.p + off, m)) {
                s->off = off;
                s->prev = prev;
                return 0;
            }
            prev = off;
            off += rec;
        }
        ext2_bput(&s->b);
    }
    return -FASTIX_ENOENT;
}

/* Inode number named by `name` in d (0 if absent), or an error. */
static int name_ino(struct enode *d, const char *name, size_t len, uint32_t *ino)
{
    struct dmatch m = { name, len, 0 };
    struct dslot s;
    int err = dfind(d, &m, &s);
    *ino = 0;
    if (err == 0) {
        *ino = ld32(s.b.p + s.off + DE_INODE);
        ext2_bput(&s.b);
    }
    return err == -FASTIX_ENOENT ? 0 : err;
}

static uint8_t ftype_of(uint32_t mode)
{
    switch (mode & FASTIX_S_IFMT) {
    case FASTIX_S_IFREG:
        return EXT2_FT_REG;
    case FASTIX_S_IFDIR:
        return EXT2_FT_DIR;
    case FASTIX_S_IFLNK:
        return EXT2_FT_LNK;
    case FASTIX_S_IFCHR:
        return EXT2_FT_CHR;
    case FASTIX_S_IFBLK:
        return EXT2_FT_BLK;
    case FASTIX_S_IFIFO:
        return EXT2_FT_FIFO;
    default:
        return EXT2_FT_SOCK;
    }
}

static void write_rec(const struct ext2_fs *fs, uint8_t *de, uint32_t ino, uint32_t rec,
                      const char *name, size_t len, uint8_t ftype)
{
    st32(de + DE_INODE, ino);
    st16(de + DE_REC_LEN, rec);
    de[DE_NAME_LEN] = (uint8_t)len;
    de[DE_TYPE] = (fs->incompat & EXT2_INCOMPAT_FILETYPE) != 0 ? ftype : 0u;
    memcpy(de + DE_HDR, name, len);
}

/* A changed directory is no longer a valid hashed (htree) index: other systems must fall
 * back to reading it linearly, as Linux's own ext2 driver does. */
static void dir_changed(struct enode *d)
{
    d->flags &= ~EXT2_INDEX_FL;
    ext2_touch(&d->v, true);
}

/* Puts the entry into free room of an existing block; 1 if done, 0 if no room. */
static int add_in_block(struct enode *d, uint64_t fb, const char *name, size_t len, uint32_t ino,
                        uint8_t ftype)
{
    struct ext2_fs *fs = d->fs;
    struct ebuf b;
    int err = dir_block(d, fb, &b);
    if (err != 0) {
        return err;
    }
    uint32_t need = de_need((uint32_t)len);
    for (uint32_t off = 0, rec = 0; off < fs->bs; off += rec) {
        rec = rec_check(fs, b.p, off);
        if (rec == 0) {
            ext2_bput(&b);
            return -FASTIX_EUCLEAN;
        }
        uint8_t *de = b.p + off;
        uint32_t used = ld32(de + DE_INODE) != 0 ? de_need(de[DE_NAME_LEN]) : 0u;
        if (rec - used >= need) {
            if (used != 0) {
                st16(de + DE_REC_LEN, used); /* split: the old entry keeps what it needs */
            }
            write_rec(fs, de + used, ino, rec - used, name, len, ftype);
            ext2_bdirty(&b, off, rec);
            ext2_bput(&b);
            return 1;
        }
    }
    ext2_bput(&b);
    return 0;
}

static int add_entry(struct enode *d, const char *name, size_t len, uint32_t ino, uint8_t ftype)
{
    struct ext2_fs *fs = d->fs;
    uint64_t nblk = (uint64_t)d->v.size >> fs->log_bs;
    for (uint64_t fb = 0; fb < nblk; fb++) {
        int r = add_in_block(d, fb, name, len, ino, ftype);
        if (r != 0) {
            if (r > 0) {
                dir_changed(d);
            }
            return r > 0 ? 0 : r;
        }
    }
    uint32_t pb = 0;
    struct ebuf b;
    int err = ext2_bmap(d, nblk, BMAP_CREATE, &pb);
    if (err == 0) {
        err = ext2_bnew(fs, pb, &b);
    }
    if (err != 0) {
        ext2_note_err(fs, ext2_free_blocks(d, nblk)); /* no block past the end */
        return err;
    }
    write_rec(fs, b.p, ino, fs->bs, name, len, ftype);
    ext2_bput(&b);
    d->v.size += (int64_t)fs->bs;
    dir_changed(d);
    return 0;
}

/* Removes the entry at slot s (merging it into the previous record) and unpins it. */
static void remove_at(struct dslot *s)
{
    uint8_t *de = s->b.p + s->off;
    if (s->prev != NO_PREV) {
        uint8_t *pd = s->b.p + s->prev;
        st16(pd + DE_REC_LEN, ld16(pd + DE_REC_LEN) + ld16(de + DE_REC_LEN));
        ext2_bdirty(&s->b, s->prev, DE_HDR);
    } else {
        st32(de + DE_INODE, 0);
        ext2_bdirty(&s->b, s->off, DE_HDR);
    }
    ext2_bput(&s->b);
}

/* ".." of directory d: its slot (pinned) after checking the first two records. */
static int dotdot_slot(struct enode *d, struct dslot *s)
{
    int err = dir_block(d, 0, &s->b);
    if (err != 0) {
        return err;
    }
    const uint8_t *p = s->b.p;
    uint32_t rec = rec_check(d->fs, p, DOT_SLOT);
    uint32_t rec2 = rec != 0 ? rec_check(d->fs, p, rec) : 0u;
    if (rec2 == 0 || p[DOT_SLOT + DE_NAME_LEN] != 1u || p[rec + DE_NAME_LEN] != 2u ||
        !is_dots(p + rec + DE_HDR, 2u)) {
        ext2_bput(&s->b);
        return -FASTIX_EUCLEAN;
    }
    s->off = rec;
    s->prev = DOT_SLOT;
    return 0;
}

/* ---- vnode operations ---- */

int ext2_lookup(struct vnode *dir, const char *name, size_t len, struct vnode **out)
{
    uint32_t ino = 0;
    int err = name_ino(E(dir), name, len, &ino);
    if (err != 0 || ino == 0) {
        return err != 0 ? err : -FASTIX_ENOENT;
    }
    struct enode *e = NULL;
    err = ext2_iget(E(dir)->fs, ino, dir->mnt, &e);
    if (err == 0) {
        *out = &e->v;
    }
    return err;
}

static int init_dir(struct enode *e, const struct enode *parent)
{
    struct ext2_fs *fs = e->fs;
    uint32_t pb = 0;
    struct ebuf b;
    int err = ext2_bmap(e, 0, BMAP_CREATE, &pb);
    if (err == 0) {
        err = ext2_bnew(fs, pb, &b);
    }
    if (err == 0) {
        write_rec(fs, b.p, (uint32_t)e->v.ino, DOT_REC, ".", 1, EXT2_FT_DIR);
        write_rec(fs, b.p + DOT_REC, (uint32_t)parent->v.ino, fs->bs - DOT_REC, "..", 2,
                  EXT2_FT_DIR);
        ext2_bput(&b);
        e->v.size = (int64_t)fs->bs;
    }
    return err;
}

int ext2_create(struct vnode *dir, const char *name, size_t len, uint32_t mode,
                const struct cred *cr, const char *target, size_t tlen, struct vnode **out)
{
    struct enode *d = E(dir);
    uint32_t fmt = mode & FASTIX_S_IFMT;
    if (fmt != FASTIX_S_IFREG && fmt != FASTIX_S_IFDIR && fmt != FASTIX_S_IFLNK &&
        fmt != FASTIX_S_IFIFO && fmt != FASTIX_S_IFCHR && fmt != FASTIX_S_IFBLK &&
        fmt != FASTIX_S_IFSOCK) {
        return -FASTIX_EPERM;
    }
    if (fmt == FASTIX_S_IFDIR && dir->nlink >= EXT2_LINK_MAX) {
        return -FASTIX_EMLINK;
    }
    uint32_t ino = 0;
    int err = name_ino(d, name, len, &ino);
    if (err != 0 || ino != 0) {
        return err != 0 ? err : -FASTIX_EEXIST;
    }
    bool sgid_dir = (dir->mode & FASTIX_S_ISGID) != 0;
    if (sgid_dir && fmt == FASTIX_S_IFDIR) {
        mode |= FASTIX_S_ISGID; /* new directories inherit set-group-ID */
    }
    struct enode *e = NULL;
    err = ext2_inew(d, mode, cr->uid, sgid_dir ? dir->gid : cr->gid, &e);
    if (err != 0) {
        return err;
    }
    err = fmt == FASTIX_S_IFDIR   ? init_dir(e, d)
          : fmt == FASTIX_S_IFLNK ? ext2_set_link(e, target, tlen)
                                  : 0;
    if (err == 0) {
        err = add_entry(d, name, len, (uint32_t)e->v.ino, ftype_of(mode));
    }
    if (err != 0) {
        e->v.nlink = 0;
        vnode_put(&e->v); /* frees whatever it got */
        return err;
    }
    if (fmt == FASTIX_S_IFDIR) {
        dir->nlink++; /* the new directory's ".." */
    }
    *out = &e->v;
    return 0;
}

int ext2_link(struct vnode *dir, const char *name, size_t len, struct vnode *v)
{
    if (v->nlink >= EXT2_LINK_MAX) {
        return -FASTIX_EMLINK;
    }
    uint32_t ino = 0;
    int err = name_ino(E(dir), name, len, &ino);
    if (err != 0 || ino != 0) {
        return err != 0 ? err : -FASTIX_EEXIST;
    }
    err = add_entry(E(dir), name, len, (uint32_t)v->ino, ftype_of(v->mode));
    if (err == 0) {
        v->nlink++;
        ext2_touch(v, false);
    }
    return err;
}

/* Drops the link that a removed (or replaced) entry held on `e`, which lived in `dir`. */
static void drop_link(struct vnode *dir, struct enode *e)
{
    if (vnode_is_dir(&e->v)) {
        e->v.nlink = 0;
        dir->nlink--; /* its ".." */
    } else {
        e->v.nlink--;
    }
    ext2_touch(&e->v, false);
}

int ext2_unlink(struct vnode *dir, const char *name, size_t len)
{
    struct enode *d = E(dir);
    struct dmatch m = { name, len, 0 };
    struct dslot s;
    int err = dfind(d, &m, &s);
    if (err != 0) {
        return err;
    }
    struct enode *e = NULL;
    err = ext2_iget(d->fs, ld32(s.b.p + s.off + DE_INODE), dir->mnt, &e);
    if (err != 0) {
        ext2_bput(&s.b);
        return err;
    }
    remove_at(&s);
    dir_changed(d);
    drop_link(dir, e);
    vnode_put(&e->v); /* frees it when this was the last name and nobody has it open */
    return 0;
}

/* ---- rename ---- */

struct rename_ctx {
    struct enode *src, *victim; /* references */
    bool moved_dir;             /* a directory changes parent: its ".." must follow */
    bool noop;                  /* both names already name the same inode */
};

static void rename_release(struct rename_ctx *r)
{
    if (r->victim != NULL) {
        vnode_put(&r->victim->v);
    }
    vnode_put(&r->src->v);
}

/* Finds both inodes and checks the moved directory's ".." before anything changes. */
static int rename_prepare(struct enode *od, const char *oname, size_t olen, struct enode *nd,
                          const char *nname, size_t nlen, struct rename_ctx *r)
{
    uint32_t sino = 0, vino = 0;
    int err = name_ino(od, oname, olen, &sino);
    if (err == 0 && sino == 0) {
        err = -FASTIX_ENOENT;
    }
    if (err == 0) {
        err = name_ino(nd, nname, nlen, &vino);
    }
    if (err == 0) {
        err = ext2_iget(od->fs, sino, od->v.mnt, &r->src);
    }
    if (err != 0) {
        return err;
    }
    r->noop = vino == sino;
    if (vino != 0 && vino != sino) {
        err = ext2_iget(od->fs, vino, nd->v.mnt, &r->victim);
    }
    r->moved_dir = err == 0 && vnode_is_dir(&r->src->v) && od != nd;
    if (r->moved_dir && r->victim == NULL && nd->v.nlink >= EXT2_LINK_MAX) {
        err = -FASTIX_EMLINK;
    }
    if (r->moved_dir && err == 0) {
        struct dslot s;
        err = dotdot_slot(r->src, &s);
        if (err == 0) {
            ext2_bput(&s.b);
        }
    }
    if (err != 0) {
        rename_release(r);
    }
    return err;
}

/* Points the existing entry `name` of d at inode `ino` (the replaced file loses it). */
static int retarget(struct enode *d, const char *name, size_t len, uint32_t ino, uint8_t ftype)
{
    struct dmatch m = { name, len, 0 };
    struct dslot s;
    int err = dfind(d, &m, &s);
    if (err == 0) {
        uint8_t *de = s.b.p + s.off;
        st32(de + DE_INODE, ino);
        if ((d->fs->incompat & EXT2_INCOMPAT_FILETYPE) != 0) {
            de[DE_TYPE] = ftype;
        }
        ext2_bdirty(&s.b, s.off, DE_HDR);
        ext2_bput(&s.b);
        dir_changed(d);
    }
    return err;
}

static int set_dotdot(struct enode *d, uint32_t ino)
{
    struct dslot s;
    int err = dotdot_slot(d, &s);
    if (err == 0) {
        st32(s.b.p + s.off + DE_INODE, ino);
        ext2_bdirty(&s.b, s.off, DE_HDR);
        ext2_bput(&s.b);
        dir_changed(d);
    }
    return err;
}

int ext2_rename(struct vnode *odir, const char *oname, size_t olen, struct vnode *ndir,
                const char *nname, size_t nlen)
{
    struct enode *od = E(odir), *nd = E(ndir);
    struct rename_ctx r = { 0 };
    int err = rename_prepare(od, oname, olen, nd, nname, nlen, &r);
    if (err != 0) {
        return err;
    }
    uint32_t sino = (uint32_t)r.src->v.ino;
    uint8_t ftype = ftype_of(r.src->v.mode);
    if (r.noop) {
        rename_release(&r);
        return 0; /* POSIX: renaming a name onto another link of the same file does nothing */
    }
    err = r.victim != NULL ? retarget(nd, nname, nlen, sino, ftype)
                           : add_entry(nd, nname, nlen, sino, ftype);
    if (err != 0) {
        rename_release(&r);
        return err;
    }
    struct dmatch m = { oname, olen, 0 };
    struct dslot s;
    err = dfind(od, &m, &s); /* again: adding may have reshaped the block */
    if (err == 0) {
        remove_at(&s);
        dir_changed(od);
    }
    if (r.victim != NULL) {
        drop_link(ndir, r.victim);
    }
    if (err == 0 && r.moved_dir) {
        err = set_dotdot(r.src, (uint32_t)nd->v.ino);
        odir->nlink--;
        ndir->nlink++;
    }
    ext2_touch(&r.src->v, false);
    rename_release(&r);
    return err;
}

/* ---- walking up, emptiness and listing ---- */

static int dotdot_ino(struct enode *d, uint32_t *ino)
{
    struct dslot s;
    int err = dotdot_slot(d, &s);
    if (err == 0) {
        *ino = ld32(s.b.p + s.off + DE_INODE);
        ext2_bput(&s.b);
    }
    return err;
}

struct vnode *ext2_parent(struct vnode *dir)
{
    uint32_t ino = 0;
    struct enode *p = NULL;
    if (dir->nlink == 0 || dotdot_ino(E(dir), &ino) != 0 ||
        ext2_iget(E(dir)->fs, ino, dir->mnt, &p) != 0) {
        return NULL;
    }
    return &p->v;
}

int ext2_dir_name(struct vnode *dir, const char **name, size_t *len)
{
    struct enode *d = E(dir);
    struct vnode *pv = ext2_parent(dir);
    if (pv == NULL) {
        return -FASTIX_ENOENT;
    }
    struct dmatch m = { NULL, 0, (uint32_t)dir->ino };
    struct dslot s;
    int err = dfind(E(pv), &m, &s);
    if (err == 0) {
        size_t n = s.b.p[s.off + DE_NAME_LEN];
        memcpy(d->fs->name, s.b.p + s.off + DE_HDR, n);
        ext2_bput(&s.b);
        *name = d->fs->name;
        *len = n;
    }
    vnode_put(pv);
    return err;
}

bool ext2_dir_empty(struct vnode *dir)
{
    struct enode *d = E(dir);
    struct ext2_fs *fs = d->fs;
    struct dslot s;
    uint64_t nblk = (uint64_t)dir->size >> fs->log_bs;
    for (uint64_t fb = 0; fb < nblk; fb++) {
        if (dir_block(d, fb, &s.b) != 0) {
            return false; /* unreadable: refuse to remove it */
        }
        for (uint32_t off = 0, rec = 0; off < fs->bs; off += rec) {
            rec = rec_check(fs, s.b.p, off);
            const uint8_t *de = s.b.p + off;
            if (rec == 0 || (ld32(de + DE_INODE) != 0 && !is_dots(de + DE_HDR, de[DE_NAME_LEN]))) {
                ext2_bput(&s.b);
                return false;
            }
        }
        ext2_bput(&s.b);
    }
    return true;
}

static uint8_t dt_of(uint8_t ftype)
{
    static const uint8_t map[] = {
        [EXT2_FT_REG] = FASTIX_DT_REG,   [EXT2_FT_DIR] = FASTIX_DT_DIR,
        [EXT2_FT_CHR] = FASTIX_DT_CHR,   [EXT2_FT_BLK] = FASTIX_DT_BLK,
        [EXT2_FT_FIFO] = FASTIX_DT_FIFO, [EXT2_FT_LNK] = FASTIX_DT_LNK,
    };
    return ftype < sizeof(map) ? map[ftype] : FASTIX_DT_UNKNOWN;
}

/* Cookies are byte offsets in the directory: the entry returned ends at out->cookie. A cookie
 * inside a record (after an entry was merged away) resumes at the next record. */
int ext2_readdir(struct vnode *dir, uint64_t cookie, struct dir_entry *out)
{
    struct enode *d = E(dir);
    struct ext2_fs *fs = d->fs;
    for (uint64_t pos = cookie; pos < (uint64_t)dir->size;) {
        uint64_t fb = pos >> fs->log_bs;
        uint32_t want = (uint32_t)(pos & (fs->bs - 1u));
        struct ebuf b;
        if (dir_block(d, fb, &b) != 0) {
            return 0;
        }
        for (uint32_t off = 0, rec = 0; off < fs->bs; off += rec) {
            rec = rec_check(fs, b.p, off);
            if (rec == 0) {
                break; /* damaged block: skip the rest of it */
            }
            const uint8_t *de = b.p + off;
            if (off < want || ld32(de + DE_INODE) == 0) {
                continue;
            }
            size_t n = de[DE_NAME_LEN];
            memcpy(fs->dname, de + DE_HDR, n);
            uint8_t ft = (fs->incompat & EXT2_INCOMPAT_FILETYPE) != 0 ? de[DE_TYPE] : 0u;
            *out = (struct dir_entry){ .ino = ld32(de + DE_INODE),
                                       .cookie = (fb << fs->log_bs) + off + rec,
                                       .type = dt_of(ft),
                                       .name = fs->dname,
                                       .len = n };
            ext2_bput(&b);
            return 1;
        }
        ext2_bput(&b);
        pos = (fb + 1u) << fs->log_bs;
    }
    return 0;
}
