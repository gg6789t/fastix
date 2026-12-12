/* proc_ids.c - process groups, sessions and credentials (split from proc.c). */
#include <arch/counter.h>
#include <arch/regs.h>
#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix/cspace.h>
#include <fastix/errno.h>
#include <fastix/futex_abi.h>
#include <fastix/mman.h>
#include <fastix/signal_abi.h>
#include <fastix/vdso.h>
#include <fastix/vfs_proto.h>
#include <fastix/vspace.h>
#include <libos/assert.h>
#include <libos/mem.h>
#include <libos/slab.h>
#include "cspace.h"
#include "futex.h"
#include "heap.h"
#include "pipe.h"
#include "proc.h"
#include "proc_internal.h"
#include "signal.h"
#include "timer.h"
#include "vdso.h"

/* ---- process groups and sessions ---- */

void proc_sync_info(struct proc *p)
{
    if (p->procinfo == NULL) {
        return;
    }
    struct fastix_procinfo cur = { 0 };
    (void)frame_read(p->procinfo, 0, &cur, sizeof(cur));
    uint32_t seq = atomic_load_explicit(&cur.seq, memory_order_relaxed);
    seq = (seq & ~1u) + 2u; /* even version number; single-writer procd updates atomically */
    uint64_t nf = p->rlim[FASTIX_RLIMIT_NOFILE].rlim_cur;
    struct fastix_procinfo next = {
        .seq = seq,
        .pid = p->pid,
        .ppid = p->ppid,
        .pgid = p->pgid,
        .sid = p->sid,
        .uid = p->uid,
        .euid = p->euid,
        .gid = p->gid,
        .egid = p->egid,
        .umask = p->umask,
        .rlim_nofile = nf > FASTIX_DEFAULT_NOFILE ? FASTIX_DEFAULT_NOFILE : (uint32_t)nf,
        .ngroups = p->ngroups,
    };
    for (uint32_t i = 0; i < p->ngroups && i < FASTIX_NGROUPS_MAX; i++) {
        next.groups[i] = p->groups[i];
    }
    (void)frame_write(p->procinfo, 0, &next, sizeof(next), false);
    const struct proc *own = p;
    while (own->vfork_parent_pid != 0 && proc_get(own->vfork_parent_pid) != NULL) {
        own = proc_get(own->vfork_parent_pid);
    }
    if (own != p && own->procinfo != NULL) {
        (void)frame_write(own->procinfo, 0, &next, sizeof(next), false);
    }
}

static bool pgid_exists_in_session(uint32_t pgid, uint32_t sid)
{
    for (unsigned i = 0; i < FASTIX_MAX_PROCS; i++) {
        struct proc *p = proc_table_at(i);
        if (p != NULL && !p->is_server && p->pgid == pgid && p->sid == sid) {
            return true;
        }
    }
    return false;
}

static bool any_proc_has_pgid(uint32_t pgid)
{
    for (unsigned i = 0; i < FASTIX_MAX_PROCS; i++) {
        struct proc *p = proc_table_at(i);
        if (p != NULL && !p->zombie && p->pgid == pgid) {
            return true;
        }
    }
    return false;
}

int proc_getpgid(struct proc *caller, uint32_t pid, uint32_t *out)
{
    struct proc *target = pid == 0 ? caller : proc_get(pid);
    if (target == NULL || target->zombie) {
        return -FASTIX_ESRCH;
    }
    *out = target->pgid;
    return 0;
}

int proc_setpgid(struct proc *caller, uint32_t pid, uint32_t pgid)
{
    if ((int32_t)pid < 0 || (int32_t)pgid < 0) {
        return -FASTIX_EINVAL;
    }
    struct proc *target = pid == 0 ? caller : proc_get(pid);
    if (target == NULL || target->zombie) {
        return -FASTIX_ESRCH;
    }
    if (target != caller && target->ppid != caller->pid) {
        return -FASTIX_ESRCH;
    }
    if (target != caller && target->did_exec) {
        return -FASTIX_EACCES;
    }
    if (target->pid == target->sid || target->sid != caller->sid) {
        return -FASTIX_EPERM;
    }
    uint32_t new_pgid = pgid == 0 ? target->pid : pgid;
    if (new_pgid != target->pid && !pgid_exists_in_session(new_pgid, caller->sid)) {
        return -FASTIX_EPERM;
    }
    target->pgid = new_pgid;
    proc_sync_info(target);
    return 0;
}

int proc_getsid(struct proc *caller, uint32_t pid, uint32_t *out)
{
    struct proc *target = pid == 0 ? caller : proc_get(pid);
    if (target == NULL || target->zombie) {
        return -FASTIX_ESRCH;
    }
    *out = target->sid;
    return 0;
}

int proc_setsid(struct proc *caller, uint32_t *out)
{
    if (any_proc_has_pgid(caller->pid)) {
        return -FASTIX_EPERM;
    }
    caller->sid = caller->pid;
    caller->pgid = caller->pid;
    proc_sync_info(caller);
    *out = caller->sid;
    return 0;
}

/* ---- credentials & umask ---- */

static bool cred_allowed(uint32_t val, uint32_t real, uint32_t eff, uint32_t saved)
{
    return val == CRED_UNCHANGED || val == real || val == eff || val == saved;
}

int proc_setuid(struct proc *p, uint32_t uid)
{
    if (p->euid == 0) {
        p->uid = uid;
        p->euid = uid;
        p->suid = uid;
    } else if (uid == p->uid || uid == p->suid) {
        p->euid = uid;
    } else {
        return -FASTIX_EPERM;
    }
    proc_sync_info(p);
    return 0;
}

int proc_seteuid(struct proc *p, uint32_t euid)
{
    if (p->euid != 0 && euid != p->uid && euid != p->euid && euid != p->suid) {
        return -FASTIX_EPERM;
    }
    p->euid = euid;
    proc_sync_info(p);
    return 0;
}

int proc_setreuid(struct proc *p, uint32_t ruid, uint32_t euid)
{
    if (p->euid != 0) {
        if ((ruid != CRED_UNCHANGED && ruid != p->uid && ruid != p->euid) ||
            !cred_allowed(euid, p->uid, p->euid, p->suid)) {
            return -FASTIX_EPERM;
        }
    }
    uint32_t old_uid = p->uid;
    if (ruid != CRED_UNCHANGED) {
        p->uid = ruid;
    }
    if (euid != CRED_UNCHANGED) {
        p->euid = euid;
    }
    if (ruid != CRED_UNCHANGED || (euid != CRED_UNCHANGED && euid != old_uid)) {
        p->suid = p->euid;
    }
    proc_sync_info(p);
    return 0;
}

int proc_setresuid(struct proc *p, uint32_t ruid, uint32_t euid, uint32_t suid)
{
    if (p->euid != 0) {
        if (!cred_allowed(ruid, p->uid, p->euid, p->suid) ||
            !cred_allowed(euid, p->uid, p->euid, p->suid) ||
            !cred_allowed(suid, p->uid, p->euid, p->suid)) {
            return -FASTIX_EPERM;
        }
    }
    if (ruid != CRED_UNCHANGED) {
        p->uid = ruid;
    }
    if (euid != CRED_UNCHANGED) {
        p->euid = euid;
    }
    if (suid != CRED_UNCHANGED) {
        p->suid = suid;
    }
    proc_sync_info(p);
    return 0;
}

int proc_setgid(struct proc *p, uint32_t gid)
{
    if (p->euid == 0) {
        p->gid = gid;
        p->egid = gid;
        p->sgid = gid;
    } else if (gid == p->gid || gid == p->sgid) {
        p->egid = gid;
    } else {
        return -FASTIX_EPERM;
    }
    proc_sync_info(p);
    return 0;
}

int proc_setegid(struct proc *p, uint32_t egid)
{
    if (p->euid != 0 && egid != p->gid && egid != p->egid && egid != p->sgid) {
        return -FASTIX_EPERM;
    }
    p->egid = egid;
    proc_sync_info(p);
    return 0;
}

int proc_setregid(struct proc *p, uint32_t rgid, uint32_t egid)
{
    if (p->euid != 0) {
        if ((rgid != CRED_UNCHANGED && rgid != p->gid && rgid != p->egid) ||
            !cred_allowed(egid, p->gid, p->egid, p->sgid)) {
            return -FASTIX_EPERM;
        }
    }
    uint32_t old_gid = p->gid;
    if (rgid != CRED_UNCHANGED) {
        p->gid = rgid;
    }
    if (egid != CRED_UNCHANGED) {
        p->egid = egid;
    }
    if (rgid != CRED_UNCHANGED || (egid != CRED_UNCHANGED && egid != old_gid)) {
        p->sgid = p->egid;
    }
    proc_sync_info(p);
    return 0;
}

int proc_setresgid(struct proc *p, uint32_t rgid, uint32_t egid, uint32_t sgid)
{
    if (p->euid != 0) {
        if (!cred_allowed(rgid, p->gid, p->egid, p->sgid) ||
            !cred_allowed(egid, p->gid, p->egid, p->sgid) ||
            !cred_allowed(sgid, p->gid, p->egid, p->sgid)) {
            return -FASTIX_EPERM;
        }
    }
    if (rgid != CRED_UNCHANGED) {
        p->gid = rgid;
    }
    if (egid != CRED_UNCHANGED) {
        p->egid = egid;
    }
    if (sgid != CRED_UNCHANGED) {
        p->sgid = sgid;
    }
    proc_sync_info(p);
    return 0;
}

uint32_t proc_umask(struct proc *p, uint32_t mask)
{
    uint32_t old = p->umask;
    p->umask = mask & 0777u;
    proc_sync_info(p);
    return old;
}

/* ---- procfs metadata queries from vfsd (Rank 30 -> Rank 10) ---- */

static void srv_proc_next(unsigned *nret)
{
    uint32_t after = (uint32_t)seL4_GetMR(0);
    uint32_t best = 0;
    for (unsigned i = 0; i < FASTIX_MAX_PROCS; i++) {
        struct proc *p = proc_table_at(i);
        if (p != NULL && p->pid > after && (best == 0 || p->pid < best)) {
            best = p->pid;
        }
    }
    seL4_SetMR(0, 0);
    seL4_SetMR(1, best);
    *nret = 2;
}

static void srv_proc_info(unsigned *nret)
{
    struct proc *p = proc_get((uint32_t)seL4_GetMR(0));
    if (p == NULL) {
        seL4_SetMR(0, (seL4_Word)(int64_t)-FASTIX_ENOENT);
        *nret = 1;
        return;
    }
    uint8_t state = 'S';
    if (p->zombie) {
        state = 'Z';
    } else if (p->stopped) {
        state = 'T';
    } else if (p->main_thread != NULL && p->main_thread->park_kind == PARK_NONE) {
        state = 'R';
    }
    uint64_t vmas = p->vs != NULL ? p->vs->vmas.count : 0;
    uint64_t pages = p->vs != NULL ? p->vs->pages.count : 0;
    seL4_SetMR(0, 0);
    seL4_SetMR(1, (uint64_t)p->ppid | ((uint64_t)p->pgid << 32));
    seL4_SetMR(2, (uint64_t)p->sid | ((uint64_t)state << 32) | ((uint64_t)p->live_threads << 40));
    seL4_SetMR(3, (uint64_t)p->uid | ((uint64_t)p->euid << 32));
    seL4_SetMR(4, (uint64_t)p->gid | ((uint64_t)p->egid << 32));
    seL4_SetMR(5, (vmas & 0xFFFFFFFFULL) | (pages << 32));
    *nret = 6;
}

static void srv_proc_text(unsigned *nret)
{
    uint32_t pid = (uint32_t)seL4_GetMR(0);
    uint32_t kind = (uint32_t)seL4_GetMR(1);
    uint64_t off = seL4_GetMR(2);
    struct proc *p = proc_get(pid);
    if (p == NULL) {
        seL4_SetMR(0, (seL4_Word)(int64_t)-FASTIX_ENOENT);
        *nret = 1;
        return;
    }
    const char *src = NULL;
    size_t total = 0;
    if (kind == FASTIX_PTEXT_COMM) {
        src = p->comm;
        while (total < sizeof(p->comm) && src[total] != '\0') {
            total++;
        }
    } else if (kind == FASTIX_PTEXT_EXE) {
        src = p->exe;
        while (total < sizeof(p->exe) && src[total] != '\0') {
            total++;
        }
    } else if (kind == FASTIX_PTEXT_CMDLINE) {
        src = p->cmdline;
        total = p->cmdline_len;
    } else {
        seL4_SetMR(0, (seL4_Word)(int64_t)-FASTIX_EINVAL);
        *nret = 1;
        return;
    }
    if (off >= total) {
        seL4_SetMR(0, 0);
        *nret = 1;
        return;
    }
    size_t n = total - (size_t)off;
    if (n > FASTIX_IPC_INLINE_DATA_MAX) {
        n = FASTIX_IPC_INLINE_DATA_MAX;
    }
    uint64_t words[6] = { 0 };
    memcpy(words, src + off, n);
    size_t nw = (n + 7u) / 8u;
    seL4_SetMR(0, n);
    for (size_t i = 0; i < nw; i++) {
        seL4_SetMR((int)(1u + i), words[i]);
    }
    *nret = (unsigned)(1u + nw);
}

static void srv_proc_map(unsigned *nret)
{
    uint32_t pid = (uint32_t)seL4_GetMR(0);
    uint64_t cursor = seL4_GetMR(1);
    struct proc *p = proc_get(pid);
    if (p == NULL) {
        seL4_SetMR(0, (seL4_Word)(int64_t)-FASTIX_ENOENT);
        *nret = 1;
        return;
    }
    if (p->vs == NULL) {
        seL4_SetMR(0, 0);
        *nret = 1;
        return;
    }
    struct rnode *rn = rtree_next(&p->vs->vmas, cursor);
    if (rn == NULL) {
        seL4_SetMR(0, 0);
        *nret = 1;
        return;
    }
    const struct vma *v = LIST_ENTRY(rn, struct vma, node);
    seL4_SetMR(0, 1);
    seL4_SetMR(1, v->node.start);
    seL4_SetMR(2, v->node.end);
    seL4_SetMR(3, (uint64_t)v->prot | ((uint64_t)v->flags << 32));
    *nret = 4;
}

int proc_handle_vfs_query(seL4_MessageInfo_t info, unsigned *nret)
{
    switch (seL4_MessageInfo_get_label(info)) {
    case FASTIX_SRV_PROC_NEXT:
        srv_proc_next(nret);
        return 1;
    case FASTIX_SRV_PROC_INFO:
        srv_proc_info(nret);
        return 1;
    case FASTIX_SRV_PROC_TEXT:
        srv_proc_text(nret);
        return 1;
    case FASTIX_SRV_PROC_MAP:
        srv_proc_map(nret);
        return 1;
    default:
        return 0;
    }
}
