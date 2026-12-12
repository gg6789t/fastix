/*
 * syscall.c - libfastix_sys's system call router (AGENTS.md 7.2, docs/adr/0008).
 * Tier 0: ids and clocks from the read-only procinfo and VDSO pages (no IPC).
 * File calls go to vfsd (vfs_call.c); process, memory, signal and time calls go to procd.
 */
#include <stdbool.h>
#include <stdint.h>

#include <arch/sel4_sysno.h>
#include <fastix/abi.h>
#include <fastix/errno.h>
#include <fastix/time_abi.h>
#include <fastix_sys/sys.h>
#include <fastix_sys/syscall.h>

#include "sys_internal.h"

/* Used by fastix_sigreturn_raw in arch/aarch64/fastix_sys_leaf.S. */
const uint64_t fastix_vdso_sigreturn_pc = FASTIX_VDSO_CODE_ADDR + FASTIX_VDSO_SIGRETURN_OFF;
_Static_assert(ARCH_SEL4_SYS_CALL == (int)seL4_SysCall, "ARCH_SEL4_SYS_CALL mismatch");

#define NS_PER_SEC 1000000000ULL

/* A consistent copy of the procinfo page (procd updates it under a sequence counter). */
static struct fastix_procinfo procinfo_snapshot(void)
{
    struct fastix_procinfo *pi = (struct fastix_procinfo *)FASTIX_PROCINFO_ADDR;
    struct fastix_procinfo copy;
    for (;;) {
        uint32_t seq = atomic_load_explicit(&pi->seq, memory_order_acquire);
        if (seq & 1u) {
            continue;
        }
        copy.pid = pi->pid;
        copy.ppid = pi->ppid;
        copy.uid = pi->uid;
        copy.euid = pi->euid;
        copy.gid = pi->gid;
        copy.egid = pi->egid;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&pi->seq, memory_order_relaxed) == seq) {
            return copy;
        }
    }
}

static int64_t local_id(uint32_t nr)
{
    struct fastix_procinfo pi = procinfo_snapshot();
    switch (nr) {
    case FASTIX_SYS_getpid:
        return pi.pid;
    case FASTIX_SYS_getppid:
        return pi.ppid;
    case FASTIX_SYS_getuid:
        return pi.uid;
    case FASTIX_SYS_geteuid:
        return pi.euid;
    case FASTIX_SYS_getgid:
        return pi.gid;
    default:
        return pi.egid;
    }
}

/* clock_gettime(clock, ts): VDSO clocks stay zero-IPC; CPU-time clocks query procd. */
static int64_t local_clock_gettime(uint64_t clock, uint64_t ts_addr)
{
    uint64_t ns;
    switch (clock) {
    case FASTIX_CLOCK_REALTIME:
    case FASTIX_CLOCK_REALTIME_COARSE:
        ns = fastix_clock_realtime_ns();
        break;
    case FASTIX_CLOCK_MONOTONIC:
    case FASTIX_CLOCK_BOOTTIME:
    case FASTIX_CLOCK_MONOTONIC_RAW:
    case FASTIX_CLOCK_MONOTONIC_COARSE:
        ns = fastix_clock_mono_ns();
        break;
    case FASTIX_CLOCK_PROCESS_CPUTIME_ID:
    case FASTIX_CLOCK_THREAD_CPUTIME_ID: {
        uint64_t more[FASTIX_CALL_MORE];
        int64_t r = fastix_call(FASTIX_SYS_clock_gettime, 1, &clock, more);
        if (r < 0) {
            return r;
        }
        ns = more[0];
        break;
    }
    default:
        return -FASTIX_EINVAL;
    }
    if (ts_addr == 0) {
        return -FASTIX_EFAULT;
    }
    struct fastix_timespec *ts = (struct fastix_timespec *)(uintptr_t)ts_addr;
    ts->tv_sec = (int64_t)(ns / NS_PER_SEC);
    ts->tv_nsec = (int64_t)(ns % NS_PER_SEC);
    return 0;
}

static bool is_local_id(uint32_t nr)
{
    return nr == FASTIX_SYS_getpid || nr == FASTIX_SYS_getppid || nr == FASTIX_SYS_getuid ||
           nr == FASTIX_SYS_geteuid || nr == FASTIX_SYS_getgid || nr == FASTIX_SYS_getegid;
}

static bool is_vfs_nr(uint32_t nr)
{
    return (nr >= FASTIX_SYSGRP_FS && nr < FASTIX_SYSGRP_NET) || nr == FASTIX_SYS_getrandom;
}

static bool is_net_nr(uint32_t nr)
{
    return nr >= FASTIX_SYS_socket && nr <= FASTIX_SYS_shutdown;
}

static bool is_poll_nr(uint32_t nr)
{
    return nr >= FASTIX_SYS_ppoll && nr <= FASTIX_SYS_epoll_pwait;
}

int64_t fastix_syscall(uint32_t nr, const uint64_t a[6])
{
    if (is_local_id(nr)) {
        return local_id(nr);
    }
    if (nr == FASTIX_SYS_clock_gettime) {
        return local_clock_gettime(a[0], a[1]);
    }
    if (is_vfs_nr(nr)) {
        return sys_vfs_call(nr, a);
    }
    if (is_net_nr(nr)) {
        return sys_net_call(nr, a);
    }
    if (is_poll_nr(nr)) {
        return sys_poll_call(nr, a);
    }
    if ((nr >= FASTIX_SYSGRP_NET && nr < FASTIX_SYSGRP_SYS) || nr >= FASTIX_SYSGRP_END) {
        return -FASTIX_ENOSYS;
    }
    int64_t r = fastix_call(nr, 6, a, NULL);
    if (nr == FASTIX_SYS_pipe2 && r == 0 && a[0] != 0) {
        const int32_t *fds = (const int32_t *)(uintptr_t)a[0];
        fdcache_set(fds[0], FASTIX_OWNER_PROCD);
        fdcache_set(fds[1], FASTIX_OWNER_PROCD);
    } else if ((nr == FASTIX_SYS_eventfd2 || nr == FASTIX_SYS_timerfd_create ||
                nr == FASTIX_SYS_signalfd4) &&
               r >= 0) {
        fdcache_set((int32_t)r, FASTIX_OWNER_PROCD);
    }
    return r;
}

int64_t fastix_cp_stale_fd(uint32_t nr, int32_t fd, void *buf, uint64_t len, uint32_t new_owner)
{
    fdcache_set(fd, new_owner);
    return sys_fd_rw(nr, fd, buf, len);
}

int64_t fastix_thread_create(uint64_t entry, uint64_t stack, uint64_t arg, uint64_t tls,
                             uint64_t ctid, uint32_t flags, uint64_t ptid)
{
    uint64_t a[7] = { entry, stack, arg, tls, ctid, flags, ptid };
    return fastix_call(FASTIX_SYS_thread_create, 7, a, NULL);
}

static int cp_prep_rw(uint32_t nr, const uint64_t a[6], struct fastix_cp_plan *plan,
                      int64_t *done_res)
{
    int32_t fd = (int32_t)a[0];
    uint32_t owner = fdcache_get(fd);
    if (owner == FASTIX_OWNER_TTYD || owner == FASTIX_OWNER_NETD) {
        *done_res = sys_fd_rw(nr, fd, (void *)(uintptr_t)a[1], a[2]);
        return 0;
    }
    if (owner != FASTIX_OWNER_PROCD) {
        uint32_t real_owner = 0;
        int64_t r = fastix_fd_try_rw(nr, fd, (void *)(uintptr_t)a[1], a[2], &real_owner);
        if (real_owner == FASTIX_OWNER_TTYD || real_owner == FASTIX_OWNER_NETD) {
            fdcache_set(fd, real_owner);
            *done_res = sys_fd_rw(nr, fd, (void *)(uintptr_t)a[1], a[2]);
            return 0;
        }
        if (real_owner != FASTIX_OWNER_PROCD) {
            if (r >= 0) {
                fdcache_set(fd, FASTIX_OWNER_VFSD);
            }
            *done_res = r;
            return 0;
        }
        fdcache_set(fd, FASTIX_OWNER_PROCD);
    }
    plan->ep = fastix_procd_ep();
    plan->msginfo = seL4_MessageInfo_new(nr, 0, 0, 3).words[0];
    plan->mr[0] = a[0];
    plan->mr[1] = a[1];
    plan->mr[2] = a[2];
    plan->mr[3] = nr; /* carried to .Lstale_fd in syscall_cp.s; procd ignores mr[3] (len=3) */
    return 1;
}

int fastix_syscall_cp_prep(uint32_t nr, const uint64_t a[6], struct fastix_cp_plan *plan,
                           int64_t *done_res)
{
    if (is_local_id(nr) || nr == FASTIX_SYS_clock_gettime ||
        (nr >= FASTIX_SYSGRP_NET && nr < FASTIX_SYSGRP_SYS) || nr >= FASTIX_SYSGRP_END) {
        *done_res = fastix_syscall(nr, a);
        return 0;
    }
    if (nr == FASTIX_SYS_read || nr == FASTIX_SYS_write) {
        return cp_prep_rw(nr, a, plan, done_res);
    }
    if (is_vfs_nr(nr)) {
        *done_res = sys_vfs_call(nr, a);
        return 0;
    }
    seL4_IPCBuffer *buf = fastix_ipcbuf();
    buf->msg[4] = a[4];
    buf->msg[5] = a[5];
    plan->ep = fastix_procd_ep();
    plan->msginfo = seL4_MessageInfo_new(nr, 0, 0, 6).words[0];
    plan->mr[0] = a[0];
    plan->mr[1] = a[1];
    plan->mr[2] = a[2];
    plan->mr[3] = a[3];
    return 1;
}
