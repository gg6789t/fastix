/*
 * vfs_call.c - libfastix_sys: file system calls to vfsd (docs/adr/0008-syscall-bridge.md).
 * vfsd reads and writes only the calling thread's I/O window, so each call's paths and
 * buffers are copied in and out of it, as a per-call table says. A call on an FD that
 * procd owns (pipes, eventfds) is repeated at procd with the caller's own buffers. Each use of
 * the window is a fastix_win_enter/leave section, so no signal handler runs in the middle.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/time_abi.h>
#include <fastix/tty_proto.h>
#include <fastix/vfs_proto.h>
#include <fastix_sys/sys.h>

#include "sys_internal.h"

/* How vfsd sees each argument of a call (3 bits per argument). */
enum arg_kind {
    A_VAL = 0, /* passed unchanged */
    A_PATH,    /* NUL-terminated string (NULL stays NULL), copied in */
    A_IN,      /* buffer of `next argument` bytes, copied in */
    A_OUT,     /* buffer of `next argument` bytes, result-count bytes copied out */
    A_STAT,    /* struct stat, copied out on success */
    A_STATFS,  /* struct statfs, copied out on success */
    A_TIMES2,  /* struct timespec[2] (NULL stays NULL), copied in */
};

#define KIND_BITS 3u
#define K_(a, b, c, d, e, ...)                                                  \
    ((a) | (b) << KIND_BITS | (c) << (2 * KIND_BITS) | (d) << (3 * KIND_BITS) | \
     (e) << (4 * KIND_BITS))
#define K(...)          K_(__VA_ARGS__, 0, 0, 0, 0, 0)
#define SPEC(name, ...) [FASTIX_SYS_##name - FASTIX_SYSGRP_FS] = K(__VA_ARGS__)

/* Calls not listed take only plain values. */
static const uint16_t vfs_spec[FASTIX_SYSGRP_NET - FASTIX_SYSGRP_FS] = {
    SPEC(openat, A_VAL, A_PATH),
    SPEC(pread64, A_VAL, A_OUT),
    SPEC(pwrite64, A_VAL, A_IN),
    SPEC(truncate, A_PATH),
    SPEC(fstat, A_VAL, A_STAT),
    SPEC(newfstatat, A_VAL, A_PATH, A_STAT),
    SPEC(statfs, A_PATH, A_STATFS),
    SPEC(fstatfs, A_VAL, A_STATFS),
    SPEC(faccessat, A_VAL, A_PATH),
    SPEC(fchmodat, A_VAL, A_PATH),
    SPEC(fchownat, A_VAL, A_PATH),
    SPEC(utimensat, A_VAL, A_PATH, A_TIMES2),
    SPEC(mkdirat, A_VAL, A_PATH),
    SPEC(mknodat, A_VAL, A_PATH),
    SPEC(unlinkat, A_VAL, A_PATH),
    SPEC(renameat2, A_VAL, A_PATH, A_VAL, A_PATH),
    SPEC(linkat, A_VAL, A_PATH, A_VAL, A_PATH),
    SPEC(symlinkat, A_PATH, A_VAL, A_PATH),
    SPEC(readlinkat, A_VAL, A_PATH, A_OUT),
    SPEC(getdents64, A_VAL, A_OUT),
    SPEC(getcwd, A_OUT),
    SPEC(chdir, A_PATH),
    SPEC(chroot, A_PATH),
    SPEC(mount, A_PATH, A_PATH, A_PATH, A_VAL, A_PATH),
    SPEC(umount2, A_PATH),
};

/* I/O window layout for marshalled calls: path slots, then one data buffer. */
#define WIN_PATH_SLOTS 4u
#define WIN_DATA_OFF   (WIN_PATH_SLOTS * FASTIX_PATH_MAX)
#define WIN_DATA_MAX   (FASTIX_IOWIN_STRIDE - WIN_DATA_OFF)
_Static_assert(WIN_DATA_OFF < FASTIX_IOWIN_STRIDE, "I/O window too small for path slots");

/* Copies a path into window slot `slot`; returns its window address or -errno. */
static int64_t put_path(uint64_t user, unsigned slot)
{
    if (user == 0) {
        return 0;
    }
    const char *src = (const char *)(uintptr_t)user;
    char *dst = (char *)fastix_iowin() + (size_t)slot * FASTIX_PATH_MAX;
    for (size_t i = 0; i < FASTIX_PATH_MAX; i++) {
        dst[i] = src[i];
        if (src[i] == '\0') {
            return (int64_t)(uintptr_t)dst;
        }
    }
    return -FASTIX_ENAMETOOLONG;
}

struct marshal {
    uint64_t m[6];   /* arguments as vfsd sees them */
    unsigned out;    /* A_OUT, A_STAT or A_VAL (nothing to copy back) */
    uint64_t user;   /* caller's output buffer */
    uint64_t length; /* bytes the caller's output buffer holds */
};

static int64_t marshal_buffer(struct marshal *ms, const uint64_t a[6], unsigned i, unsigned kind)
{
    uint8_t *data = (uint8_t *)fastix_iowin() + WIN_DATA_OFF;
    if (kind == A_TIMES2) {
        if (a[i] == 0) {
            ms->m[i] = 0;
            return 0;
        }
        __builtin_memcpy(data, (const void *)(uintptr_t)a[i], 2u * sizeof(struct fastix_timespec));
        ms->m[i] = (uint64_t)(uintptr_t)data;
        return 0;
    }
    bool fixed = kind == A_STAT || kind == A_STATFS;
    if (fixed && a[i] == 0) {
        return -FASTIX_EFAULT;
    }
    uint64_t len = kind == A_STAT     ? sizeof(struct fastix_stat)
                   : kind == A_STATFS ? sizeof(struct fastix_statfs)
                                      : a[i + 1];
    if (!fixed) {
        len = len < WIN_DATA_MAX ? len : WIN_DATA_MAX; /* a short count, as POSIX allows */
        ms->m[i + 1] = len;
    }
    if (kind == A_IN) {
        __builtin_memcpy(data, (const void *)(uintptr_t)a[i], (size_t)len);
    } else {
        ms->out = kind;
        ms->user = a[i];
        ms->length = len;
    }
    ms->m[i] = (uint64_t)(uintptr_t)data;
    return 0;
}

static int64_t marshal_args(struct marshal *ms, uint32_t nr, const uint64_t a[6])
{
    uint32_t spec = vfs_spec[nr - FASTIX_SYSGRP_FS];
    unsigned slot = 0;
    for (unsigned i = 0; i < 6; i++) {
        ms->m[i] = a[i];
    }
    ms->out = A_VAL;
    for (unsigned i = 0; i < 5; i++) {
        unsigned kind = (spec >> (i * KIND_BITS)) & ((1u << KIND_BITS) - 1u);
        int64_t r = 0;
        if (kind == A_PATH) {
            r = put_path(a[i], slot++);
            ms->m[i] = (uint64_t)r;
        } else if (kind != A_VAL) {
            r = marshal_buffer(ms, a, i, kind);
        }
        if (r < 0) {
            return r;
        }
    }
    return 0;
}

static void copy_out(const struct marshal *ms, int64_t r)
{
    const uint8_t *data = (const uint8_t *)fastix_iowin() + WIN_DATA_OFF;
    uint64_t n = 0;
    if ((ms->out == A_STAT || ms->out == A_STATFS) && r == 0) {
        n = ms->length;
    } else if (ms->out == A_OUT && r > 0) {
        n = (uint64_t)r < ms->length ? (uint64_t)r : ms->length;
    }
    if (n != 0) {
        __builtin_memcpy((void *)(uintptr_t)ms->user, data, (size_t)n);
    }
}

/* One vfsd read/write of `n` window bytes (offset `off` for pread/pwrite). */
static int64_t window_rw(uint32_t nr, uint64_t fd, uint64_t n, uint64_t off, uint32_t *owner_out)
{
    uint64_t more[FASTIX_CALL_MORE];
    uint64_t a[4] = { fd, (uint64_t)(uintptr_t)fastix_iowin(), n, off };
    int64_t r = fastix_vfs(nr, 4, a, more);
    *owner_out = r == -FASTIX_ESTALEFD ? (uint32_t)more[0] : 0u;
    return r;
}

struct iov {
    uint64_t base;
    uint64_t len;
};

/* Copies bytes [from, from + n) of the iovec list to (gather) or from (scatter) `buf`. */
static void iov_copy(const struct iov *iov, uint64_t cnt, uint64_t from, uint8_t *buf, uint64_t n,
                     int gather)
{
    for (uint64_t i = 0; i < cnt && n > 0; i++) {
        if (from >= iov[i].len) {
            from -= iov[i].len;
            continue;
        }
        uint64_t k = iov[i].len - from < n ? iov[i].len - from : n;
        uint8_t *u = (uint8_t *)(uintptr_t)(iov[i].base + from);
        __builtin_memcpy(gather ? buf : u, gather ? u : buf, (size_t)k);
        buf += k;
        n -= k;
        from = 0;
    }
}

static int64_t iov_total(const struct iov *iov, uint64_t cnt, uint64_t *total)
{
    if (cnt > FASTIX_IOV_MAX || (cnt != 0 && iov == NULL)) {
        return -FASTIX_EINVAL;
    }
    *total = 0;
    for (uint64_t i = 0; i < cnt; i++) {
        if (iov[i].len > (uint64_t)INT64_MAX - *total) {
            return -FASTIX_EINVAL;
        }
        *total += iov[i].len;
    }
    return 0;
}

/*
 * readv/writev on an FD procd owns (pipes, eventfds; plain read/write only, no offset). Up to
 * PIPE_BUF bytes go through a stack buffer as one call, so a small writev stays atomic; a
 * larger write goes one iovec at a time, a larger read fills the first non-empty iovec.
 * On a stale FD hint on the first call, sets *stale_owner and returns -FASTIX_ESTALEFD.
 */
static int64_t procd_vec_rw(uint32_t nr, uint64_t fd, const struct iov *iov, uint64_t cnt,
                            uint64_t total, uint32_t *stale_owner)
{
    uint8_t small[FASTIX_PIPE_BUF];
    uint64_t more[FASTIX_CALL_MORE];
    int is_write = nr == FASTIX_SYS_write;
    if (total <= sizeof(small)) {
        if (is_write) {
            iov_copy(iov, cnt, 0, small, total, 1);
        }
        uint64_t b[3] = { fd, (uint64_t)(uintptr_t)small, total };
        int64_t r = fastix_call(nr, 3, b, more);
        if (r == -FASTIX_ESTALEFD) {
            *stale_owner = (uint32_t)more[0];
        } else if (!is_write && r > 0) {
            iov_copy(iov, cnt, 0, small, (uint64_t)r, 0);
        }
        return r;
    }
    int64_t done = 0;
    for (uint64_t i = 0; i < cnt; i++) {
        if (iov[i].len == 0) {
            continue;
        }
        uint64_t b[3] = { fd, iov[i].base, iov[i].len };
        int64_t r = fastix_call(nr, 3, b, more);
        if (r == -FASTIX_ESTALEFD && done == 0) {
            *stale_owner = (uint32_t)more[0];
            return r;
        }
        if (r <= 0) {
            return done > 0 ? done : r;
        }
        done += r;
        if (!is_write || (uint64_t)r < iov[i].len) {
            break;
        }
    }
    return done;
}

static int64_t tty_vec_rw(uint32_t base, int is_write, const uint64_t a[6], const struct iov *iov,
                          uint64_t total, uint32_t *stale_owner)
{
    uint64_t done = 0;
    uint64_t timed = 0;
    uint64_t tid = (uint64_t)fastix_tid_slot() + 1u;
    int64_t r = 0;
    *stale_owner = 0;
    for (;;) {
        uint64_t n = total - done < FASTIX_IOWIN_STRIDE ? total - done : FASTIX_IOWIN_STRIDE;
        uint64_t more[FASTIX_CALL_MORE];
        fastix_win_enter();
        if (is_write && n > 0) {
            iov_copy(iov, a[2], done, fastix_iowin(), n, 1);
        }
        uint64_t m[5] = { a[0], (uint64_t)(uintptr_t)fastix_iowin(), n, timed, tid };
        r = fastix_tty(base, 5, m, more);
        if (!is_write && r > 0) {
            iov_copy(iov, a[2], done, fastix_iowin(), (uint64_t)r, 0);
        }
        fastix_win_leave();
        if (r == -FASTIX_EAGAIN &&
            (more[0] == FASTIX_TTY_RETRY || more[0] == FASTIX_TTY_RETRY_TIMED)) {
            timed = more[0] == FASTIX_TTY_RETRY_TIMED ? 1u : 0u;
            continue;
        }
        if (r == -FASTIX_ESTALEFD && done == 0) {
            *stale_owner = (uint32_t)more[0];
            return r;
        }
        if (r <= 0) {
            break;
        }
        done += (uint64_t)r;
        timed = 0;
        if (!is_write || (uint64_t)r < n || done >= total) {
            break;
        }
    }
    return r < 0 && done == 0 ? r : (int64_t)done;
}

static int64_t vfs_vec_rw(uint32_t base, int is_write, const uint64_t a[6], const struct iov *iov,
                          uint64_t total, uint32_t *owner_out)
{
    uint64_t n, done = 0;
    int64_t r = 0;
    *owner_out = 0;
    fastix_win_enter();
    do {
        n = total - done < FASTIX_IOWIN_STRIDE ? total - done : FASTIX_IOWIN_STRIDE;
        if (is_write) {
            iov_copy(iov, a[2], done, fastix_iowin(), n, 1);
        }
        r = window_rw(base, a[0], n, a[3] + done, owner_out);
        if (r <= 0) {
            break;
        }
        if (!is_write) {
            iov_copy(iov, a[2], done, fastix_iowin(), (uint64_t)r, 0);
        }
        done += (uint64_t)r;
    } while (is_write && (uint64_t)r == n && done < total); /* a read or short write stops */
    fastix_win_leave();
    return r < 0 && done == 0 ? r : (int64_t)done;
}

/*
 * readv/writev/preadv/pwritev. Cached procd/ttyd FDs skip vfsd directly;
 * any stale hint self-heals on -FASTIX_ESTALEFD.
 */
static int64_t vec_rw(uint32_t nr, const uint64_t a[6])
{
    const struct iov *iov = (const struct iov *)(uintptr_t)a[1];
    int is_write = nr == FASTIX_SYS_writev || nr == FASTIX_SYS_pwritev;
    int at_off = nr == FASTIX_SYS_preadv || nr == FASTIX_SYS_pwritev;
    uint32_t base = is_write ? (at_off ? FASTIX_SYS_pwrite64 : FASTIX_SYS_write)
                             : (at_off ? FASTIX_SYS_pread64 : FASTIX_SYS_read);
    uint64_t total;
    int64_t r = iov_total(iov, a[2], &total);
    if (r < 0) {
        return r;
    }
    int32_t fd = (int32_t)a[0];
    uint32_t owner = at_off ? FASTIX_OWNER_VFSD : fdcache_get(fd);
    for (unsigned tries = 0; tries < 8u; tries++) {
        uint32_t next_owner = FASTIX_OWNER_NONE;
        if (!at_off && owner == FASTIX_OWNER_PROCD) {
            r = procd_vec_rw(base, a[0], iov, a[2], total, &next_owner);
        } else if (!at_off && owner == FASTIX_OWNER_TTYD) {
            r = tty_vec_rw(base, is_write, a, iov, total, &next_owner);
        } else if (!at_off && owner == FASTIX_OWNER_NETD) {
            r = sys_net_vec_rw(base, is_write, a, &next_owner);
        } else {
            r = vfs_vec_rw(base, is_write, a, iov, total, &next_owner);
            if (next_owner == 0 && r >= 0) {
                fdcache_set(fd, FASTIX_OWNER_VFSD);
            }
        }
        if (next_owner == 0) {
            return r;
        }
        fdcache_set(fd, next_owner);
        if (at_off) {
            return -FASTIX_ESPIPE;
        }
        owner = next_owner;
    }
    return -FASTIX_EBADF;
}

int64_t sys_fd_rw(uint32_t nr, int32_t fd, void *buf, uint64_t len)
{
    uint32_t owner = fdcache_get(fd);
    for (unsigned tries = 0; tries < 8u; tries++) {
        uint32_t next_owner = FASTIX_OWNER_NONE;
        int64_t r;
        if (owner == FASTIX_OWNER_PROCD) {
            uint64_t a[3] = { (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)buf, len };
            uint64_t more[FASTIX_CALL_MORE];
            r = fastix_call(nr, 3, a, more);
            if (r == -FASTIX_ESTALEFD) {
                next_owner = (uint32_t)more[0];
            }
        } else if (owner == FASTIX_OWNER_TTYD) {
            r = fastix_tty_rw(nr, fd, buf, len, &next_owner);
        } else if (owner == FASTIX_OWNER_NETD) {
            r = fastix_net_rw(nr, fd, buf, len, &next_owner);
        } else {
            r = fastix_fd_try_rw(nr, fd, buf, len, &next_owner);
            if (next_owner == 0 && r >= 0) {
                fdcache_set(fd, FASTIX_OWNER_VFSD);
            }
        }
        if (next_owner == 0) {
            return r;
        }
        owner = next_owner;
        fdcache_set(fd, owner);
    }
    return -FASTIX_EBADF;
}

static int64_t sys_fcntl_lock(const uint64_t a[6])
{
    if (a[2] == 0) {
        return -FASTIX_EFAULT;
    }
    fastix_win_enter();
    struct fastix_flock *w = (struct fastix_flock *)fastix_iowin();
    __builtin_memcpy(w, (const void *)(uintptr_t)a[2], sizeof(*w));
    uint64_t m[3] = { a[0], a[1], (uint64_t)(uintptr_t)w };
    int64_t r = fastix_vfs(FASTIX_SYS_fcntl, 3, m, NULL);
    if (r == 0 && a[1] == FASTIX_F_GETLK) {
        __builtin_memcpy((void *)(uintptr_t)a[2], w, sizeof(*w));
    }
    fastix_win_leave();
    return r;
}

static size_t ioctl_arg_info(uint64_t req, bool *copy_in, bool *copy_out_arg)
{
    *copy_in = false;
    *copy_out_arg = false;
    switch (req) {
    case FASTIX_TCGETS:
        *copy_out_arg = true;
        return sizeof(struct fastix_termios);
    case FASTIX_TCSETS:
    case FASTIX_TCSETSW:
    case FASTIX_TCSETSF:
        *copy_in = true;
        return sizeof(struct fastix_termios);
    case FASTIX_TIOCGWINSZ:
        *copy_out_arg = true;
        return sizeof(struct fastix_winsize);
    case FASTIX_TIOCSWINSZ:
        *copy_in = true;
        return sizeof(struct fastix_winsize);
    case FASTIX_FIONBIO:
    case FASTIX_TIOCSPGRP:
    case FASTIX_TIOCSPTLCK:
        *copy_in = true;
        return sizeof(int32_t);
    case FASTIX_FIONREAD:
    case FASTIX_TIOCOUTQ:
    case FASTIX_TIOCGPGRP:
    case FASTIX_TIOCGSID:
    case FASTIX_TIOCGPTN:
    case FASTIX_TIOCGPTLCK:
        *copy_out_arg = true;
        return sizeof(int32_t);
    default:
        return 0;
    }
}

static int64_t sys_ioctl(const uint64_t a[6])
{
    uint64_t req = (uint32_t)a[1];
    bool c_in = false, c_out = false;
    size_t sz = ioctl_arg_info(req, &c_in, &c_out);
    if (sz != 0 && a[2] == 0) {
        return -FASTIX_EFAULT;
    }
    bool vfs_only = (req == FASTIX_FIOCLEX || req == FASTIX_FIONCLEX || req == FASTIX_FIONBIO);
    int32_t fd = (int32_t)a[0];
    uint32_t owner = vfs_only ? FASTIX_OWNER_VFSD : fdcache_get(fd);
    for (unsigned tries = 0; tries < 4u; tries++) {
        uint64_t more[FASTIX_CALL_MORE];
        fastix_win_enter();
        void *w = fastix_iowin();
        if (sz != 0 && c_in) {
            __builtin_memcpy(w, (const void *)(uintptr_t)a[2], sz);
        }
        uint64_t m[3] = { a[0], req, sz != 0 ? (uint64_t)(uintptr_t)w : a[2] };
        int64_t r = owner == FASTIX_OWNER_TTYD
                        ? fastix_tty(FASTIX_SYS_ioctl, 3, m, more)
                        : (owner == FASTIX_OWNER_NETD ? fastix_net(FASTIX_SYS_ioctl, 3, m, more)
                                                      : fastix_vfs(FASTIX_SYS_ioctl, 3, m, more));
        if (r == 0 && sz != 0 && c_out) {
            __builtin_memcpy((void *)(uintptr_t)a[2], w, sz);
        }
        fastix_win_leave();
        if (r != -FASTIX_ESTALEFD || vfs_only) {
            return r;
        }
        owner = (uint32_t)more[0];
        fdcache_set(fd, owner);
        if (owner == FASTIX_OWNER_PROCD) {
            return -FASTIX_ENOTTY;
        }
    }
    return -FASTIX_ENOTTY;
}

static int64_t sys_getrandom(const uint64_t a[6])
{
    uint8_t *dst = (uint8_t *)(uintptr_t)a[0];
    uint64_t len = a[1], flags = a[2];
    if (len != 0 && dst == NULL) {
        return -FASTIX_EFAULT;
    }
    if (len == 0) {
        uint64_t m[3] = { 0, 0, flags };
        return fastix_vfs(FASTIX_SYS_getrandom, 3, m, NULL);
    }
    uint64_t done = 0;
    int64_t r = 0;
    fastix_win_enter();
    while (done < len) {
        uint64_t n = len - done < FASTIX_IOWIN_STRIDE ? len - done : FASTIX_IOWIN_STRIDE;
        uint64_t m[3] = { (uint64_t)(uintptr_t)fastix_iowin(), n, flags };
        r = fastix_vfs(FASTIX_SYS_getrandom, 3, m, NULL);
        if (r <= 0) {
            break;
        }
        __builtin_memcpy(dst + done, fastix_iowin(), (size_t)r);
        done += (uint64_t)r;
        if ((uint64_t)r < n) {
            break;
        }
    }
    fastix_win_leave();
    return r < 0 && done == 0 ? r : (int64_t)done;
}

static void fdcache_note_vfs(uint32_t nr, const uint64_t a[6], int64_t r)
{
    if (r < 0) {
        return;
    }
    if (nr == FASTIX_SYS_openat) {
        fdcache_set((int32_t)r, FASTIX_OWNER_VFSD);
    } else if (nr == FASTIX_SYS_dup || nr == FASTIX_SYS_dup3) {
        fdcache_set((int32_t)r, fdcache_get((int32_t)a[0]));
    } else if (nr == FASTIX_SYS_fcntl &&
               (a[1] == FASTIX_F_DUPFD || a[1] == FASTIX_F_DUPFD_CLOEXEC)) {
        fdcache_set((int32_t)r, fdcache_get((int32_t)a[0]));
    }
}

int64_t sys_vfs_call(uint32_t nr, const uint64_t a[6])
{
    switch (nr) {
    case FASTIX_SYS_read:
    case FASTIX_SYS_write:
        return sys_fd_rw(nr, (int32_t)a[0], (void *)(uintptr_t)a[1], a[2]);
    case FASTIX_SYS_readv:
    case FASTIX_SYS_writev:
    case FASTIX_SYS_preadv:
    case FASTIX_SYS_pwritev:
        return vec_rw(nr, a);
    case FASTIX_SYS_fcntl:
        if (a[1] == FASTIX_F_GETLK || a[1] == FASTIX_F_SETLK || a[1] == FASTIX_F_SETLKW) {
            return sys_fcntl_lock(a);
        }
        break;
    case FASTIX_SYS_ioctl:
        return sys_ioctl(a);
    case FASTIX_SYS_getrandom:
        return sys_getrandom(a);
    case FASTIX_SYS_close:
        fdcache_clear((int32_t)a[0]);
        break;
    default:
        break;
    }
    struct marshal ms;
    uint64_t more[FASTIX_CALL_MORE];
    fastix_win_enter();
    int64_t r = marshal_args(&ms, nr, a);
    if (r == 0) {
        r = fastix_vfs(nr, 6, ms.m, more);
        copy_out(&ms, r);
    }
    fastix_win_leave();
    if (r == -FASTIX_ESTALEFD && more[0] == FASTIX_OWNER_PROCD) {
        return fastix_call(nr, 6, a, NULL);
    }
    if (nr == FASTIX_SYS_openat && r == -FASTIX_ESTALEFD && more[0] == FASTIX_OWNER_TTYD) {
        uint64_t ta[2] = { more[1], a[2] };
        r = fastix_tty(FASTIX_TTY_OPEN, 2, ta, NULL);
        if (r >= 0) {
            fdcache_set((int32_t)r, FASTIX_OWNER_TTYD);
        }
        return r;
    }
    fdcache_note_vfs(nr, a, r);
    return r;
}
