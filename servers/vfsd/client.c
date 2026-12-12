/* client.c - vfsd clients, FD tables and OFDs (see client.h, AGENTS.md 6.4). */
#include <fastix/cspace.h>
#include <fastix/errno.h>
#include <fastix/mman.h>
#include <fastix/net_proto.h>
#include <fastix/poll_abi.h>
#include <fastix/tty_proto.h>
#include <fastix/vdso.h>
#include <fastix_sys/sys.h>
#include <libos/mem.h>
#include <sel4/sel4.h>

#include "client.h"
#include "flock.h"
#include "fsops.h"
#include "vfsd.h"

#define NOFILE         FASTIX_DEFAULT_NOFILE
#define FD_FLAGS       (FASTIX_O_ACCMODE | FASTIX_O_APPEND | FASTIX_O_NONBLOCK)
#define TTYD_REL_Q_CAP 256u
/* Every socket and epoll object can wait here at once (one process exits with all of them). */
#define NETD_REL_Q_CAP (FASTIX_NETD_MAX_SOCKS + FASTIX_NETD_MAX_EPOLLS)

static struct client *clients; /* FASTIX_VFS_MAX_CLIENTS, demand-paged */
static struct slab_cache ofd_cache;
static struct vnode *root_vnode;
static uint64_t n_clients;
static uint32_t ttyd_rel_q[TTYD_REL_Q_CAP];
static uint32_t ttyd_rel_head, ttyd_rel_tail, ttyd_rel_len;
static uint32_t netd_rel_q[NETD_REL_Q_CAP];
static uint32_t netd_rel_head, netd_rel_tail, netd_rel_len;
static struct ofd *netd_pins[FASTIX_NETD_MAX_PINS];

int clients_init(struct vnode *root)
{
    slab_init(&ofd_cache, "ofd", sizeof(struct ofd), vfs_page_provider());
    uint64_t bytes = (sizeof(struct client) * FASTIX_VFS_MAX_CLIENTS + FASTIX_PAGE_SIZE - 1) &
                     ~(uint64_t)(FASTIX_PAGE_SIZE - 1);
    int64_t addr = fastix_sys6(FASTIX_SYS_mmap, 0, bytes, FASTIX_PROT_READ | FASTIX_PROT_WRITE,
                               FASTIX_MAP_PRIVATE | FASTIX_MAP_ANONYMOUS, (uint64_t)-1, 0);
    if (addr < 0) {
        return (int)addr;
    }
    clients = (struct client *)(uintptr_t)addr;
    root_vnode = root;
    return 0;
}

struct vnode *vfs_root(void)
{
    return root_vnode;
}

uint64_t client_count(void)
{
    return n_clients;
}

uint64_t ofd_count(void)
{
    return ofd_cache.in_use;
}

struct client *client_from_badge(uint64_t badge)
{
    uint32_t slot = fastix_badge_tid_slot(badge);
    if (fastix_badge_type(badge) != FASTIX_BADGE_SYSCALL || slot >= FASTIX_VFS_MAX_CLIENTS) {
        return NULL;
    }
    struct client *c = &clients[slot];
    return (c->used && c->pid == fastix_badge_pid(badge)) ? c : NULL;
}

struct client *client_find_pid(uint32_t pid)
{
    if (pid == 0) {
        return NULL;
    }
    for (uint32_t i = 0; i < FASTIX_VFS_MAX_CLIENTS; i++) {
        if (clients[i].used && clients[i].pid == pid) {
            return &clients[i];
        }
    }
    return NULL;
}

struct client *client_find_slot(uint32_t slot, uint32_t pid)
{
    if (slot >= FASTIX_VFS_MAX_CLIENTS) {
        return NULL;
    }
    struct client *c = &clients[slot];
    return (c->used && c->pid == pid) ? c : NULL;
}

static const struct fastix_procinfo *info_of(const struct client *c)
{
    return (const struct fastix_procinfo *)(uintptr_t)client_view(c->slot, FASTIX_VFSD_INFO_OFF);
}

struct ids {
    uint32_t uid, euid, gid, egid, umask, rlim_nofile, ngroups;
    uint32_t groups[FASTIX_NGROUPS_MAX];
};

/* Reads the client's procinfo under its seqlock (procd updates it on setuid/umask/rlimit). */
static struct ids read_ids(const struct client *c)
{
    const struct fastix_procinfo *pi = info_of(c);
    for (;;) {
        uint32_t s1 = atomic_load_explicit(&pi->seq, memory_order_acquire);
        struct ids r = { .uid = pi->uid,
                         .euid = pi->euid,
                         .gid = pi->gid,
                         .egid = pi->egid,
                         .umask = pi->umask,
                         .rlim_nofile = pi->rlim_nofile,
                         .ngroups = pi->ngroups };
        if (r.ngroups > FASTIX_NGROUPS_MAX) {
            r.ngroups = FASTIX_NGROUPS_MAX;
        }
        for (uint32_t i = 0; i < r.ngroups; i++) {
            r.groups[i] = pi->groups[i];
        }
        atomic_thread_fence(memory_order_acquire);
        if ((s1 & 1u) == 0 && atomic_load_explicit(&pi->seq, memory_order_relaxed) == s1) {
            return r;
        }
    }
}

static int64_t client_nofile(const struct client *c)
{
    uint32_t lim = read_ids(c).rlim_nofile;
    return lim > NOFILE ? NOFILE : (int64_t)lim;
}

struct cred client_cred(const struct client *c)
{
    struct ids r = read_ids(c);
    struct cred cr = { .uid = r.euid, .gid = r.egid, .ngroups = r.ngroups };
    memcpy(cr.groups, r.groups, sizeof(cr.groups));
    return cr;
}

struct cred client_real_cred(const struct client *c)
{
    struct ids r = read_ids(c);
    struct cred cr = { .uid = r.uid, .gid = r.gid, .ngroups = r.ngroups };
    memcpy(cr.groups, r.groups, sizeof(cr.groups));
    return cr;
}

int client_clear_suid(const struct client *c, struct vnode *v)
{
    if ((v->mode & (FASTIX_S_ISUID | FASTIX_S_ISGID)) == 0) {
        return 0; /* the usual case: no need to read the credentials on every write */
    }
    struct cred cr = client_cred(c);
    return vnode_clear_suid(v, &cr);
}

uint32_t client_umask(const struct client *c)
{
    return read_ids(c).umask & 0777u;
}

/* ---- FD table + export ---- */

static void export_fd(const struct client *c, int64_t fd, uint32_t word)
{
    uint32_t *tab = (uint32_t *)(uintptr_t)client_view(c->slot, FASTIX_VFSD_FDEXP_OFF);
    __atomic_store_n(&tab[fd], word, __ATOMIC_RELEASE);
}

static uint32_t export_word(const struct ofd *o)
{
    if (o->owner == FASTIX_OWNER_PROCD) {
        return fastix_fdexp_obj(FASTIX_OWNER_PROCD, o->obj);
    }
    if (o->owner == FASTIX_OWNER_TTYD || o->owner == FASTIX_OWNER_NETD) {
        uint32_t w = fastix_fdexp_obj(o->owner, o->obj);
        return (o->flags & FASTIX_O_NONBLOCK) != 0 ? (w | FASTIX_FDEXP_NONBLOCK) : w;
    }
    return fastix_fdexp_obj(FASTIX_OWNER_VFSD, 0);
}

static bool fd_cloexec(const struct client *c, int64_t fd)
{
    return (c->cloexec[fd / 64] >> (fd % 64)) & 1u;
}

static void fd_set(struct client *c, int64_t fd, struct ofd *o, bool cloexec)
{
    c->fds[fd] = o;
    uint64_t bit = 1ULL << (fd % 64);
    c->cloexec[fd / 64] = cloexec ? (c->cloexec[fd / 64] | bit) : (c->cloexec[fd / 64] & ~bit);
    export_fd(c, fd, export_word(o));
}

/* Removes fd; the export word is cleared before the caller drops the OFD reference, so procd
 * never finds an object that is about to be freed. */
static struct ofd *fd_clear(struct client *c, int64_t fd)
{
    struct ofd *o = c->fds[fd];
    export_fd(c, fd, 0);
    c->fds[fd] = NULL;
    c->cloexec[fd / 64] &= ~(1ULL << (fd % 64));
    return o;
}

struct ofd *fd_get(const struct client *c, int64_t fd)
{
    return (fd >= 0 && fd < NOFILE) ? c->fds[fd] : NULL;
}

int fd_install(struct client *c, struct ofd *o, int64_t min_fd, bool cloexec)
{
    int64_t lim = client_nofile(c);
    for (int64_t fd = min_fd < 0 ? 0 : min_fd; fd < lim; fd++) {
        if (c->fds[fd] == NULL) {
            fd_set(c, fd, o, cloexec);
            return (int)fd;
        }
    }
    return -FASTIX_EMFILE;
}

/* ---- OFDs ---- */

struct ofd *ofd_new_vnode(struct vnode *v, uint32_t flags)
{
    struct ofd *o = slab_alloc(&ofd_cache);
    if (o == NULL) {
        return NULL;
    }
    *o = (struct ofd){ .refs = 1, .flags = flags & FD_FLAGS, .owner = FASTIX_OWNER_VFSD, .v = v };
    return o;
}

static void ttyd_queue_release(uint32_t obj)
{
    if (ttyd_rel_len < TTYD_REL_Q_CAP) {
        ttyd_rel_q[ttyd_rel_head] = obj;
        ttyd_rel_head = (ttyd_rel_head + 1u) % TTYD_REL_Q_CAP;
        ttyd_rel_len++;
    }
    seL4_Signal(fastix_cptr_l1(FASTIX_CAP_TTYD_EP));
}

static void netd_queue_release(uint32_t obj)
{
    if (netd_rel_len < NETD_REL_Q_CAP) {
        netd_rel_q[netd_rel_head] = obj;
        netd_rel_head = (netd_rel_head + 1u) % NETD_REL_Q_CAP;
        netd_rel_len++;
    }
    seL4_Signal(fastix_cptr_l1(FASTIX_CAP_NETD_EP));
}

void ofd_put(struct ofd *o)
{
    if (--o->refs != 0) {
        if (o->owner == FASTIX_OWNER_NETD && o->pin_refs > 0 && o->refs == o->pin_refs) {
            /* All external FDs closed; signal netd so SCM_RIGHTS cycle GC can run. */
            seL4_Signal(fastix_cptr_l1(FASTIX_CAP_NETD_EP));
        }
        return;
    }
    if (o->owner == FASTIX_OWNER_PROCD) {
        uint64_t obj = o->obj;
        (void)procd_call(FASTIX_SRV_OBJ_RELEASE, 1, &obj);
    } else if (o->owner == FASTIX_OWNER_TTYD) {
        ttyd_queue_release(o->obj);
    } else if (o->owner == FASTIX_OWNER_NETD) {
        netd_queue_release(o->obj);
    } else {
        vnode_put(o->v);
    }
    slab_free(&ofd_cache, o);
}

/* ---- FD syscalls ---- */

static void close_ofd(struct client *c, struct ofd *o)
{
    if (o->owner == FASTIX_OWNER_VFSD && o->v != NULL) {
        flock_release_pid(o->v, c->pid);
    }
    ofd_put(o);
}

int64_t sys_close(struct client *c, int64_t fd)
{
    if (fd_get(c, fd) == NULL) {
        return -FASTIX_EBADF;
    }
    close_ofd(c, fd_clear(c, fd));
    return 0;
}

int64_t sys_dup(struct client *c, int64_t fd)
{
    struct ofd *o = fd_get(c, fd);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    o->refs++;
    int nfd = fd_install(c, o, 0, false);
    if (nfd < 0) {
        o->refs--;
    }
    return nfd;
}

int64_t sys_dup3(struct client *c, int64_t oldfd, int64_t newfd, uint64_t flags)
{
    if ((flags & ~(uint64_t)FASTIX_O_CLOEXEC) != 0 || oldfd == newfd) {
        return -FASTIX_EINVAL;
    }
    struct ofd *o = fd_get(c, oldfd);
    if (o == NULL || newfd < 0 || newfd >= client_nofile(c)) {
        return -FASTIX_EBADF;
    }
    o->refs++;
    struct ofd *prev = c->fds[newfd] != NULL ? fd_clear(c, newfd) : NULL;
    fd_set(c, newfd, o, (flags & FASTIX_O_CLOEXEC) != 0);
    if (prev != NULL) {
        close_ofd(c, prev);
    }
    return newfd;
}

static void refresh_tty_exports(const struct ofd *o)
{
    uint32_t word = export_word(o);
    for (uint32_t i = 0; i < FASTIX_VFS_MAX_CLIENTS; i++) {
        if (!clients[i].used) {
            continue;
        }
        for (int64_t fd = 0; fd < NOFILE; fd++) {
            if (clients[i].fds[fd] == o) {
                export_fd(&clients[i], fd, word);
            }
        }
    }
}

static int64_t setfl(struct ofd *o, uint64_t arg)
{
    uint32_t settable = FASTIX_O_APPEND | FASTIX_O_NONBLOCK;
    o->flags = (o->flags & ~settable) | ((uint32_t)arg & settable);
    if (o->owner == FASTIX_OWNER_PROCD) {
        uint64_t mr[2] = { o->obj, o->flags };
        (void)procd_call(FASTIX_SRV_OBJ_SETFL, 2, mr);
    } else if (o->owner == FASTIX_OWNER_TTYD || o->owner == FASTIX_OWNER_NETD) {
        refresh_tty_exports(o);
    }
    return 0;
}

static int64_t fcntl_lock(struct client *c, struct ofd *o, uint64_t cmd, uint64_t arg)
{
    if (o->owner != FASTIX_OWNER_VFSD || o->v == NULL) {
        return -FASTIX_EINVAL;
    }
    struct fastix_flock *fl = uptr(c->slot, arg, sizeof(*fl));
    if (fl == NULL) {
        return -FASTIX_EFAULT;
    }
    if (cmd == FASTIX_F_GETLK) {
        return flock_get(o->v, c->pid, o->pos, fl);
    }
    return flock_set(o->v, c->pid, o->pos, o->flags, fl);
}

int64_t sys_fcntl(struct client *c, int64_t fd, uint64_t cmd, uint64_t arg)
{
    struct ofd *o = fd_get(c, fd);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    switch (cmd) {
    case FASTIX_F_GETFD:
        return fd_cloexec(c, fd) ? FASTIX_FD_CLOEXEC : 0;
    case FASTIX_F_SETFD:
        fd_set(c, fd, o, (arg & FASTIX_FD_CLOEXEC) != 0);
        return 0;
    case FASTIX_F_GETFL:
        return o->flags;
    case FASTIX_F_SETFL:
        return setfl(o, arg);
    case FASTIX_F_GETLK:
    case FASTIX_F_SETLK:
    case FASTIX_F_SETLKW:
        return fcntl_lock(c, o, cmd, arg);
    case FASTIX_F_DUPFD:
    case FASTIX_F_DUPFD_CLOEXEC: {
        if (arg >= (uint64_t)client_nofile(c)) {
            return -FASTIX_EINVAL;
        }
        o->refs++;
        int nfd = fd_install(c, o, (int64_t)arg, cmd == FASTIX_F_DUPFD_CLOEXEC);
        if (nfd < 0) {
            o->refs--;
        }
        return nfd;
    }
    default:
        return -FASTIX_EINVAL;
    }
}

/* ---- procd work items ---- */

static int64_t client_new(struct client *c, uint32_t slot, uint32_t pid, uint64_t parent,
                          bool skip_cloexec)
{
    memset(c, 0, sizeof(*c));
    c->used = true;
    c->pid = pid;
    c->slot = slot;
    const struct client *p = parent < FASTIX_VFS_MAX_CLIENTS ? &clients[parent] : NULL;
    if (p == NULL || !p->used) {
        c->cwd = root_vnode;
        vnode_get(c->cwd);
        n_clients++;
        return 0;
    }
    for (int64_t fd = 0; fd < NOFILE; fd++) {
        if (p->fds[fd] != NULL && !(skip_cloexec && fd_cloexec(p, fd))) {
            p->fds[fd]->refs++;
            fd_set(c, fd, p->fds[fd], fd_cloexec(p, fd));
        }
    }
    c->cwd = p->cwd;
    vnode_get(c->cwd);
    n_clients++;
    return 0;
}

static void close_all(struct client *c, bool only_cloexec)
{
    for (int64_t fd = 0; fd < NOFILE; fd++) {
        if (c->fds[fd] != NULL && (!only_cloexec || fd_cloexec(c, fd))) {
            close_ofd(c, fd_clear(c, fd));
        }
    }
}

/* INSTALL: new OFDs for procd objects. On failure procd releases the objects itself. */
static int64_t install(struct client *c, const uint64_t a[4], int32_t *fd0, int32_t *fd1)
{
    int32_t *out[2] = { fd0, fd1 };
    for (unsigned i = 0; i < 2 && a[i] != 0; i++) {
        struct ofd *o = slab_alloc(&ofd_cache);
        int fd = -FASTIX_ENOMEM;
        if (o != NULL) {
            uint32_t fl = (uint32_t)a[2 + i];
            *o = (struct ofd){ .refs = 1,
                               .flags = fl & FD_FLAGS,
                               .owner = FASTIX_OWNER_PROCD,
                               .obj = (uint32_t)a[i],
                               .kind = fl >> FASTIX_VFS_KIND_SHIFT };
            fd = fd_install(c, o, 0, (fl & FASTIX_O_CLOEXEC) != 0);
            if (fd < 0) {
                slab_free(&ofd_cache, o);
            }
        }
        if (fd < 0) {
            if (i == 1) {
                slab_free(&ofd_cache, fd_clear(c, *fd0)); /* undo the first FD */
            }
            return fd;
        }
        *out[i] = fd;
    }
    return 0;
}

int64_t client_work(uint32_t kind, uint32_t slot, uint32_t pid, const uint64_t a[4],
                    uint64_t out_extra[4])
{
    /* vnode-keyed mmap/msync items do not require an active client slot. */
    if (kind == FASTIX_VFSW_MMAP_CLOSE) {
        return fs_mmap_close(a[0], a[1]);
    }
    if (kind == FASTIX_VFSW_MMAP_FAULT) {
        return fs_mmap_fault(a[0], a[1], a[2], out_extra);
    }
    if (kind == FASTIX_VFSW_MSYNC) {
        return fs_msync(a[0], a[1], a[2]);
    }
    if (slot >= FASTIX_VFS_MAX_CLIENTS) {
        return -FASTIX_EINVAL;
    }
    struct client *c = &clients[slot];
    if (kind == FASTIX_VFSW_NEW) {
        return client_new(c, slot, pid, a[0], a[1] != 0);
    }
    if (!c->used || c->pid != pid) {
        return -FASTIX_ESRCH;
    }
    switch (kind) {
    case FASTIX_VFSW_EXEC:
        close_all(c, true);
        return 0;
    case FASTIX_VFSW_EXIT:
        close_all(c, false);
        vnode_put(c->cwd);
        c->used = false;
        n_clients--;
        return 0;
    case FASTIX_VFSW_INSTALL: {
        int32_t fd0 = -1, fd1 = -1;
        int64_t r = install(c, a, &fd0, &fd1);
        out_extra[0] = (uint64_t)(int64_t)fd0;
        out_extra[1] = (uint64_t)(int64_t)fd1;
        return r;
    }
    case FASTIX_VFSW_EXEC_LOAD: {
        vfs_set_caller_pid(c->pid);
        int64_t r = fs_exec_load(c, out_extra);
        vfs_set_caller_pid(0);
        return r;
    }
    case FASTIX_VFSW_MMAP_OPEN:
        return fs_mmap_open(c, a, out_extra);
    default:
        return -FASTIX_EINVAL;
    }
}

int64_t client_ttyd_install(uint32_t slot, uint32_t pid, uint32_t tty_obj, uint32_t flags)
{
    if (slot >= FASTIX_VFS_MAX_CLIENTS) {
        return -FASTIX_ESRCH;
    }
    struct client *c = &clients[slot];
    if (!c->used || c->pid != pid) {
        return -FASTIX_ESRCH;
    }
    struct ofd *o = slab_alloc(&ofd_cache);
    if (o == NULL) {
        return -FASTIX_ENOMEM;
    }
    *o = (struct ofd){
        .refs = 1,
        .flags = flags & FD_FLAGS,
        .owner = FASTIX_OWNER_TTYD,
        .obj = tty_obj,
    };
    int fd = fd_install(c, o, 0, (flags & FASTIX_O_CLOEXEC) != 0);
    if (fd < 0) {
        slab_free(&ofd_cache, o);
    }
    return fd;
}

unsigned client_ttyd_poll_rel(uint32_t out[4])
{
    unsigned n = 0;
    while (n < 4u && ttyd_rel_len > 0) {
        out[n++] = ttyd_rel_q[ttyd_rel_tail];
        ttyd_rel_tail = (ttyd_rel_tail + 1u) % TTYD_REL_Q_CAP;
        ttyd_rel_len--;
    }
    return n;
}

int64_t client_netd_install(uint32_t slot, uint32_t pid, uint32_t net_obj, uint32_t flags)
{
    struct client *c = client_find_slot(slot, pid);
    if (c == NULL) {
        return -FASTIX_ESRCH;
    }
    struct ofd *o = slab_alloc(&ofd_cache);
    if (o == NULL) {
        return -FASTIX_ENOMEM;
    }
    *o = (struct ofd){
        .refs = 1,
        .flags = (flags & FD_FLAGS) | FASTIX_O_RDWR,
        .owner = FASTIX_OWNER_NETD,
        .obj = net_obj,
    };
    int fd = fd_install(c, o, 0, (flags & FASTIX_O_CLOEXEC) != 0);
    if (fd < 0) {
        slab_free(&ofd_cache, o);
    }
    return fd;
}

unsigned client_netd_poll_rel(uint32_t out[4])
{
    unsigned n = 0;
    while (n < 4u && netd_rel_len > 0) {
        out[n++] = netd_rel_q[netd_rel_tail];
        netd_rel_tail = (netd_rel_tail + 1u) % NETD_REL_Q_CAP;
        netd_rel_len--;
    }
    return n;
}

int64_t client_netd_pin_fd(uint32_t slot, uint32_t pid, int64_t fd, uint32_t *owner_out,
                           uint32_t *obj_out)
{
    struct client *c = client_find_slot(slot, pid);
    if (c == NULL) {
        return -FASTIX_ESRCH;
    }
    struct ofd *o = fd_get(c, fd);
    if (o == NULL) {
        return -FASTIX_EBADF;
    }
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_PINS; i++) {
        if (netd_pins[i] == NULL) {
            o->refs++;
            o->pin_refs++;
            netd_pins[i] = o;
            *owner_out = o->owner;
            *obj_out = o->obj;
            return (int64_t)(i + 1u);
        }
    }
    return -FASTIX_ENFILE;
}

int64_t client_netd_install_pinned(uint32_t slot, uint32_t pid, uint32_t pin_id, bool cloexec)
{
    struct client *c = client_find_slot(slot, pid);
    if (c == NULL) {
        return -FASTIX_ESRCH;
    }
    if (pin_id == 0 || pin_id > FASTIX_NETD_MAX_PINS || netd_pins[pin_id - 1u] == NULL) {
        return -FASTIX_EINVAL;
    }
    struct ofd *o = netd_pins[pin_id - 1u];
    o->refs++;
    int fd = fd_install(c, o, 0, cloexec);
    if (fd < 0) {
        o->refs--;
    }
    return fd;
}

void client_netd_unpin(uint32_t pin_id)
{
    if (pin_id == 0 || pin_id > FASTIX_NETD_MAX_PINS || netd_pins[pin_id - 1u] == NULL) {
        return;
    }
    struct ofd *o = netd_pins[pin_id - 1u];
    netd_pins[pin_id - 1u] = NULL;
    o->pin_refs--;
    ofd_put(o);
}

uint32_t client_netd_pin_refs(uint32_t pin_id)
{
    if (pin_id == 0 || pin_id > FASTIX_NETD_MAX_PINS || netd_pins[pin_id - 1u] == NULL) {
        return 0;
    }
    return netd_pins[pin_id - 1u]->refs;
}
