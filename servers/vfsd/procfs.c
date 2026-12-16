/* procfs.c - virtual /proc filesystem (see procfs.h). */
#include <stdbool.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/mman.h>
#include <fastix/tty_proto.h>
#include <fastix/vfs_proto.h>
#include <fastix_sys/sys.h>
#include <libos/mem.h>
#include <sel4/sel4.h>

#include "client.h"
#include "procfs.h"
#include "vfsd.h"

#define GEN_BUF_SIZE 4096u

enum pnode_kind {
    PN_ROOT = 0,
    PN_SELF,
    PN_VERSION,
    PN_UPTIME,
    PN_MOUNTS,
    PN_MEMINFO,
    PN_CPUINFO,
    PN_LOADAVG,
    PN_STAT,
    PN_KMSG,
    PN_PID_DIR,
    PN_PID_STAT,
    PN_PID_STATUS,
    PN_PID_CMDLINE,
    PN_PID_ENVIRON,
    PN_PID_MAPS,
    PN_PID_EXE,
    PN_PID_CWD,
    PN_PID_FD_DIR,
    PN_PID_FD_LINK,
};

struct pnode {
    struct vnode v;
    enum pnode_kind kind;
    uint32_t pid;
    int32_t fd_num;
    struct vnode *fs_root;
    char name[16]; /* decimal pid for PN_PID_DIR (used by dir_name / getcwd) */
    uint8_t name_len;
};

struct proc_entry_spec {
    const char *name;
    size_t len;
    enum pnode_kind kind;
    uint32_t mode;
    uint8_t dtype;
};

static const struct proc_entry_spec root_entries[] = {
    { "self", 4, PN_SELF, FASTIX_S_IFLNK | 0777u, FASTIX_DT_LNK },
    { "version", 7, PN_VERSION, FASTIX_S_IFREG | 0444u, FASTIX_DT_REG },
    { "uptime", 6, PN_UPTIME, FASTIX_S_IFREG | 0444u, FASTIX_DT_REG },
    { "mounts", 6, PN_MOUNTS, FASTIX_S_IFREG | 0444u, FASTIX_DT_REG },
    { "meminfo", 7, PN_MEMINFO, FASTIX_S_IFREG | 0444u, FASTIX_DT_REG },
    { "cpuinfo", 7, PN_CPUINFO, FASTIX_S_IFREG | 0444u, FASTIX_DT_REG },
    { "loadavg", 7, PN_LOADAVG, FASTIX_S_IFREG | 0444u, FASTIX_DT_REG },
    { "stat", 4, PN_STAT, FASTIX_S_IFREG | 0444u, FASTIX_DT_REG },
    { "kmsg", 4, PN_KMSG, FASTIX_S_IFREG | 0400u, FASTIX_DT_REG },
};

static const struct proc_entry_spec pid_entries[] = {
    { "stat", 4, PN_PID_STAT, FASTIX_S_IFREG | 0444u, FASTIX_DT_REG },
    { "status", 6, PN_PID_STATUS, FASTIX_S_IFREG | 0444u, FASTIX_DT_REG },
    { "cmdline", 7, PN_PID_CMDLINE, FASTIX_S_IFREG | 0444u, FASTIX_DT_REG },
    { "environ", 7, PN_PID_ENVIRON, FASTIX_S_IFREG | 0444u, FASTIX_DT_REG },
    { "maps", 4, PN_PID_MAPS, FASTIX_S_IFREG | 0444u, FASTIX_DT_REG },
    { "exe", 3, PN_PID_EXE, FASTIX_S_IFLNK | 0777u, FASTIX_DT_LNK },
    { "cwd", 3, PN_PID_CWD, FASTIX_S_IFLNK | 0777u, FASTIX_DT_LNK },
    { "fd", 2, PN_PID_FD_DIR, FASTIX_S_IFDIR | 0555u, FASTIX_DT_DIR },
};

#define N_ROOT_ENTRIES (sizeof(root_entries) / sizeof(root_entries[0]))
#define N_PID_ENTRIES  (sizeof(pid_entries) / sizeof(pid_entries[0]))

static struct slab_cache pnode_cache;
static const struct vnode_ops procfs_ops;
static char gen_buf[GEN_BUF_SIZE];
static char readdir_name[16];
static uint64_t root_count;

void procfs_module_init(void)
{
    slab_init(&pnode_cache, "procfs_node", sizeof(struct pnode), vfs_page_provider());
}

uint64_t procfs_live_nodes(void)
{
    return pnode_cache.in_use > root_count ? pnode_cache.in_use - root_count : 0;
}

static struct pnode *P(struct vnode *v)
{
    return (struct pnode *)(void *)v;
}

/* ---- small formatting helpers (no libc) ---- */

struct sbuf {
    char *p;
    size_t len;
    size_t cap;
};

static void sb_ch(struct sbuf *b, char c)
{
    if (b->len < b->cap) {
        b->p[b->len++] = c;
    }
}

static void sb_str(struct sbuf *b, const char *s)
{
    while (*s != '\0') {
        sb_ch(b, *s++);
    }
}

static void sb_u64(struct sbuf *b, uint64_t v)
{
    char tmp[24];
    unsigned n = 0;
    do {
        tmp[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v != 0);
    while (n > 0) {
        sb_ch(b, tmp[--n]);
    }
}

static void sb_hex_pad(struct sbuf *b, uint64_t v, unsigned digits)
{
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = digits; i > 0; i--) {
        sb_ch(b, hex[(v >> ((i - 1u) * 4u)) & 0xFu]);
    }
}

static size_t fmt_u32(char *dst, uint32_t v)
{
    struct sbuf b = { dst, 0, 15 };
    sb_u64(&b, v);
    dst[b.len] = '\0';
    return b.len;
}

static bool parse_u32(const char *s, size_t len, uint32_t *out)
{
    if (len == 0 || len > 10) {
        return false;
    }
    if (len > 1 && s[0] == '0') {
        return false;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        v = v * 10u + (uint64_t)(s[i] - '0');
        if (v > UINT32_MAX) {
            return false;
        }
    }
    *out = (uint32_t)v;
    return true;
}

/* ---- downward queries to procd (Rank 30 -> Rank 10) ---- */

struct proc_info_res {
    uint32_t ppid, pgid, sid;
    uint32_t uid, euid, gid, egid;
    uint32_t threads, vmas, pages;
    char state;
};

static int query_proc_info(uint32_t pid, struct proc_info_res *out)
{
    uint64_t arg = pid;
    int64_t rc = procd_call(FASTIX_SRV_PROC_INFO, 1, &arg);
    if (rc != 0) {
        return (int)rc;
    }
    uint64_t m1 = seL4_GetMR(1), m2 = seL4_GetMR(2), m3 = seL4_GetMR(3);
    uint64_t m4 = seL4_GetMR(4), m5 = seL4_GetMR(5);
    *out = (struct proc_info_res){
        .ppid = (uint32_t)m1,
        .pgid = (uint32_t)(m1 >> 32),
        .sid = (uint32_t)m2,
        .state = (char)((m2 >> 32) & 0xFFu),
        .threads = (uint32_t)(m2 >> 40),
        .uid = (uint32_t)m3,
        .euid = (uint32_t)(m3 >> 32),
        .gid = (uint32_t)m4,
        .egid = (uint32_t)(m4 >> 32),
        .vmas = (uint32_t)m5,
        .pages = (uint32_t)(m5 >> 32),
    };
    return 0;
}

static uint32_t query_proc_next(uint32_t after)
{
    uint64_t arg = after;
    if (procd_call(FASTIX_SRV_PROC_NEXT, 1, &arg) != 0) {
        return 0;
    }
    return (uint32_t)seL4_GetMR(1);
}

static int query_proc_text(uint32_t pid, uint32_t kind, char *dst, size_t cap, size_t *out_len)
{
    size_t pos = 0;
    while (pos < cap) {
        uint64_t mr[3] = { pid, kind, pos };
        int64_t rc = procd_call(FASTIX_SRV_PROC_TEXT, 3, mr);
        if (rc < 0) {
            return (int)rc;
        }
        if (rc == 0) {
            break;
        }
        size_t got = (size_t)rc;
        if (got > FASTIX_IPC_INLINE_DATA_MAX) {
            got = FASTIX_IPC_INLINE_DATA_MAX;
        }
        uint8_t tmp[FASTIX_IPC_INLINE_DATA_MAX];
        size_t nw = (got + 7u) / 8u;
        for (size_t i = 0; i < nw; i++) {
            uint64_t w = seL4_GetMR((int)(1u + i));
            memcpy(tmp + i * 8u, &w, 8u);
        }
        size_t take = got < cap - pos ? got : cap - pos;
        memcpy(dst + pos, tmp, take);
        pos += take;
        if (got < FASTIX_IPC_INLINE_DATA_MAX) {
            break;
        }
    }
    *out_len = pos;
    return 0;
}

/* ---- content generators ---- */

static uint64_t make_ino(enum pnode_kind kind, uint32_t pid, int32_t fd_num)
{
    return ((uint64_t)pid << 20) | ((uint64_t)(kind & 0xFFu) << 12) |
           (uint64_t)(fd_num >= 0 ? (uint32_t)fd_num & 0xFFFu : 0u) | 1ULL;
}

static struct vnode *pnode_alloc(struct vnode *fs_root, struct mount *mnt, enum pnode_kind kind,
                                 uint32_t mode, uint32_t pid, int32_t fd_num, uint32_t uid,
                                 uint32_t gid)
{
    struct pnode *pn = slab_alloc(&pnode_cache);
    if (pn == NULL) {
        return NULL;
    }
    memset(pn, 0, sizeof(*pn));
    struct fastix_timespec now;
    vfs_now(&now);
    pn->kind = kind;
    pn->pid = pid;
    pn->fd_num = fd_num;
    pn->fs_root = fs_root;
    pn->v.ino = make_ino(kind, pid, fd_num);
    pn->v.mode = mode;
    pn->v.nlink = (mode & FASTIX_S_IFMT) == FASTIX_S_IFDIR ? 2u : 1u;
    pn->v.refs = 1;
    pn->v.uid = uid;
    pn->v.gid = gid;
    pn->v.atime = now;
    pn->v.mtime = now;
    pn->v.ctime = now;
    pn->v.mnt = mnt;
    pn->v.ops = &procfs_ops;
    pn->v.transient = true;
    if (kind == PN_PID_DIR) {
        pn->name_len = (uint8_t)fmt_u32(pn->name, pid);
    }
    mnt->refs++;
    return &pn->v;
}

static size_t gen_mounts(struct sbuf *b)
{
    static char pbuf[FASTIX_PATH_MAX];
    for (uint32_t i = 0; i < VFS_MAX_MOUNTS; i++) {
        const struct mount *m = vfs_mount_at(i);
        if (m == NULL) {
            continue;
        }
        const char *fstype = m->fs_type != NULL ? m->fs_type : "unknown";
        size_t plen = 0;
        const char *mp =
            m->mountpoint == NULL ? "/" : vfs_dir_path(m->mountpoint, pbuf, sizeof(pbuf), &plen);
        if (mp == NULL) {
            continue;
        }
        sb_str(b, fstype);
        sb_ch(b, ' ');
        sb_str(b, mp);
        sb_ch(b, ' ');
        sb_str(b, fstype);
        sb_str(b, m->read_only ? " ro 0 0\n" : " rw 0 0\n");
    }
    return b->len;
}

static size_t gen_meminfo(struct sbuf *b)
{
    uint64_t free_b = 0, live_frames = 0, total_b = 0;
    if (procd_call(FASTIX_SRV_SYS_INFO, 0, NULL) == 0) {
        free_b = seL4_GetMR(1);
        live_frames = seL4_GetMR(2);
        total_b = seL4_GetMR(4);
    }
    sb_str(b, "MemTotal:       ");
    sb_u64(b, total_b / 1024u);
    sb_str(b, " kB\nMemFree:        ");
    sb_u64(b, free_b / 1024u);
    sb_str(b, " kB\nMemAvailable:   ");
    sb_u64(b, free_b / 1024u);
    sb_str(b, " kB\nActive:         ");
    sb_u64(b, (live_frames * FASTIX_PAGE_SIZE) / 1024u);
    sb_str(b, " kB\n");
    return b->len;
}

static size_t gen_pid_stat(struct sbuf *b, uint32_t pid)
{
    struct proc_info_res pi;
    if (query_proc_info(pid, &pi) != 0) {
        return 0;
    }
    char comm[32];
    size_t clen = 0;
    if (query_proc_text(pid, FASTIX_PTEXT_COMM, comm, sizeof(comm) - 1, &clen) != 0 || clen == 0) {
        memcpy(comm, "?", 2);
        clen = 1;
    }
    comm[clen] = '\0';
    sb_u64(b, pid);
    sb_str(b, " (");
    sb_str(b, comm);
    sb_str(b, ") ");
    sb_ch(b, pi.state);
    sb_ch(b, ' ');
    sb_u64(b, pi.ppid);
    sb_ch(b, ' ');
    sb_u64(b, pi.pgid);
    sb_ch(b, ' ');
    sb_u64(b, pi.sid);
    sb_str(b, " 0 0 0 0 0 0 0 0 0 0 0 0 ");
    sb_u64(b, pi.threads);
    sb_str(b, " 0 0 0 ");
    sb_u64(b, pi.pages);
    sb_ch(b, '\n');
    return b->len;
}

static size_t gen_pid_status(struct sbuf *b, uint32_t pid)
{
    struct proc_info_res pi;
    if (query_proc_info(pid, &pi) != 0) {
        return 0;
    }
    char comm[32];
    size_t clen = 0;
    if (query_proc_text(pid, FASTIX_PTEXT_COMM, comm, sizeof(comm) - 1, &clen) != 0 || clen == 0) {
        memcpy(comm, "?", 2);
        clen = 1;
    }
    comm[clen] = '\0';
    sb_str(b, "Name:\t");
    sb_str(b, comm);
    sb_str(b, "\nState:\t");
    sb_ch(b, pi.state);
    sb_str(b, "\nPid:\t");
    sb_u64(b, pid);
    sb_str(b, "\nPPid:\t");
    sb_u64(b, pi.ppid);
    sb_str(b, "\nUid:\t");
    sb_u64(b, pi.uid);
    sb_ch(b, '\t');
    sb_u64(b, pi.euid);
    sb_str(b, "\nGid:\t");
    sb_u64(b, pi.gid);
    sb_ch(b, '\t');
    sb_u64(b, pi.egid);
    sb_str(b, "\nThreads:\t");
    sb_u64(b, pi.threads);
    sb_str(b, "\nVmRSS:\t");
    sb_u64(b, (uint64_t)pi.pages * (FASTIX_PAGE_SIZE / 1024u));
    sb_str(b, " kB\n");
    return b->len;
}

static size_t gen_pid_maps(struct sbuf *b, uint32_t pid)
{
    uint64_t cursor = 0;
    for (unsigned guard = 0; guard < 1024 && b->len + 64 < b->cap; guard++) {
        uint64_t mr[2] = { pid, cursor };
        int64_t rc = procd_call(FASTIX_SRV_PROC_MAP, 2, mr);
        if (rc != 1) {
            break;
        }
        uint64_t start = seL4_GetMR(1);
        uint64_t end = seL4_GetMR(2);
        uint64_t pf = seL4_GetMR(3);
        uint32_t prot = (uint32_t)pf;
        uint32_t flags = (uint32_t)(pf >> 32);
        sb_hex_pad(b, start, 12);
        sb_ch(b, '-');
        sb_hex_pad(b, end, 12);
        sb_ch(b, ' ');
        sb_ch(b, (prot & FASTIX_PROT_READ) ? 'r' : '-');
        sb_ch(b, (prot & FASTIX_PROT_WRITE) ? 'w' : '-');
        sb_ch(b, (prot & FASTIX_PROT_EXEC) ? 'x' : '-');
        sb_ch(b, (flags & 0x4u) ? 's' : 'p'); /* VMA_SHARED = 0x4 */
        sb_str(b, " 00000000 00:00 0\n");
        if (end <= cursor) {
            break;
        }
        cursor = end;
    }
    return b->len;
}

static size_t generate_file(struct pnode *pn, struct sbuf *b)
{
    switch (pn->kind) {
    case PN_VERSION:
        sb_str(b, "Fastix 0.4.0 (seL4 17.0.0 aarch64)\n");
        return b->len;
    case PN_UPTIME: {
        uint64_t ns = fastix_clock_mono_ns();
        uint64_t sec = ns / FASTIX_NSEC_PER_SEC;
        uint64_t cs = (ns % FASTIX_NSEC_PER_SEC) / 10000000ULL;
        sb_u64(b, sec);
        sb_ch(b, '.');
        if (cs < 10) {
            sb_ch(b, '0');
        }
        sb_u64(b, cs);
        sb_ch(b, ' ');
        sb_u64(b, sec);
        sb_ch(b, '.');
        if (cs < 10) {
            sb_ch(b, '0');
        }
        sb_u64(b, cs);
        sb_ch(b, '\n');
        return b->len;
    }
    case PN_MOUNTS:
        return gen_mounts(b);
    case PN_MEMINFO:
        return gen_meminfo(b);
    case PN_CPUINFO:
        sb_str(b,
               "processor\t: 0\nBogoMIPS\t: 100.00\nFeatures\t: fp asimd\nCPU architecture: 8\n");
        return b->len;
    case PN_LOADAVG: {
        uint64_t np = 1;
        if (procd_call(FASTIX_SRV_SYS_INFO, 0, NULL) == 0) {
            np = seL4_GetMR(3);
        }
        sb_str(b, "0.00 0.00 0.00 1/");
        sb_u64(b, np);
        sb_str(b, " 1\n");
        return b->len;
    }
    case PN_STAT: {
        uint64_t np = 1;
        if (procd_call(FASTIX_SRV_SYS_INFO, 0, NULL) == 0) {
            np = seL4_GetMR(3);
        }
        sb_str(b, "cpu  0 0 0 0 0 0 0 0 0 0\nprocesses ");
        sb_u64(b, np);
        sb_ch(b, '\n');
        return b->len;
    }
    case PN_KMSG:
    case PN_PID_ENVIRON:
        return 0;
    case PN_PID_STAT:
        return gen_pid_stat(b, pn->pid);
    case PN_PID_STATUS:
        return gen_pid_status(b, pn->pid);
    case PN_PID_CMDLINE: {
        size_t len = 0;
        if (query_proc_text(pn->pid, FASTIX_PTEXT_CMDLINE, b->p, b->cap, &len) == 0) {
            b->len = len;
        }
        return b->len;
    }
    case PN_PID_MAPS:
        return gen_pid_maps(b, pn->pid);
    default:
        return 0;
    }
}

/* ---- vnode_ops ---- */

static int p_lookup_root(struct vnode *dir, const char *name, size_t len, struct vnode **out)
{
    for (size_t i = 0; i < N_ROOT_ENTRIES; i++) {
        if (root_entries[i].len == len && memcmp(root_entries[i].name, name, len) == 0) {
            *out =
                pnode_alloc(dir, dir->mnt, root_entries[i].kind, root_entries[i].mode, 0, -1, 0, 0);
            return *out != NULL ? 0 : -FASTIX_ENOMEM;
        }
    }
    uint32_t pid = 0;
    if (!parse_u32(name, len, &pid) || pid == 0) {
        return -FASTIX_ENOENT;
    }
    struct proc_info_res pi;
    int err = query_proc_info(pid, &pi);
    if (err != 0) {
        return err;
    }
    *out = pnode_alloc(dir, dir->mnt, PN_PID_DIR, FASTIX_S_IFDIR | 0555u, pid, -1, pi.uid, pi.gid);
    return *out != NULL ? 0 : -FASTIX_ENOMEM;
}

static int p_lookup_pid(struct pnode *dn, const char *name, size_t len, struct vnode **out)
{
    struct proc_info_res pi;
    int err = query_proc_info(dn->pid, &pi);
    if (err != 0) {
        return err;
    }
    for (size_t i = 0; i < N_PID_ENTRIES; i++) {
        if (pid_entries[i].len == len && memcmp(pid_entries[i].name, name, len) == 0) {
            *out = pnode_alloc(dn->fs_root, dn->v.mnt, pid_entries[i].kind, pid_entries[i].mode,
                               dn->pid, -1, pi.uid, pi.gid);
            return *out != NULL ? 0 : -FASTIX_ENOMEM;
        }
    }
    return -FASTIX_ENOENT;
}

static int p_lookup_fd(struct pnode *dn, const char *name, size_t len, struct vnode **out)
{
    uint32_t fd = 0;
    if (!parse_u32(name, len, &fd) || fd >= FASTIX_DEFAULT_NOFILE) {
        return -FASTIX_ENOENT;
    }
    const struct client *c = client_find_pid(dn->pid);
    if (c == NULL || fd_get(c, (int64_t)fd) == NULL) {
        return -FASTIX_ENOENT;
    }
    *out = pnode_alloc(dn->fs_root, dn->v.mnt, PN_PID_FD_LINK, FASTIX_S_IFLNK | 0700u, dn->pid,
                       (int32_t)fd, dn->v.uid, dn->v.gid);
    return *out != NULL ? 0 : -FASTIX_ENOMEM;
}

static int p_lookup(struct vnode *dir, const char *name, size_t len, struct vnode **out)
{
    struct pnode *dn = P(dir);
    if (dn->kind == PN_ROOT) {
        return p_lookup_root(dir, name, len, out);
    }
    if (dn->kind == PN_PID_DIR) {
        return p_lookup_pid(dn, name, len, out);
    }
    if (dn->kind == PN_PID_FD_DIR) {
        return p_lookup_fd(dn, name, len, out);
    }
    return -FASTIX_ENOENT;
}

static int p_ro_create(struct vnode *dir, const char *name, size_t len, uint32_t mode,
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

static int p_ro_link(struct vnode *dir, const char *name, size_t len, struct vnode *v)
{
    (void)dir;
    (void)name;
    (void)len;
    (void)v;
    return -FASTIX_EROFS;
}

static int p_ro_unlink(struct vnode *dir, const char *name, size_t len)
{
    (void)dir;
    (void)name;
    (void)len;
    return -FASTIX_EROFS;
}

static int p_ro_rename(struct vnode *odir, const char *oname, size_t olen, struct vnode *ndir,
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

static struct vnode *p_parent(struct vnode *dir)
{
    struct pnode *dn = P(dir);
    if (dn->kind == PN_PID_FD_DIR) {
        return pnode_alloc(dn->fs_root, dir->mnt, PN_PID_DIR, FASTIX_S_IFDIR | 0555u, dn->pid, -1,
                           dir->uid, dir->gid);
    }
    vnode_get(dn->fs_root);
    return dn->fs_root;
}

static int p_dir_name(struct vnode *dir, const char **name, size_t *len)
{
    struct pnode *dn = P(dir);
    if (dn->kind == PN_PID_DIR) {
        *name = dn->name;
        *len = dn->name_len;
        return 0;
    }
    if (dn->kind == PN_PID_FD_DIR) {
        *name = "fd";
        *len = 2;
        return 0;
    }
    return -FASTIX_ENOENT;
}

static bool p_dir_empty(struct vnode *dir)
{
    (void)dir;
    return false;
}

static int64_t p_read(struct vnode *v, uint64_t off, void *buf, size_t len)
{
    struct sbuf b = { gen_buf, 0, sizeof(gen_buf) };
    size_t total = generate_file(P(v), &b);
    if (off >= total) {
        return 0;
    }
    size_t n = total - (size_t)off;
    if (n > len) {
        n = len;
    }
    memcpy(buf, gen_buf + off, n);
    return (int64_t)n;
}

static int64_t p_write(struct vnode *v, uint64_t off, const void *buf, size_t len)
{
    (void)v;
    (void)off;
    (void)buf;
    (void)len;
    return -FASTIX_EROFS;
}

static int p_truncate(struct vnode *v, uint64_t size)
{
    (void)v;
    (void)size;
    return -FASTIX_EROFS;
}

static int p_readlink(struct vnode *v, char *buf, size_t cap, size_t *len)
{
    struct pnode *pn = P(v);
    struct sbuf b = { gen_buf, 0, sizeof(gen_buf) - 1 };

    if (pn->kind == PN_SELF) {
        sb_u64(&b, vfs_caller_pid());
    } else if (pn->kind == PN_PID_EXE) {
        size_t elen = 0;
        int err = query_proc_text(pn->pid, FASTIX_PTEXT_EXE, gen_buf, sizeof(gen_buf) - 1, &elen);
        if (err != 0) {
            return err;
        }
        if (elen == 0) {
            return -FASTIX_ENOENT;
        }
        b.len = elen;
    } else if (pn->kind == PN_PID_CWD) {
        const struct client *c = client_find_pid(pn->pid);
        if (c == NULL || c->cwd == NULL) {
            return -FASTIX_ENOENT;
        }
        size_t plen = 0;
        const char *p = vfs_dir_path(c->cwd, gen_buf, sizeof(gen_buf), &plen);
        if (p == NULL) {
            return -FASTIX_ENOENT;
        }
        size_t n = plen < cap ? plen : cap;
        memcpy(buf, p, n);
        *len = n;
        return 0;
    } else if (pn->kind == PN_PID_FD_LINK) {
        const struct client *c = client_find_pid(pn->pid);
        const struct ofd *o = c != NULL ? fd_get(c, pn->fd_num) : NULL;
        if (o == NULL) {
            return -FASTIX_ENOENT;
        }
        if (o->owner == FASTIX_OWNER_PROCD) {
            const char *tag = o->kind == FASTIX_OBJ_PIPE       ? "pipe:["
                              : o->kind == FASTIX_OBJ_TIMERFD  ? "timerfd:["
                              : o->kind == FASTIX_OBJ_SIGNALFD ? "signalfd:["
                                                               : "eventfd:[";
            sb_str(&b, tag);
            sb_u64(&b, o->obj);
            sb_ch(&b, ']');
        } else if (o->owner == FASTIX_OWNER_NETD) {
            sb_str(&b, "socket:[");
            sb_u64(&b, o->obj);
            sb_ch(&b, ']');
        } else if (o->owner == FASTIX_OWNER_TTYD) {
            uint32_t s = fastix_tty_obj_slot(o->obj);
            if (s == FASTIX_TTY_SLOT_CONSOLE) {
                sb_str(&b, "/dev/console");
            } else if (s >= FASTIX_TTY_SLOT_TTY2 && s < FASTIX_TTY_SLOT_END) {
                sb_str(&b, "/dev/tty");
                sb_u64(&b, 2u + s - FASTIX_TTY_SLOT_TTY2);
            } else if (s >= 3u && (s & 1u) == 1u) {
                sb_str(&b, "/dev/pts/");
                sb_u64(&b, (s - 3u) / 2u);
            } else {
                sb_str(&b, "/dev/ptmx");
            }
        } else if (vnode_is_dir(o->v)) {
            size_t plen = 0;
            const char *p = vfs_dir_path(o->v, gen_buf, sizeof(gen_buf), &plen);
            if (p != NULL) {
                size_t n = plen < cap ? plen : cap;
                memcpy(buf, p, n);
                *len = n;
                return 0;
            }
            sb_str(&b, "dir:[");
            sb_u64(&b, o->v->ino);
            sb_ch(&b, ']');
        } else {
            sb_str(&b, "vnode:[");
            sb_u64(&b, o->v->mnt != NULL ? o->v->mnt->id : 0u);
            sb_ch(&b, ':');
            sb_u64(&b, o->v->ino);
            sb_ch(&b, ']');
        }
    } else {
        return -FASTIX_EINVAL;
    }

    size_t n = b.len < cap ? b.len : cap;
    memcpy(buf, gen_buf, n);
    *len = n;
    return 0;
}

static int p_readdir(struct vnode *dir, uint64_t cookie, struct dir_entry *out)
{
    struct pnode *dn = P(dir);
    if (cookie < 2u) {
        uint64_t pino = cookie == 0 ? dir->ino : dn->fs_root->ino;
        *out = (struct dir_entry){
            .ino = pino,
            .cookie = cookie + 1u,
            .type = FASTIX_DT_DIR,
            .name = "..",
            .len = cookie == 0 ? 1u : 2u,
        };
        return 1;
    }
    if (dn->kind == PN_ROOT) {
        uint64_t idx = cookie - 2u;
        if (idx < N_ROOT_ENTRIES) {
            *out = (struct dir_entry){
                .ino = make_ino(root_entries[idx].kind, 0, -1),
                .cookie = cookie + 1u,
                .type = root_entries[idx].dtype,
                .name = root_entries[idx].name,
                .len = root_entries[idx].len,
            };
            return 1;
        }
        uint32_t after = (uint32_t)(idx - N_ROOT_ENTRIES);
        uint32_t pid = query_proc_next(after);
        if (pid == 0) {
            return 0;
        }
        size_t nlen = fmt_u32(readdir_name, pid);
        *out = (struct dir_entry){
            .ino = make_ino(PN_PID_DIR, pid, -1),
            .cookie = 2u + N_ROOT_ENTRIES + pid,
            .type = FASTIX_DT_DIR,
            .name = readdir_name,
            .len = nlen,
        };
        return 1;
    }
    if (dn->kind == PN_PID_DIR) {
        uint64_t idx = cookie - 2u;
        if (idx >= N_PID_ENTRIES) {
            return 0;
        }
        *out = (struct dir_entry){
            .ino = make_ino(pid_entries[idx].kind, dn->pid, -1),
            .cookie = cookie + 1u,
            .type = pid_entries[idx].dtype,
            .name = pid_entries[idx].name,
            .len = pid_entries[idx].len,
        };
        return 1;
    }
    if (dn->kind == PN_PID_FD_DIR) {
        const struct client *c = client_find_pid(dn->pid);
        if (c == NULL) {
            return 0;
        }
        for (int64_t fd = (int64_t)(cookie - 2u); fd < FASTIX_DEFAULT_NOFILE; fd++) {
            if (fd_get(c, fd) != NULL) {
                size_t nlen = fmt_u32(readdir_name, (uint32_t)fd);
                *out = (struct dir_entry){
                    .ino = make_ino(PN_PID_FD_LINK, dn->pid, (int32_t)fd),
                    .cookie = (uint64_t)fd + 3u,
                    .type = FASTIX_DT_LNK,
                    .name = readdir_name,
                    .len = nlen,
                };
                return 1;
            }
        }
    }
    return 0;
}

static void p_free(struct vnode *v)
{
    slab_free(&pnode_cache, P(v));
}

static void p_destroy(struct vnode *root)
{
    root_count--;
    slab_free(&pnode_cache, P(root));
}

static const struct vnode_ops procfs_ops = {
    .lookup = p_lookup,
    .create = p_ro_create,
    .link = p_ro_link,
    .unlink = p_ro_unlink,
    .rename = p_ro_rename,
    .parent = p_parent,
    .dir_name = p_dir_name,
    .dir_empty = p_dir_empty,
    .read = p_read,
    .write = p_write,
    .truncate = p_truncate,
    .readlink = p_readlink,
    .readdir = p_readdir,
    .free = p_free,
    .destroy = p_destroy,
};

int procfs_new(const struct cred *cr, struct vnode **root)
{
    struct pnode *pn = slab_alloc(&pnode_cache);
    if (pn == NULL) {
        return -FASTIX_ENOMEM;
    }
    memset(pn, 0, sizeof(*pn));
    struct fastix_timespec now;
    vfs_now(&now);
    pn->kind = PN_ROOT;
    pn->fs_root = &pn->v;
    pn->v.ino = 1;
    pn->v.mode = FASTIX_S_IFDIR | 0555u;
    pn->v.nlink = 2;
    pn->v.refs = 1;
    pn->v.uid = cr->uid;
    pn->v.gid = cr->gid;
    pn->v.atime = now;
    pn->v.mtime = now;
    pn->v.ctime = now;
    pn->v.ops = &procfs_ops;
    pn->v.transient = false;
    root_count++;
    *root = &pn->v;
    return 0;
}
