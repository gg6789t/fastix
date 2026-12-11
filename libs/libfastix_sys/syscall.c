/*
 * syscall.c - libfastix_sys's system call router (AGENTS.md 7.2, docs/adr/0008).
 * Tier 0: ids and clocks from the read-only procinfo and VDSO pages (no IPC).
 * File calls go to vfsd (vfs_call.c); process, memory, signal and time calls go to procd.
 */
#include <stdbool.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/errno.h>
#include <fastix/time_abi.h>
#include <fastix_sys/sys.h>
#include <fastix_sys/syscall.h>

#include "sys_internal.h"

/* Linux clock ids served from the VDSO page besides REALTIME, MONOTONIC and BOOTTIME. */
enum { CLOCK_MONOTONIC_RAW = 4, CLOCK_REALTIME_COARSE = 5, CLOCK_MONOTONIC_COARSE = 6 };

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

/* clock_gettime(clock, ts) for the clocks the VDSO page can answer; others are -EINVAL. */
static int64_t local_clock_gettime(uint64_t clock, uint64_t ts_addr)
{
    uint64_t ns;
    switch (clock) {
    case FASTIX_CLOCK_REALTIME:
    case CLOCK_REALTIME_COARSE:
        ns = fastix_clock_realtime_ns();
        break;
    case FASTIX_CLOCK_MONOTONIC:
    case FASTIX_CLOCK_BOOTTIME:
    case CLOCK_MONOTONIC_RAW:
    case CLOCK_MONOTONIC_COARSE:
        ns = fastix_clock_mono_ns();
        break;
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

int64_t fastix_syscall(uint32_t nr, const uint64_t a[6])
{
    if (is_local_id(nr)) {
        return local_id(nr);
    }
    if (nr == FASTIX_SYS_clock_gettime) {
        return local_clock_gettime(a[0], a[1]);
    }
    if (nr >= FASTIX_SYSGRP_FS && nr < FASTIX_SYSGRP_NET) {
        return sys_vfs_call(nr, a);
    }
    if ((nr >= FASTIX_SYSGRP_NET && nr < FASTIX_SYSGRP_SYS) || nr >= FASTIX_SYSGRP_END) {
        return -FASTIX_ENOSYS; /* sockets come with netd (Phase 7) */
    }
    return fastix_call(nr, 6, a, NULL);
}
