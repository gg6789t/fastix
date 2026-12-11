/* flock.c - POSIX advisory record locks for vfsd (see flock.h). */
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

#include <fastix/errno.h>
#include <libos/list.h>
#include <libos/slab.h>

#include "flock.h"
#include "vfsd.h"

struct flock_rec {
    struct list_node link;
    struct vnode *v;
    uint32_t pid;
    int16_t type; /* FASTIX_F_RDLCK or FASTIX_F_WRLCK */
    int64_t start;
    int64_t end; /* inclusive; INT64_MAX means to EOF */
};

static struct slab_cache flock_cache;
static struct list_node flock_list;

void flock_module_init(void)
{
    slab_init(&flock_cache, "flock", sizeof(struct flock_rec), vfs_page_provider());
    list_init(&flock_list);
}

uint64_t flock_count(void)
{
    return flock_cache.in_use;
}

static int resolve_range(const struct vnode *v, int64_t pos, const struct fastix_flock *fl,
                         int64_t *start, int64_t *end)
{
    int64_t base;
    if (fl->l_whence == FASTIX_SEEK_SET) {
        base = 0;
    } else if (fl->l_whence == FASTIX_SEEK_CUR) {
        base = pos;
    } else if (fl->l_whence == FASTIX_SEEK_END) {
        base = v->size;
    } else {
        return -FASTIX_EINVAL;
    }
    int64_t s;
    if (__builtin_add_overflow(base, fl->l_start, &s)) {
        return -FASTIX_EOVERFLOW;
    }
    if (fl->l_len == 0) {
        if (s < 0) {
            return -FASTIX_EINVAL;
        }
        *start = s;
        *end = INT64_MAX;
        return 0;
    }
    if (fl->l_len > 0) {
        int64_t e;
        if (s < 0) {
            return -FASTIX_EINVAL;
        }
        if (__builtin_add_overflow(s, fl->l_len - 1, &e)) {
            return -FASTIX_EOVERFLOW;
        }
        *start = s;
        *end = e;
        return 0;
    }
    int64_t a;
    if (__builtin_add_overflow(s, fl->l_len, &a) || a < 0 || s <= 0) {
        return -FASTIX_EINVAL;
    }
    *start = a;
    *end = s - 1;
    return 0;
}

static bool conflicts(const struct flock_rec *r, const struct vnode *v, uint32_t pid, int16_t type,
                      int64_t start, int64_t end)
{
    if (r->v != v || r->pid == pid) {
        return false;
    }
    if (r->start > end || start > r->end) {
        return false;
    }
    return r->type == FASTIX_F_WRLCK || type == FASTIX_F_WRLCK;
}

int flock_get(const struct vnode *v, uint32_t pid, int64_t pos, struct fastix_flock *fl)
{
    if (fl->l_type != FASTIX_F_RDLCK && fl->l_type != FASTIX_F_WRLCK) {
        return -FASTIX_EINVAL;
    }
    int64_t start, end;
    int err = resolve_range(v, pos, fl, &start, &end);
    if (err != 0) {
        return err;
    }
    struct list_node *n;
    LIST_FOREACH(n, &flock_list)
    {
        const struct flock_rec *r = LIST_ENTRY(n, struct flock_rec, link);
        if (conflicts(r, v, pid, fl->l_type, start, end)) {
            fl->l_type = r->type;
            fl->l_whence = FASTIX_SEEK_SET;
            fl->l_start = r->start;
            fl->l_len = r->end == INT64_MAX ? 0 : (r->end - r->start + 1);
            fl->l_pid = (int32_t)r->pid;
            return 0;
        }
    }
    fl->l_type = FASTIX_F_UNLCK;
    return 0;
}

static void punch_same_pid(const struct vnode *v, uint32_t pid, int64_t start, int64_t end,
                           struct flock_rec **spare)
{
    for (struct list_node *n = flock_list.next, *next; n != &flock_list; n = next) {
        next = n->next;
        struct flock_rec *r = LIST_ENTRY(n, struct flock_rec, link);
        if (r->v != v || r->pid != pid || r->end < start || r->start > end) {
            continue;
        }
        if (r->start >= start && r->end <= end) {
            list_remove(&r->link);
            slab_free(&flock_cache, r);
        } else if (r->start < start && r->end > end) {
            struct flock_rec *hi = *spare;
            *spare = NULL;
            *hi = (struct flock_rec){
                .v = r->v, .pid = pid, .type = r->type, .start = end + 1, .end = r->end
            };
            r->end = start - 1;
            list_push_back(&flock_list, &hi->link);
        } else if (r->start < start) {
            r->end = start - 1;
        } else {
            r->start = end + 1;
        }
    }
}

static void insert_and_merge(struct flock_rec *rec)
{
    for (struct list_node *n = flock_list.next, *next; n != &flock_list; n = next) {
        next = n->next;
        struct flock_rec *r = LIST_ENTRY(n, struct flock_rec, link);
        if (r->v != rec->v || r->pid != rec->pid || r->type != rec->type) {
            continue;
        }
        if (r->end != INT64_MAX && r->end + 1 == rec->start) {
            rec->start = r->start;
            list_remove(&r->link);
            slab_free(&flock_cache, r);
        } else if (rec->end != INT64_MAX && rec->end + 1 == r->start) {
            rec->end = r->end;
            list_remove(&r->link);
            slab_free(&flock_cache, r);
        }
    }
    list_push_back(&flock_list, &rec->link);
}

static bool has_conflict(const struct vnode *v, uint32_t pid, int16_t type, int64_t start,
                         int64_t end)
{
    struct list_node *n;
    LIST_FOREACH(n, &flock_list)
    {
        if (conflicts(LIST_ENTRY(n, struct flock_rec, link), v, pid, type, start, end)) {
            return true;
        }
    }
    return false;
}

int flock_set(struct vnode *v, uint32_t pid, int64_t pos, uint32_t ofd_flags,
              const struct fastix_flock *fl)
{
    int16_t type = fl->l_type;
    if (type != FASTIX_F_RDLCK && type != FASTIX_F_WRLCK && type != FASTIX_F_UNLCK) {
        return -FASTIX_EINVAL;
    }
    uint32_t acc = ofd_flags & FASTIX_O_ACCMODE;
    if ((type == FASTIX_F_RDLCK && acc == FASTIX_O_WRONLY) ||
        (type == FASTIX_F_WRLCK && acc == FASTIX_O_RDONLY)) {
        return -FASTIX_EBADF;
    }
    int64_t start, end;
    int err = resolve_range(v, pos, fl, &start, &end);
    if (err != 0) {
        return err;
    }
    if (type != FASTIX_F_UNLCK && has_conflict(v, pid, type, start, end)) {
        return -FASTIX_EAGAIN;
    }
    struct flock_rec *spare = slab_alloc(&flock_cache);
    struct flock_rec *fresh = type != FASTIX_F_UNLCK ? slab_alloc(&flock_cache) : NULL;
    if (spare == NULL || (type != FASTIX_F_UNLCK && fresh == NULL)) {
        if (spare != NULL) {
            slab_free(&flock_cache, spare);
        }
        if (fresh != NULL) {
            slab_free(&flock_cache, fresh);
        }
        return -FASTIX_ENOMEM;
    }
    punch_same_pid(v, pid, start, end, &spare);
    if (spare != NULL) {
        slab_free(&flock_cache, spare);
    }
    if (fresh != NULL) {
        *fresh = (struct flock_rec){ .v = v, .pid = pid, .type = type, .start = start, .end = end };
        insert_and_merge(fresh);
    }
    return 0;
}

void flock_release_pid(const struct vnode *v, uint32_t pid)
{
    for (struct list_node *n = flock_list.next, *next; n != &flock_list; n = next) {
        next = n->next;
        struct flock_rec *r = LIST_ENTRY(n, struct flock_rec, link);
        if (r->v == v && r->pid == pid) {
            list_remove(&r->link);
            slab_free(&flock_cache, r);
        }
    }
}
