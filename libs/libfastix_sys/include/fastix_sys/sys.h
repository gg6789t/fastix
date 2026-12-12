/*
 * fastix_sys/sys.h - lowest-level user-side calls into Fastix (AGENTS.md 7.2).
 * IPC syscalls to procd, plus zero-IPC reads of the VDSO clock and the
 * per-process info page. musl will be built on top of this in Phase 5.
 */
#ifndef FASTIX_SYS_SYS_H
#define FASTIX_SYS_SYS_H

#include <stdatomic.h>
#include <stdint.h>

#include <arch/counter.h>
#include <arch/regs.h>
#include <fastix/abi.h>
#include <fastix/cspace.h>
#include <fastix/errno.h>
#include <fastix/net_proto.h>
#include <fastix/vdso.h>
#include <fastix/signal_abi.h>
#include <fastix/tty_proto.h>
#include <fastix/vfs_proto.h>
#include <fastix/vspace.h>
#include <sel4/sel4.h>

/* Per-thread slot index stored by procd in TPIDRRO_EL0 (0 = main thread). */
static inline uint32_t fastix_tid_slot(void)
{
    return (uint32_t)arch_read_tpidrro();
}

static inline seL4_IPCBuffer *fastix_ipcbuf(void)
{
    uint64_t addr = FASTIX_IPCBUF_BASE + (uint64_t)fastix_tid_slot() * FASTIX_IPCBUF_STRIDE;
    return (seL4_IPCBuffer *)(uintptr_t)addr;
}

static inline seL4_CPtr fastix_procd_ep(void)
{
    return (seL4_CPtr)fastix_cptr_thread_ep(fastix_tid_slot());
}

/* Kept for single-threaded callers that also call libsel4 helpers directly. */
static inline void fastix_sys_init(void)
{
    seL4_SetIPCBuffer(fastix_ipcbuf());
}

#define FASTIX_CALL_MORE 6 /* extra reply words fastix_call can return */

/*
 * Thread-safe call to procd with up to 6 arguments. Uses this thread's own
 * procd endpoint and IPC buffer (from TPIDRRO_EL0), never the global libsel4
 * IPC buffer pointer. Returns MR0 (>= 0 success, -errno failure).
 */
static inline int64_t fastix_call_ep(seL4_CPtr ep, uint64_t nr, unsigned nargs,
                                     const uint64_t *args, uint64_t more[FASTIX_CALL_MORE])
{
    seL4_IPCBuffer *buf = fastix_ipcbuf();
    seL4_Word mr0 = nargs > 0 ? args[0] : 0;
    seL4_Word mr1 = nargs > 1 ? args[1] : 0;
    seL4_Word mr2 = nargs > 2 ? args[2] : 0;
    seL4_Word mr3 = nargs > 3 ? args[3] : 0;
    for (unsigned i = 4; i < nargs; i++) {
        buf->msg[i] = args[i];
    }

    seL4_Word badge = 0;
    seL4_MessageInfo_t out_info = { { 0 } };
    arm_sys_send_recv(seL4_SysCall, ep, &badge, seL4_MessageInfo_new(nr, 0, 0, nargs).words[0],
                      &out_info.words[0], &mr0, &mr1, &mr2, &mr3, 0);

    seL4_Word n = seL4_MessageInfo_get_length(out_info);
    if (more != NULL) {
        seL4_Word reg[4] = { mr0, mr1, mr2, mr3 };
        for (unsigned i = 0; i < FASTIX_CALL_MORE; i++) {
            unsigned idx = i + 1;
            if (idx >= n) {
                more[i] = 0;
            } else if (idx < 4) {
                more[i] = reg[idx];
            } else {
                more[i] = buf->msg[idx];
            }
        }
    }
    return (int64_t)mr0;
}

static inline int64_t fastix_call(uint64_t nr, unsigned nargs, const uint64_t *args,
                                  uint64_t more[FASTIX_CALL_MORE])
{
    int64_t r;
    do { /* -EPAGEIN: procd paged in a file-backed buffer page and nothing happened yet */
        r = fastix_call_ep(fastix_procd_ep(), nr, nargs, args, more);
    } while (r == -FASTIX_EPAGEIN);
    return r;
}

static inline int64_t fastix_sys0(uint64_t nr)
{
    return fastix_call(nr, 0, NULL, NULL);
}

static inline int64_t fastix_sys1(uint64_t nr, uint64_t a0)
{
    uint64_t a[1] = { a0 };
    return fastix_call(nr, 1, a, NULL);
}

static inline int64_t fastix_sys2(uint64_t nr, uint64_t a0, uint64_t a1)
{
    uint64_t a[2] = { a0, a1 };
    return fastix_call(nr, 2, a, NULL);
}

static inline int64_t fastix_sys3(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2)
{
    uint64_t a[3] = { a0, a1, a2 };
    return fastix_call(nr, 3, a, NULL);
}

static inline int64_t fastix_sys4(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
    uint64_t a[4] = { a0, a1, a2, a3 };
    return fastix_call(nr, 4, a, NULL);
}

static inline int64_t fastix_sys5(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                  uint64_t a4)
{
    uint64_t a[5] = { a0, a1, a2, a3, a4 };
    return fastix_call(nr, 5, a, NULL);
}

static inline int64_t fastix_sys6(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                  uint64_t a4, uint64_t a5)
{
    uint64_t a[6] = { a0, a1, a2, a3, a4, a5 };
    return fastix_call(nr, 6, a, NULL);
}

/* CLOCK_MONOTONIC in nanoseconds, read from the VDSO page with no IPC. */
static inline uint64_t fastix_clock_mono_ns(void)
{
    /* Non-const pointer: C11 atomic loads need one, even though the page is read-only. */
    struct fastix_vdso_data *d = (struct fastix_vdso_data *)FASTIX_VDSO_ADDR;

    for (;;) {
        uint32_t seq = atomic_load_explicit(&d->seq, memory_order_acquire);
        if (seq & 1) {
            continue; /* procd is updating the page */
        }
        uint64_t ns = fastix_vdso_mono_ns(d, arch_read_counter());
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&d->seq, memory_order_relaxed) == seq) {
            return ns;
        }
    }
}

/* CLOCK_REALTIME in nanoseconds, read from the VDSO page with no IPC. */
static inline uint64_t fastix_clock_realtime_ns(void)
{
    struct fastix_vdso_data *d = (struct fastix_vdso_data *)FASTIX_VDSO_ADDR;

    for (;;) {
        uint32_t seq = atomic_load_explicit(&d->seq, memory_order_acquire);
        if (seq & 1) {
            continue;
        }
        uint64_t ns = fastix_vdso_mono_ns(d, arch_read_counter()) + d->realtime_offset_ns;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&d->seq, memory_order_relaxed) == seq) {
            return ns;
        }
    }
}

/* This process's info page (pid, ppid, credentials), read with no IPC. */
static inline const struct fastix_procinfo *fastix_procinfo(void)
{
    return (const struct fastix_procinfo *)FASTIX_PROCINFO_ADDR;
}

/* ---- vfsd (docs/adr/0003-vfsd-core.md) ---- */

/* This thread's I/O window: pointers passed to vfsd must point into it. */
static inline void *fastix_iowin(void)
{
    return (void *)(uintptr_t)(FASTIX_IOWIN_BASE +
                               (uint64_t)fastix_tid_slot() * FASTIX_IOWIN_STRIDE);
}

static inline int64_t fastix_vfs(uint64_t nr, unsigned nargs, const uint64_t *args,
                                 uint64_t more[FASTIX_CALL_MORE])
{
    return fastix_call_ep(fastix_cptr_l1(FASTIX_CAP_VFSD_EP), nr, nargs, args, more);
}

static inline int64_t fastix_tty(uint64_t nr, unsigned nargs, const uint64_t *args,
                                 uint64_t more[FASTIX_CALL_MORE])
{
    return fastix_call_ep(fastix_cptr_l1(FASTIX_CAP_TTYD_EP), nr, nargs, args, more);
}

static inline int64_t fastix_net(uint64_t nr, unsigned nargs, const uint64_t *args,
                                 uint64_t more[FASTIX_CALL_MORE])
{
    return fastix_call_ep(fastix_cptr_l1(FASTIX_CAP_NETD_EP), nr, nargs, args, more);
}

static inline int64_t fastix_vfs1(uint64_t nr, uint64_t a0)
{
    uint64_t a[1] = { a0 };
    return fastix_vfs(nr, 1, a, NULL);
}

static inline int64_t fastix_vfs2(uint64_t nr, uint64_t a0, uint64_t a1)
{
    uint64_t a[2] = { a0, a1 };
    return fastix_vfs(nr, 2, a, NULL);
}

static inline int64_t fastix_vfs3(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2)
{
    uint64_t a[3] = { a0, a1, a2 };
    return fastix_vfs(nr, 3, a, NULL);
}

static inline int64_t fastix_vfs4(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
    uint64_t a[4] = { a0, a1, a2, a3 };
    return fastix_vfs(nr, 4, a, NULL);
}

static inline int64_t fastix_vfs5(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                  uint64_t a4)
{
    uint64_t a[5] = { a0, a1, a2, a3, a4 };
    return fastix_vfs(nr, 5, a, NULL);
}

/* This thread's flags in its IPC buffer page (fastix/vspace.h). */
static inline volatile struct fastix_tflags *fastix_tflags(void)
{
    return (volatile struct fastix_tflags *)((uintptr_t)fastix_ipcbuf() + FASTIX_TFLAGS_OFF);
}

/*
 * Marks this thread's I/O window in use. Until fastix_win_leave(), procd starts no signal
 * handler on the thread, so a handler's own file calls cannot overwrite the window. Make no
 * procd call that can block in between (ppoll's rt_sigprocmask does not block).
 */
static inline void fastix_win_enter(void)
{
    fastix_tflags()->win_busy = 1;
    atomic_thread_fence(memory_order_seq_cst);
}

/* Ends a window section and asks procd for any signal it held back meanwhile. */
static inline void fastix_win_leave(void)
{
    volatile struct fastix_tflags *f = fastix_tflags();
    atomic_thread_fence(memory_order_seq_cst);
    f->win_busy = 0;
    atomic_thread_fence(memory_order_seq_cst);
    if (f->sig_deferred != 0) {
        f->sig_deferred = 0;
        /* A no-op call: procd runs pending handlers before it replies. */
        (void)fastix_sys3(FASTIX_SYS_rt_sigprocmask, FASTIX_SIG_BLOCK, 0, 0);
    }
}

/*
 * read(2)/write(2) at vfsd, copying through the I/O window (at most one window per call). Sets
 * *owner_out to the real owner when vfsd answers -FASTIX_ESTALEFD (procd or ttyd), else 0.
 */
static inline int64_t fastix_fd_try_rw(uint64_t nr, int32_t fd, void *buf, uint64_t len,
                                       uint32_t *owner_out)
{
    uint64_t more[FASTIX_CALL_MORE];
    uint64_t n = len < FASTIX_IOWIN_STRIDE ? len : FASTIX_IOWIN_STRIDE;
    void *win = fastix_iowin();
    fastix_win_enter();
    if (nr == FASTIX_SYS_write && n > 0) {
        __builtin_memcpy(win, buf, (size_t)n);
    }
    uint64_t a[3] = { (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)win, n };
    int64_t r = fastix_vfs(nr, 3, a, more);
    if (nr == FASTIX_SYS_read && r > 0) {
        __builtin_memcpy(buf, win, (size_t)r);
    }
    fastix_win_leave();
    *owner_out = r == -FASTIX_ESTALEFD ? (uint32_t)more[0] : 0u;
    return r;
}

/* read(2)/write(2) at ttyd through the I/O window, looping transparently on wake retries. */
static inline int64_t fastix_tty_rw(uint64_t nr, int32_t fd, void *buf, uint64_t len,
                                    uint32_t *stale_owner)
{
    uint64_t more[FASTIX_CALL_MORE];
    uint64_t n = len < FASTIX_IOWIN_STRIDE ? len : FASTIX_IOWIN_STRIDE;
    void *win = fastix_iowin();
    uint64_t timed = 0;
    uint64_t tid = (uint64_t)fastix_tid_slot() + 1u;
    for (;;) {
        fastix_win_enter();
        if (nr == FASTIX_SYS_write && n > 0) {
            __builtin_memcpy(win, buf, (size_t)n);
        }
        uint64_t a[5] = { (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)win, n, timed, tid };
        int64_t r = fastix_tty(nr, 5, a, more);
        if (nr == FASTIX_SYS_read && r > 0) {
            __builtin_memcpy(buf, win, (size_t)r);
        }
        fastix_win_leave();
        if (r == -FASTIX_EAGAIN &&
            (more[0] == FASTIX_TTY_RETRY || more[0] == FASTIX_TTY_RETRY_TIMED)) {
            timed = more[0] == FASTIX_TTY_RETRY_TIMED ? 1u : 0u;
            continue;
        }
        if (stale_owner != NULL) {
            *stale_owner = r == -FASTIX_ESTALEFD ? (uint32_t)more[0] : 0u;
        }
        return r;
    }
}

/* read(2)/write(2) at netd through the I/O window, looping transparently on wake retries. */
static inline int64_t fastix_net_rw(uint64_t nr, int32_t fd, void *buf, uint64_t len,
                                    uint32_t *stale_owner)
{
    uint64_t more[FASTIX_CALL_MORE];
    uint64_t n = len < FASTIX_IOWIN_STRIDE ? len : FASTIX_IOWIN_STRIDE;
    void *win = fastix_iowin();
    uint64_t tid = (uint64_t)fastix_tid_slot() + 1u;
    for (;;) {
        fastix_win_enter();
        if (nr == FASTIX_SYS_write && n > 0) {
            __builtin_memcpy(win, buf, (size_t)n);
        }
        uint64_t a[5] = { (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)win, n, 0, tid };
        int64_t r = fastix_net(nr, 5, a, more);
        if (nr == FASTIX_SYS_read && r > 0) {
            __builtin_memcpy(buf, win, (size_t)r);
        }
        fastix_win_leave();
        if (r == -FASTIX_EAGAIN && more[0] == FASTIX_NET_RETRY) {
            continue;
        }
        if (stale_owner != NULL) {
            *stale_owner = r == -FASTIX_ESTALEFD ? (uint32_t)more[0] : 0u;
        }
        return r;
    }
}

/*
 * read(2)/write(2) for standalone callers (vmtest): vfsd first, retrying on -ESTALEFD.
 * musl programs use libfastix_sys's cached sys_fd_rw/fastix_syscall_cp_prep to skip the detour.
 */
static inline int64_t fastix_fd_rw(uint64_t nr, int32_t fd, void *buf, uint64_t len)
{
    uint32_t owner = 0;
    int64_t r = fastix_fd_try_rw(nr, fd, buf, len, &owner);
    if (owner == FASTIX_OWNER_PROCD) {
        return fastix_sys3(nr, (uint64_t)(int64_t)fd, (uint64_t)(uintptr_t)buf, len);
    }
    if (owner == FASTIX_OWNER_TTYD) {
        return fastix_tty_rw(nr, fd, buf, len, NULL);
    }
    if (owner == FASTIX_OWNER_NETD) {
        return fastix_net_rw(nr, fd, buf, len, NULL);
    }
    return r;
}

static inline int64_t fastix_fd_read(int32_t fd, void *buf, uint64_t len)
{
    return fastix_fd_rw(FASTIX_SYS_read, fd, buf, len);
}

static inline int64_t fastix_fd_write(int32_t fd, const void *buf, uint64_t len)
{
    return fastix_fd_rw(FASTIX_SYS_write, fd, (void *)(uintptr_t)buf, len);
}

#endif /* FASTIX_SYS_SYS_H */
