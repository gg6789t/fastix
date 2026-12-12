/*
 * sys_misc.c - procd Phase 5D syscalls: uname, sethostname/setdomainname, prlimit64/getrlimit/
 * setrlimit, times, getrusage, clock_getres, sched_getaffinity/setaffinity, madvise, mremap.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <arch/counter.h>
#include <arch/qemu_exit.h>
#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix/errno.h>
#include <fastix/sys_abi.h>
#include <fastix/time_abi.h>
#include <libos/kprint.h>
#include <libos/mem.h>

#include "fdobj.h"
#include "kobj.h"
#include "proc.h"
#include "server_internal.h"
#include "sys_misc.h"
#include "vdso.h"
#include "vmspace.h"

static char sys_hostname[FASTIX_UTS_LEN] = "fastix";
static char sys_domainname[FASTIX_UTS_LEN] = "(none)";
static uint64_t total_ram_bytes;

void proc_set_total_ram(uint64_t bytes)
{
    total_ram_bytes = bytes;
}

uint64_t proc_total_ram(void)
{
    return total_ram_bytes;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    while (i + 1 < cap && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

void sys_misc_init_proc(struct proc *p, const struct proc *parent)
{
    p->start_ns = vdso_mono_ns();
    p->child_cpu_ns = 0;
    p->child_maxrss_kb = 0;
    if (parent != NULL) {
        memcpy(p->rlim, parent->rlim, sizeof(p->rlim));
        return;
    }
    for (unsigned i = 0; i < FASTIX_RLIM_NLIMITS; i++) {
        p->rlim[i] = (struct fastix_rlimit){ FASTIX_RLIM_INFINITY, FASTIX_RLIM_INFINITY };
    }
    p->rlim[FASTIX_RLIMIT_NOFILE] =
        (struct fastix_rlimit){ FASTIX_DEFAULT_NOFILE, FASTIX_DEFAULT_NOFILE };
    p->rlim[FASTIX_RLIMIT_STACK] =
        (struct fastix_rlimit){ FASTIX_DEFAULT_STACK_SIZE, FASTIX_RLIM_INFINITY };
    p->rlim[FASTIX_RLIMIT_NPROC] = (struct fastix_rlimit){ FASTIX_MAX_PROCS, FASTIX_MAX_PROCS };
    p->rlim[FASTIX_RLIMIT_SIGPENDING] =
        (struct fastix_rlimit){ FASTIX_SIGQUEUE_MAX, FASTIX_SIGQUEUE_MAX };
    p->rlim[FASTIX_RLIMIT_CORE] = (struct fastix_rlimit){ 0, FASTIX_RLIM_INFINITY };
}

void sys_misc_on_exit(struct proc *p)
{
    uint64_t now = vdso_mono_ns();
    p->exit_cpu_ns = now >= p->start_ns ? now - p->start_ns : 0;
    uint64_t pages = p->vs != NULL ? p->vs->pages.count : 0;
    p->exit_rss_kb = pages * (FASTIX_PAGE_SIZE / 1024u);
}

void sys_misc_on_reap(struct proc *parent, const struct proc *child)
{
    parent->child_cpu_ns += child->exit_cpu_ns + child->child_cpu_ns;
    if (child->exit_rss_kb > parent->child_maxrss_kb) {
        parent->child_maxrss_kb = child->exit_rss_kb;
    }
    if (child->child_maxrss_kb > parent->child_maxrss_kb) {
        parent->child_maxrss_kb = child->child_maxrss_kb;
    }
}

static int do_uname(struct proc *p, uint64_t buf_u)
{
    struct fastix_utsname u;
    memset(&u, 0, sizeof(u));
    copy_str(u.sysname, sizeof(u.sysname), "Fastix");
    copy_str(u.nodename, sizeof(u.nodename), sys_hostname);
    copy_str(u.release, sizeof(u.release), "0.1.0");
    copy_str(u.version, sizeof(u.version), "Fastix on seL4");
    copy_str(u.machine, sizeof(u.machine), "aarch64");
    copy_str(u.domainname, sizeof(u.domainname), sys_domainname);
    return vms_write_user(p->vs, buf_u, &u, sizeof(u));
}

static int do_setname(struct proc *p, char *dst, uint64_t src_u, uint64_t len)
{
    if (p->euid != 0) {
        return -FASTIX_EPERM;
    }
    if (len >= FASTIX_UTS_LEN) {
        return -FASTIX_EINVAL;
    }
    char tmp[FASTIX_UTS_LEN] = { 0 };
    if (len > 0) {
        int err = vms_read(p->vs, src_u, tmp, (size_t)len);
        if (err != 0) {
            return err;
        }
    }
    tmp[len] = '\0';
    memcpy(dst, tmp, sizeof(tmp));
    return 0;
}

static int do_prlimit64(struct proc *caller, uint32_t pid, uint64_t res, uint64_t new_u,
                        uint64_t old_u)
{
    if (res >= FASTIX_RLIM_NLIMITS) {
        return -FASTIX_EINVAL;
    }
    struct proc *target = pid == 0 ? caller : proc_get(pid);
    if (target == NULL || target->zombie) {
        return -FASTIX_ESRCH;
    }
    if (target != caller && caller->euid != 0 && caller->euid != target->uid &&
        caller->euid != target->euid) {
        return -FASTIX_EPERM;
    }
    struct fastix_rlimit cur = target->rlim[res];
    struct fastix_rlimit next = cur;
    if (new_u != 0) {
        int err = vms_read(caller->vs, new_u, &next, sizeof(next));
        if (err != 0) {
            return err;
        }
        if (next.rlim_cur > next.rlim_max) {
            return -FASTIX_EINVAL;
        }
        if (next.rlim_max > cur.rlim_max && caller->euid != 0) {
            return -FASTIX_EPERM;
        }
        if (res == FASTIX_RLIMIT_NOFILE && next.rlim_max > FASTIX_DEFAULT_NOFILE) {
            return -FASTIX_EPERM;
        }
    }
    if (old_u != 0) {
        int err = vms_write_user(caller->vs, old_u, &cur, sizeof(cur));
        if (err != 0) {
            return err;
        }
    }
    if (new_u != 0) {
        target->rlim[res] = next;
        if (res == FASTIX_RLIMIT_NOFILE) {
            proc_sync_info(target);
        }
    }
    return 0;
}

static int64_t do_times(struct proc *p, uint64_t buf_u)
{
    uint64_t now = vdso_mono_ns();
    uint64_t elapsed = now >= p->start_ns ? now - p->start_ns : 0;
    if (buf_u != 0) {
        struct fastix_tms t = {
            .tms_utime = (int64_t)((elapsed * FASTIX_CLK_TCK) / FASTIX_NSEC_PER_SEC),
            .tms_stime = 0,
            .tms_cutime = (int64_t)((p->child_cpu_ns * FASTIX_CLK_TCK) / FASTIX_NSEC_PER_SEC),
            .tms_cstime = 0,
        };
        int err = vms_write_user(p->vs, buf_u, &t, sizeof(t));
        if (err != 0) {
            return err;
        }
    }
    return (int64_t)((now * FASTIX_CLK_TCK) / FASTIX_NSEC_PER_SEC);
}

static int do_getrusage(struct proc *p, int32_t who, uint64_t buf_u)
{
    struct fastix_rusage ru;
    memset(&ru, 0, sizeof(ru));
    uint64_t ns = 0;
    if (who == FASTIX_RUSAGE_SELF || who == FASTIX_RUSAGE_THREAD) {
        uint64_t now = vdso_mono_ns();
        ns = now >= p->start_ns ? now - p->start_ns : 0;
        ru.ru_maxrss = (int64_t)(p->vs->pages.count * (FASTIX_PAGE_SIZE / 1024u));
    } else if (who == FASTIX_RUSAGE_CHILDREN) {
        ns = p->child_cpu_ns;
        ru.ru_maxrss = (int64_t)p->child_maxrss_kb;
    } else {
        return -FASTIX_EINVAL;
    }
    ru.ru_utime.tv_sec = (int64_t)(ns / FASTIX_NSEC_PER_SEC);
    ru.ru_utime.tv_usec = (int64_t)((ns % FASTIX_NSEC_PER_SEC) / 1000u);
    return vms_write_user(p->vs, buf_u, &ru, sizeof(ru));
}

static int do_clock_getres(struct proc *p, uint64_t clock, uint64_t res_u)
{
    struct fastix_timespec ts = { 0, 1 };
    switch (clock) {
    case FASTIX_CLOCK_REALTIME:
    case FASTIX_CLOCK_MONOTONIC:
    case FASTIX_CLOCK_BOOTTIME:
    case FASTIX_CLOCK_MONOTONIC_RAW:
    case FASTIX_CLOCK_PROCESS_CPUTIME_ID:
    case FASTIX_CLOCK_THREAD_CPUTIME_ID: {
        uint64_t hz = arch_counter_freq();
        uint64_t ns = hz > 0 ? FASTIX_NSEC_PER_SEC / hz : 1;
        ts.tv_nsec = (int64_t)(ns > 0 ? ns : 1);
        break;
    }
    case FASTIX_CLOCK_REALTIME_COARSE:
    case FASTIX_CLOCK_MONOTONIC_COARSE:
        ts.tv_nsec = 1000000; /* 1 ms */
        break;
    default:
        return -FASTIX_EINVAL;
    }
    return res_u != 0 ? vms_write_user(p->vs, res_u, &ts, sizeof(ts)) : 0;
}

static int do_sched_affinity(struct proc *caller, uint32_t pid, uint64_t size, uint64_t mask_u,
                             bool is_set)
{
    if (pid != 0 && proc_get(pid) == NULL && proc_find_thread_global(pid) == NULL) {
        return -FASTIX_ESRCH;
    }
    if (size < sizeof(uint64_t) || (size & (sizeof(uint64_t) - 1u)) != 0) {
        return -FASTIX_EINVAL;
    }
    if (!is_set) {
        uint64_t mask = 1ULL; /* single CPU online (CPU 0) */
        int err = vms_write_user(caller->vs, mask_u, &mask, sizeof(mask));
        return err != 0 ? err : (int)sizeof(mask);
    }
    uint64_t mask = 0;
    int err = vms_read(caller->vs, mask_u, &mask, sizeof(mask));
    if (err != 0) {
        return err;
    }
    return (mask & 1ULL) != 0 ? 0 : -FASTIX_EINVAL;
}

static int do_clock_gettime(struct call *c)
{
    uint64_t mono = vdso_mono_ns();
    switch (c->arg[0]) {
    case FASTIX_CLOCK_MONOTONIC:
    case FASTIX_CLOCK_BOOTTIME:
    case FASTIX_CLOCK_MONOTONIC_RAW:
    case FASTIX_CLOCK_MONOTONIC_COARSE:
        c->ret[1] = mono;
        break;
    case FASTIX_CLOCK_REALTIME:
    case FASTIX_CLOCK_REALTIME_COARSE:
        c->ret[1] = mono + vdso_realtime_offset_ns();
        break;
    case FASTIX_CLOCK_PROCESS_CPUTIME_ID:
    case FASTIX_CLOCK_THREAD_CPUTIME_ID:
        c->ret[1] = mono >= c->p->start_ns ? mono - c->p->start_ns : 0;
        break;
    default:
        return -FASTIX_EINVAL;
    }
    c->nret = 2;
    return 0;
}

static int64_t do_mremap(struct proc *p, const uint64_t a[6])
{
    uint64_t addr = 0;
    int err = vms_mremap(p->vs, a[0], a[1], a[2], (uint32_t)a[3], a[4], &addr);
    return err == 0 ? (int64_t)addr : err;
}

static int do_sysinfo(struct proc *p, uint64_t buf_u)
{
    struct fastix_sysinfo si;
    memset(&si, 0, sizeof(si));
    struct kobj_stats ks = kobj_stats();
    si.uptime = vdso_mono_ns() / FASTIX_NSEC_PER_SEC;
    si.totalram = total_ram_bytes;
    si.freeram = ks.free_bytes;
    si.procs = (uint16_t)proc_count();
    si.mem_unit = 1u;
    return vms_write_user(p->vs, buf_u, &si, sizeof(si));
}

static int do_getgroups(struct proc *p, int32_t size, uint64_t list_u)
{
    if (size < 0) {
        return -FASTIX_EINVAL;
    }
    if (size == 0) {
        return (int)p->ngroups;
    }
    if ((uint32_t)size < p->ngroups) {
        return -FASTIX_EINVAL;
    }
    if (p->ngroups > 0) {
        int err = vms_write_user(p->vs, list_u, p->groups, p->ngroups * sizeof(uint32_t));
        if (err != 0) {
            return err;
        }
    }
    return (int)p->ngroups;
}

static int do_setgroups(struct proc *p, uint64_t size, uint64_t list_u)
{
    if (p->euid != 0) {
        return -FASTIX_EPERM;
    }
    if (size > FASTIX_NGROUPS_MAX) {
        return -FASTIX_EINVAL;
    }
    uint32_t tmp[FASTIX_NGROUPS_MAX] = { 0 };
    if (size > 0) {
        int err = vms_read(p->vs, list_u, tmp, (size_t)size * sizeof(uint32_t));
        if (err != 0) {
            return err;
        }
    }
    p->ngroups = (uint32_t)size;
    memcpy(p->groups, tmp, sizeof(tmp));
    proc_sync_info(p);
    return 0;
}

static int do_reboot(const struct proc *p, uint64_t magic1, uint64_t magic2, uint64_t cmd)
{
    if (p->euid != 0) {
        return -FASTIX_EPERM;
    }
    if ((uint32_t)magic1 != FASTIX_REBOOT_MAGIC1 || (uint32_t)magic2 != FASTIX_REBOOT_MAGIC2) {
        return -FASTIX_EINVAL;
    }
    uint32_t c = (uint32_t)cmd;
    if (c != FASTIX_RB_POWER_OFF && c != FASTIX_RB_HALT_SYSTEM && c != FASTIX_RB_AUTOBOOT) {
        return -FASTIX_EINVAL;
    }
    kprint_str("procd: system shutdown (reboot cmd=");
    kprint_hex(c);
    kprint_str(")\n");
    arch_qemu_exit(0);
    return 0;
}

static int start_timerfd_create(struct call *c)
{
    return fdobj_sys_timerfd_create(c->t, (int)c->arg[0], (uint32_t)c->arg[1]);
}

static enum outcome do_signalfd4(struct call *c)
{
    struct reply_obj *rep = NULL;
    bool parked = false;
    if ((int32_t)c->arg[0] == -1) {
        int err = take_reply(&rep);
        if (err != 0) {
            c->ret[0] = (uint64_t)(int64_t)err;
            return OUT_REPLY;
        }
        c->t->park_reply = rep;
        c->t->park_kind = PARK_VFS;
    }
    int64_t r = fdobj_sys_signalfd4(c->t, (int32_t)c->arg[0], c->arg[1], c->arg[2],
                                    (uint32_t)c->arg[3], &parked);
    if (parked) {
        return OUT_PARKED;
    }
    if (rep != NULL) {
        c->t->park_reply = NULL;
        c->t->park_kind = PARK_NONE;
        untake_reply(rep);
    }
    c->ret[0] = (uint64_t)r;
    return OUT_REPLY;
}

bool sys_misc_dispatch(struct call *c, enum outcome *out)
{
    if (c->label == FASTIX_SYS_timerfd_create) {
        *out = park_for_vfs(c, start_timerfd_create);
        return true;
    }
    if (c->label == FASTIX_SYS_signalfd4) {
        *out = do_signalfd4(c);
        return true;
    }
    int64_t r;
    struct proc *p = c->p;
    const uint64_t *a = c->arg;
    /* clang-format off */
    switch (c->label) {
    case FASTIX_SYS_clock_gettime:     r = do_clock_gettime(c); break;
    case FASTIX_SYS_timerfd_settime:   r = fdobj_sys_timerfd_settime(p, (int32_t)a[0], (uint32_t)a[1], a[2], a[3]); break;
    case FASTIX_SYS_timerfd_gettime:   r = fdobj_sys_timerfd_gettime(p, (int32_t)a[0], a[1]); break;
    case FASTIX_SYS_uname:             r = do_uname(p, a[0]); break;
    case FASTIX_SYS_sethostname:       r = do_setname(p, sys_hostname, a[0], a[1]); break;
    case FASTIX_SYS_setdomainname:     r = do_setname(p, sys_domainname, a[0], a[1]); break;
    case FASTIX_SYS_getrlimit:         r = do_prlimit64(p, 0, a[0], 0, a[1]); break;
    case FASTIX_SYS_setrlimit:         r = do_prlimit64(p, 0, a[0], a[1], 0); break;
    case FASTIX_SYS_prlimit64:         r = do_prlimit64(p, (uint32_t)a[0], a[1], a[2], a[3]); break;
    case FASTIX_SYS_times:             r = do_times(p, a[0]); break;
    case FASTIX_SYS_getrusage:         r = do_getrusage(p, (int32_t)a[0], a[1]); break;
    case FASTIX_SYS_clock_getres:      r = do_clock_getres(p, a[0], a[1]); break;
    case FASTIX_SYS_sched_getaffinity: r = do_sched_affinity(p, (uint32_t)a[0], a[1], a[2], false); break;
    case FASTIX_SYS_sched_setaffinity: r = do_sched_affinity(p, (uint32_t)a[0], a[1], a[2], true); break;
    case FASTIX_SYS_madvise:           r = vms_madvise(p->vs, a[0], a[1], (int)a[2]); break;
    case FASTIX_SYS_mremap:            r = do_mremap(p, a); break;
    case FASTIX_SYS_getgroups:         r = do_getgroups(p, (int32_t)a[0], a[1]); break;
    case FASTIX_SYS_setgroups:         r = do_setgroups(p, a[0], a[1]); break;
    case FASTIX_SYS_sysinfo:           r = do_sysinfo(p, a[0]); break;
    case FASTIX_SYS_reboot:            r = do_reboot(p, a[0], a[1], a[2]); break;
    default:                           return false;
    }
    /* clang-format on */
    c->ret[0] = (uint64_t)r;
    *out = OUT_REPLY;
    return true;
}
