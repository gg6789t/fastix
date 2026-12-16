/*
 * main.c - vfsd entry and event loop: sets up memory, the root tmpfs and the client table,
 * then answers client calls and pulls procd work items when procd signals.
 */
#include <fastix/abi.h>
#include <fastix/cspace.h>
#include <fastix/dev_proto.h>
#include <fastix/errno.h>
#include <fastix/mman.h>
#include <fastix/net_proto.h>
#include <fastix/tty_proto.h>
#include <fastix_sys/sys.h>
#include <libos/kprint.h>

#include "client.h"
#include "cpiofs.h"
#include "devfs.h"
#include "ext2.h"
#include "flock.h"
#include "fsops.h"
#include "pcache.h"
#include "procfs.h"
#include "tmpfs.h"
#include "vfsd.h"

#define HEAP_BYTES    (1ULL << 30)  /* address space reserved for slab pages (demand-paged) */
#define ROOT_FS_BYTES (64ULL << 20) /* data limit of the root tmpfs */
#define SHM_FS_BYTES  (16ULL << 20) /* data limit of /dev/shm tmpfs */

static uint8_t *heap_next, *heap_end;
static uint32_t current_caller_pid;

uint32_t vfs_caller_pid(void)
{
    return current_caller_pid;
}

void vfs_set_caller_pid(uint32_t pid)
{
    current_caller_pid = pid;
}

static int heap_get_page(void *ctx, void **page)
{
    (void)ctx;
    if (heap_next == heap_end) {
        return -FASTIX_ENOMEM;
    }
    *page = heap_next; /* fresh anonymous memory is already zero */
    heap_next += FASTIX_PAGE_SIZE;
    return 0;
}

struct slab_provider vfs_page_provider(void)
{
    return (struct slab_provider){ heap_get_page, NULL };
}

void vfs_now(struct fastix_timespec *ts)
{
    uint64_t ns = fastix_clock_realtime_ns();
    ts->tv_sec = (int64_t)(ns / FASTIX_NSEC_PER_SEC);
    ts->tv_nsec = (int64_t)(ns % FASTIX_NSEC_PER_SEC);
}

/* ---- client memory ---- */

void *uptr(uint32_t slot, uint64_t uaddr, size_t len)
{
    if (uaddr < FASTIX_IOWIN_BASE || len > FASTIX_IOWIN_REGION ||
        uaddr - FASTIX_IOWIN_BASE > FASTIX_IOWIN_REGION - len) {
        return NULL;
    }
    return (void *)(uintptr_t)(client_view(slot, FASTIX_VFSD_WIN_OFF) +
                               (uaddr - FASTIX_IOWIN_BASE));
}

int ustr(uint32_t slot, uint64_t uaddr, char *dst, size_t cap)
{
    if (uaddr < FASTIX_IOWIN_BASE || uaddr - FASTIX_IOWIN_BASE >= FASTIX_IOWIN_REGION) {
        return -FASTIX_EFAULT;
    }
    uint64_t avail = FASTIX_IOWIN_REGION - (uaddr - FASTIX_IOWIN_BASE);
    const char *src = uptr(slot, uaddr, 1);
    for (size_t i = 0; i < cap; i++) {
        if (i >= avail) {
            return -FASTIX_EFAULT;
        }
        dst[i] = src[i];
        if (src[i] == '\0') {
            return 0;
        }
    }
    return -FASTIX_ENAMETOOLONG;
}

/* ---- procd ---- */

int64_t procd_call(uint64_t label, unsigned n, const uint64_t *mr)
{
    for (unsigned i = 0; i < n; i++) {
        seL4_SetMR((int)i, mr[i]);
    }
    (void)seL4_Call(fastix_cptr_l1(FASTIX_CAP_SERVER_PROCD), seL4_MessageInfo_new(label, 0, 0, n));
    return (int64_t)seL4_GetMR(0);
}

void work_drain(void)
{
    uint64_t done = 0;
    int64_t result = 0;
    uint64_t extra[4] = { 0, 0, 0, 0 };
    for (;;) {
        uint64_t mr[6] = { done, (uint64_t)result, extra[0], extra[1], extra[2], extra[3] };
        uint64_t token = (uint64_t)procd_call(FASTIX_SRV_VFS_WORK, 6, mr);
        if (token == 0) {
            return;
        }
        /* Copy the item out first: client_work may call procd and reuse the registers. */
        uint32_t kind = (uint32_t)seL4_GetMR(1), slot = (uint32_t)seL4_GetMR(2);
        uint32_t pid = (uint32_t)seL4_GetMR(3);
        uint64_t a[4] = { seL4_GetMR(4), seL4_GetMR(5), seL4_GetMR(6), seL4_GetMR(7) };
        extra[0] = extra[1] = extra[2] = extra[3] = 0;
        result = client_work(kind, slot, pid, a, extra);
        done = token;
    }
}

/* ---- page cache backend (procd physical frames) ---- */

static int pc_be_alloc(void *ctx, uint32_t *pc_id_out, void **data_out)
{
    (void)ctx;
    int64_t rc = procd_call(FASTIX_SRV_PCACHE_ALLOC, 0, NULL);
    if (rc != 0) {
        return (int)rc;
    }
    uint32_t pc_id = (uint32_t)seL4_GetMR(1);
    *pc_id_out = pc_id;
    *data_out = (void *)(uintptr_t)fastix_vfsd_pcache_addr(pc_id);
    return 0;
}

static void pc_be_free(void *ctx, uint32_t pc_id, uint64_t mmap_id, uint64_t page_idx,
                       bool unmap_users)
{
    (void)ctx;
    uint64_t mr[4] = { pc_id, mmap_id, page_idx, unmap_users ? 1u : 0u };
    (void)procd_call(FASTIX_SRV_PCACHE_FREE, 4, mr);
}

static void pc_be_invalidate(void *ctx, uint64_t mmap_id, uint64_t from_page)
{
    (void)ctx;
    uint64_t mr[2] = { mmap_id, from_page };
    (void)procd_call(FASTIX_SRV_PCACHE_INVALIDATE, 2, mr);
}

static void pc_be_wrprotect(void *ctx, uint64_t mmap_id, uint64_t page_idx)
{
    (void)ctx;
    uint64_t mr[2] = { mmap_id, page_idx };
    (void)procd_call(FASTIX_SRV_PCACHE_WRPROTECT, 2, mr);
}

/* ---- calls from clients ---- */

#ifdef FASTIX_TEST_HOOKS
static uint64_t vfs_stale_replies;

static int64_t test_stats(void)
{
    work_drain();
    struct tmpfs_stats ts = tmpfs_stats();
    seL4_SetMR(1, client_count());
    seL4_SetMR(2, ofd_count());
    seL4_SetMR(3, ts.nodes + ext2_live_nodes());
    seL4_SetMR(4, ts.pages);
    seL4_SetMR(5, procfs_live_nodes());
    seL4_SetMR(6, vfs_stale_replies);
    return 0;
}

static int64_t test_pcache_stats(void)
{
    work_drain();
    struct pcache_stats ps = pcache_stats();
    seL4_SetMR(1, ps.live_pages);
    seL4_SetMR(2, ps.dirty_pages);
    seL4_SetMR(3, ps.evictions);
    seL4_SetMR(4, ps.hits);
    seL4_SetMR(5, ps.misses);
    return 0;
}
#endif

static int64_t dispatch(struct client *c, uint64_t label, const uint64_t a[6], uint32_t *owner,
                        uint32_t *extra)
{
    /* clang-format off */ /* one line per syscall reads as a table */
    switch (label) {
    case FASTIX_SYS_openat:     return fs_openat(c, a, owner, extra);
    case FASTIX_SYS_close:      return sys_close(c, (int64_t)a[0]);
    case FASTIX_SYS_read:       return fs_read(c, a, owner);
    case FASTIX_SYS_write:      return fs_write(c, a, owner);
    case FASTIX_SYS_pread64:    return fs_pread64(c, a);
    case FASTIX_SYS_pwrite64:   return fs_pwrite64(c, a);
    case FASTIX_SYS_lseek:      return fs_lseek(c, a);
    case FASTIX_SYS_dup:        return sys_dup(c, (int64_t)a[0]);
    case FASTIX_SYS_dup3:       return sys_dup3(c, (int64_t)a[0], (int64_t)a[1], a[2]);
    case FASTIX_SYS_fcntl:      return sys_fcntl(c, (int64_t)a[0], a[1], a[2]);
    case FASTIX_SYS_ioctl:      return fs_ioctl(c, a, owner);
    case FASTIX_SYS_fsync:      return fs_fsync(c, a);
    case FASTIX_SYS_fdatasync:  return fs_fsync(c, a);
    case FASTIX_SYS_sync:       return fs_sync();
    case FASTIX_SYS_syncfs:     return fs_syncfs(c, a);
    case FASTIX_SYS_fstat:      return fs_fstat(c, a);
    case FASTIX_SYS_newfstatat: return fs_newfstatat(c, a);
    case FASTIX_SYS_statfs:     return fs_statfs(c, a);
    case FASTIX_SYS_fstatfs:    return fs_fstatfs(c, a);
    case FASTIX_SYS_getdents64: return fs_getdents64(c, a);
    case FASTIX_SYS_ftruncate:  return fs_ftruncate(c, a);
    case FASTIX_SYS_truncate:   return fs_truncate(c, a);
    case FASTIX_SYS_fchmod:     return fs_fchmod(c, a);
    case FASTIX_SYS_fchmodat:   return fs_fchmodat(c, a);
    case FASTIX_SYS_fchown:     return fs_fchown(c, a);
    case FASTIX_SYS_fchownat:   return fs_fchownat(c, a);
    case FASTIX_SYS_utimensat:  return fs_utimensat(c, a);
    case FASTIX_SYS_faccessat:  return fs_faccessat(c, a);
    case FASTIX_SYS_mkdirat:    return fs_mkdirat(c, a);
    case FASTIX_SYS_mknodat:    return fs_mknodat(c, a);
    case FASTIX_SYS_unlinkat:   return fs_unlinkat(c, a);
    case FASTIX_SYS_symlinkat:  return fs_symlinkat(c, a);
    case FASTIX_SYS_readlinkat: return fs_readlinkat(c, a);
    case FASTIX_SYS_linkat:     return fs_linkat(c, a);
    case FASTIX_SYS_renameat2:  return fs_renameat2(c, a);
    case FASTIX_SYS_chdir:      return fs_chdir(c, a);
    case FASTIX_SYS_fchdir:     return fs_fchdir(c, a);
    case FASTIX_SYS_getcwd:     return fs_getcwd(c, a);
    case FASTIX_SYS_mount:      return fs_mount(c, a);
    case FASTIX_SYS_umount2:    return fs_umount2(c, a);
    case FASTIX_SYS_getrandom:  return fs_getrandom(c, a);
#ifdef FASTIX_TEST_HOOKS
    case FASTIX_VFS_TEST_STATS:        return test_stats();
    case FASTIX_VFS_TEST_PCACHE_STATS: return test_pcache_stats();
#endif
    default:                    return -FASTIX_ENOSYS;
    }
    /* clang-format on */
}

/* Handles downward calls from ttyd (Rank 40 -> Rank 30). */
static unsigned handle_ttyd(seL4_MessageInfo_t info, const uint64_t a[6])
{
    switch (seL4_MessageInfo_get_label(info)) {
    case FASTIX_VFS_TTYD_INSTALL:
        seL4_SetMR(0, (uint64_t)client_ttyd_install((uint32_t)a[0], (uint32_t)a[1], (uint32_t)a[2],
                                                    (uint32_t)a[3]));
        return 1;
    case FASTIX_VFS_TTYD_POLL_REL: {
        uint32_t out[4];
        unsigned n = client_ttyd_poll_rel(out);
        seL4_SetMR(0, n);
        for (unsigned i = 0; i < n; i++) {
            seL4_SetMR((int)(1u + i), out[i]);
        }
        return 1u + n;
    }
    case FASTIX_VFS_TTYD_PTS_MASK:
        devfs_set_pts_mask((uint32_t)a[0]);
        seL4_SetMR(0, 0);
        return 1;
    default:
        seL4_SetMR(0, (uint64_t)(int64_t)-FASTIX_ENOSYS);
        return 1;
    }
}

static unsigned handle_netd_pins(uint64_t label, const uint64_t a[6], unsigned n_args)
{
    if (label == FASTIX_VFS_NETD_PIN_FD) {
        uint32_t own = 0, obj = 0;
        int64_t r = client_netd_pin_fd((uint32_t)a[0], (uint32_t)a[1], (int64_t)a[2], &own, &obj);
        seL4_SetMR(0, (uint64_t)r);
        seL4_SetMR(1, own);
        seL4_SetMR(2, obj);
        return 3;
    }
    if (label == FASTIX_VFS_NETD_INSTALL_PINNED) {
        seL4_SetMR(0, (uint64_t)client_netd_install_pinned((uint32_t)a[0], (uint32_t)a[1],
                                                           (uint32_t)a[2], a[3] != 0));
        return 1;
    }
    if (label == FASTIX_VFS_NETD_UNPIN) {
        for (unsigned i = 0; i < n_args && i < 4u; i++) {
            client_netd_unpin((uint32_t)a[i]);
        }
        seL4_SetMR(0, 0);
        return 1;
    }
    if (label == FASTIX_VFS_NETD_PIN_REFS) {
        seL4_SetMR(0, client_netd_pin_refs((uint32_t)a[0]));
        return 1;
    }
    seL4_SetMR(0, (uint64_t)(int64_t)-FASTIX_ENOSYS);
    return 1;
}

/* Handles downward calls from netd (Rank 40 -> Rank 30). */
static unsigned handle_netd(seL4_MessageInfo_t info, const uint64_t a[6], unsigned n_args)
{
    uint64_t label = seL4_MessageInfo_get_label(info);
    uint64_t key = 0;
    switch (label) {
    case FASTIX_VFS_NETD_INSTALL:
        seL4_SetMR(0, (uint64_t)client_netd_install((uint32_t)a[0], (uint32_t)a[1], (uint32_t)a[2],
                                                    (uint32_t)a[3]));
        return 1;
    case FASTIX_VFS_NETD_POLL_REL: {
        uint32_t out[4];
        unsigned n = client_netd_poll_rel(out);
        seL4_SetMR(0, n);
        for (unsigned i = 0; i < n; i++) {
            seL4_SetMR((int)(1u + i), out[i]);
        }
        return 1u + n;
    }
    case FASTIX_VFS_NETD_BIND_SOCK:
        seL4_SetMR(0, (uint64_t)fs_netd_bind_sock((uint32_t)a[0], (uint32_t)a[1], a[2], &key));
        seL4_SetMR(1, key);
        return 2;
    case FASTIX_VFS_NETD_RESOLVE_SOCK:
        seL4_SetMR(0, (uint64_t)fs_netd_resolve_sock((uint32_t)a[0], (uint32_t)a[1], a[2], &key));
        seL4_SetMR(1, key);
        return 2;
    default:
        return handle_netd_pins(label, a, n_args);
    }
}

/* Answers one client (or ttyd/netd) call; returns the number of reply words (in the IPC buffer). */
static unsigned handle(uint64_t badge, seL4_MessageInfo_t info)
{
    uint64_t a[6] = { 0 };
    unsigned n = (unsigned)seL4_MessageInfo_get_length(info);
    for (unsigned i = 0; i < n && i < 6; i++) {
        a[i] = seL4_GetMR((int)i);
    }
    if (fastix_badge_type(badge) == FASTIX_BADGE_SERVER) {
        if (fastix_badge_pid(badge) == FASTIX_SRVID_TTYD) {
            return handle_ttyd(info, a);
        }
        if (fastix_badge_pid(badge) == FASTIX_SRVID_NETD) {
            return handle_netd(info, a, n);
        }
    }
    struct client *c = client_from_badge(badge);
    uint32_t owner = 0, extra = 0;
    current_caller_pid = c != NULL ? c->pid : 0;
    int64_t r = c != NULL ? dispatch(c, seL4_MessageInfo_get_label(info), a, &owner, &extra)
                          : -FASTIX_ESRCH;
    current_caller_pid = 0;
    seL4_SetMR(0, (uint64_t)r);
    if (r == -FASTIX_ESTALEFD) {
#ifdef FASTIX_TEST_HOOKS
        vfs_stale_replies++;
#endif
        seL4_SetMR(1, owner);
        if (extra != 0) {
            seL4_SetMR(2, extra);
            return 3;
        }
        return 2;
    }
#ifdef FASTIX_TEST_HOOKS
    if (seL4_MessageInfo_get_label(info) == FASTIX_VFS_TEST_STATS) {
        return 7;
    }
    if (seL4_MessageInfo_get_label(info) == FASTIX_VFS_TEST_PCACHE_STATS) {
        return 6;
    }
#endif
    return 1;
}

static int mount_boot_fs(struct vnode *root, const char *name, size_t nlen, uint32_t mode,
                         struct vnode *fs_root, const char *fstype)
{
    struct cred root_cred = { .uid = 0, .gid = 0 };
    struct vnode *dir = NULL;
    int err = root->ops->lookup(root, name, nlen, &dir);
    if (err == -FASTIX_ENOENT) {
        err = root->ops->create(root, name, nlen, FASTIX_S_IFDIR | mode, &root_cred, NULL, 0, &dir);
    }
    if (err == 0) {
        err = vfs_mount_typed(dir, fs_root, fstype);
        vnode_put(dir);
    }
    if (err != 0) {
        fs_root->ops->destroy(fs_root);
    }
    return err;
}

static void init_pcache(void)
{
    struct pcache_backend pc_be = {
        .alloc_frame = pc_be_alloc,
        .free_frame = pc_be_free,
        .invalidate = pc_be_invalidate,
        .wrprotect = pc_be_wrprotect,
    };
    pcache_init(&pc_be, FASTIX_PCACHE_MAX_FRAMES,
                FASTIX_PCACHE_MAX_FRAMES - FASTIX_PCACHE_DISK_RESERVE);
    fs_mmap_init();
}

static int mount_boot_trees(struct vnode *root, const struct cred *root_cred)
{
    struct vnode *dev_root = NULL;
    int err = devfs_new(root_cred, &dev_root);
    if (err == 0) {
        err = mount_boot_fs(root, "dev", 3, 0755u, dev_root, "devfs");
    }
    if (err == 0) {
        struct vnode *shm_root = NULL;
        err = tmpfs_new(SHM_FS_BYTES, 01777u, root_cred, &shm_root);
        if (err == 0) {
            err = mount_boot_fs(dev_root, "shm", 3, 01777u, shm_root, "tmpfs");
        }
    }
    if (err == 0) {
        struct vnode *proc_root = NULL;
        err = procfs_new(root_cred, &proc_root);
        if (err == 0) {
            err = mount_boot_fs(root, "proc", 4, 0555u, proc_root, "procfs");
        }
    }
    return err;
}

static int mount_programs(struct vnode *root, const struct cred *cr, const char *name, size_t len,
                          struct vnode **out)
{
    int err = tmpfs_new(ROOT_FS_BYTES, 0755u, cr, out);
    return err != 0 ? err : mount_boot_fs(root, name, len, 0755u, *out, "tmpfs");
}

static int load_boot_files(struct vnode *root, const struct cred *cr)
{
    struct vnode *bin = NULL;
    struct vnode *sbin = NULL;
    int err = mount_programs(root, cr, "bin", 3, &bin);
    if (err == 0) {
        err = mount_programs(root, cr, "sbin", 4, &sbin);
    }
    if (err != 0) {
        return err;
    }
    if (procd_call(FASTIX_SRV_INITRAMFS_INFO, 0, NULL) == 0) {
        uint64_t addr = seL4_GetMR(1);
        uint64_t size = seL4_GetMR(2);
        if (addr != 0 && size != 0) {
            err = cpio_unpack(root, (const void *)(uintptr_t)addr, (size_t)size);
        }
    }
    /* No clients can have a writable descriptor or mapping before this point. */
    bin->mnt->read_only = true;
    sbin->mnt->read_only = true;
    return err;
}

static int setup(void)
{
    int64_t heap = fastix_sys6(FASTIX_SYS_mmap, 0, HEAP_BYTES, FASTIX_PROT_READ | FASTIX_PROT_WRITE,
                               FASTIX_MAP_PRIVATE | FASTIX_MAP_ANONYMOUS, (uint64_t)-1, 0);
    if (heap < 0) {
        return (int)heap;
    }
    heap_next = (uint8_t *)(uintptr_t)heap;
    heap_end = heap_next + HEAP_BYTES;
    init_pcache();
    flock_module_init();
    tmpfs_module_init();
    ext2_module_init();
    devfs_module_init();
    procfs_module_init();
    struct cred root_cred = { .uid = 0, .gid = 0 };
    struct vnode *root;
    struct mount *m;
    int err = tmpfs_new(ROOT_FS_BYTES, 0755u, &root_cred, &root);
    if (err == 0) {
        err = vfs_mount_root(root, &m);
    }
    if (err == 0) {
        err = load_boot_files(root, &root_cred);
    }
    if (err == 0) {
        err = mount_boot_trees(root, &root_cred);
    }
    if (err == 0) {
        err = clients_init(root);
    }
    return err;
}

_Noreturn void vfsd_main(void);

_Noreturn void vfsd_main(void)
{
    fastix_sys_init();
    if (setup() != 0) {
        kprint_str("vfsd: setup failed\n");
        (void)fastix_sys1(FASTIX_SYS_exit_group, 1);
    }
    work_drain();
    seL4_CPtr ep = fastix_cptr_l1(FASTIX_CAP_SERVER_EP);
    seL4_CPtr reply = fastix_cptr_l1(FASTIX_CAP_SERVER_REPLY);
    seL4_Word badge = 0;
    seL4_MessageInfo_t info = seL4_Recv(ep, &badge, reply);
    for (;;) {
        if (fastix_badge_type(badge) == FASTIX_BADGE_NOTIFY) {
            work_drain();
            info = seL4_Recv(ep, &badge, reply);
            continue;
        }
        unsigned nret = handle(badge, info);
        info = seL4_ReplyRecv(ep, seL4_MessageInfo_new(0, 0, 0, nret), &badge, reply);
    }
}
