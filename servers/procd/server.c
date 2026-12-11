/* server.c - procd main loop and syscall dispatch (see server.h). */
#include <stdbool.h>

#include <arch/counter.h>
#include <arch/fault.h>
#include <arch/qemu_exit.h>
#include <fastix/abi.h>
#include <fastix/cspace.h>
#include <fastix/dev_proto.h>
#include <fastix/errno.h>
#include <fastix/mman.h>
#include <fastix/signal_abi.h>
#include <libos/kprint.h>

#include "devboot.h"
#include "exec.h"
#include "fmap.h"
#include "futex.h"
#include "images.h"
#include "pipe.h"
#include "proc.h"
#include "reply.h"
#include "server.h"
#include "signal.h"
#include "timer.h"
#include "vdso.h"
#include "server_internal.h"
#include "vfslink.h"

static struct kobj endpoint;
static struct reply_obj *current; /* Reply object used for the next receive */

/* The most recent process killed by a fault (FASTIX_TEST_LAST_KILL). */
static struct {
    uint32_t pid;
    int sig, code;
    uint64_t addr;
} last_kill;

int server_init(void)
{
    int err = kobj_alloc(seL4_EndpointObject, 0, &endpoint);
    return err != 0 ? err : reply_get(&current);
}

seL4_CPtr server_endpoint(void)
{
    return endpoint.cap;
}

/* Takes the current Reply object for parking and installs a fresh one for the loop. */
int take_reply(struct reply_obj **out)
{
    struct reply_obj *fresh;
    int err = reply_get(&fresh);
    if (err != 0) {
        return err;
    }
    *out = current;
    current = fresh;
    return 0;
}

/* Gives the caller back the reply object take_reply took (parking failed). */
void untake_reply(struct reply_obj *rep)
{
    reply_put(current);
    current = rep;
}

/* wait4/waitid reap the child before writing its status: make sure the buffer can be written. */
static int wait_buf_check(const struct call *c, uint64_t ptr, size_t len)
{
    return ptr != 0 ? vms_user_check(c->p->vs, ptr, len, true) : 0;
}

static enum outcome sys_wait4(struct call *c)
{
    int32_t wpid = (int32_t)c->arg[0];
    uint64_t status_ptr = c->arg[1];
    uint64_t options = c->arg[2];
    uint32_t child = 0, child_uid = 0;
    int status = 0;

    /* wait4 takes only these options and always reports exits. */
    int r = -FASTIX_EINVAL;
    if ((options & ~(uint64_t)(FASTIX_WNOHANG | FASTIX_WUNTRACED | FASTIX_WCONTINUED)) == 0) {
        options |= FASTIX_WEXITED;
        r = wait_buf_check(c, status_ptr, sizeof(int32_t));
        if (r == 0) {
            r = proc_wait(c->p, wpid, options, &child, &status, &child_uid);
        }
    }
    if (r == 1) {
        struct reply_obj *rep;
        int err = take_reply(&rep);
        if (err == 0) {
            c->t->park_reply = rep;
            c->t->park_kind = PARK_WAIT4;
            c->t->wait_pid = wpid;
            c->t->wait_options = options;
            c->t->wait_status_ptr = status_ptr;
            return OUT_PARKED;
        }
        r = err;
    }
    if (r == 0 && child != 0 && status_ptr != 0) {
        int32_t st32 = (int32_t)status;
        int werr = vms_write_user(c->p->vs, status_ptr, &st32, sizeof(st32));
        if (werr != 0) {
            r = werr;
        }
    }
    c->ret[0] = r < 0 ? (uint64_t)(int64_t)r : child;
    c->ret[1] = (uint64_t)(int64_t)status;
    c->nret = 2;
    return OUT_REPLY;
}

static enum outcome sys_clock_gettime(struct call *c)
{
    switch (c->arg[0]) {
    case FASTIX_CLOCK_MONOTONIC:
    case FASTIX_CLOCK_BOOTTIME:
        c->ret[1] = vdso_mono_ns();
        break;
    case FASTIX_CLOCK_REALTIME:
        c->ret[1] = vdso_mono_ns() + vdso_realtime_offset_ns();
        break;
    default:
        c->ret[0] = (uint64_t)-FASTIX_EINVAL;
        return OUT_REPLY;
    }
    c->nret = 2;
    return OUT_REPLY;
}

static enum outcome sys_vfork(struct call *c)
{
    /* If called from a worker thread or multithreaded process, fall back to COW fork so
     * sibling threads cannot race on the shared address space or main IPC buffer. */
    if (c->t->tid_slot != 0 || c->p->live_threads > 1) {
        return park_for_vfs(c, start_fork);
    }
    struct reply_obj *rep;
    int err = take_reply(&rep);
    if (err != 0) {
        c->ret[0] = (uint64_t)(int64_t)err;
        return OUT_REPLY;
    }
    struct proc *child;
    err = proc_vfork(c->t, rep, &child);
    if (err != 0) {
        /* Restore the reply object we took so the loop replies to the caller with -errno. */
        untake_reply(rep);
        c->ret[0] = (uint64_t)(int64_t)err;
        return OUT_REPLY;
    }
    return OUT_PARKED;
}

static enum outcome sys_execve(struct call *c)
{
    return park_for_vfs(c, start_execve);
}

/* waitid(idtype, id, siginfo *infop, options): fills *infop; returns 0. */
static enum outcome sys_waitid(struct call *c)
{
    uint64_t idtype = c->arg[0], id = c->arg[1], info_ptr = c->arg[2], options = c->arg[3];
    uint64_t kinds = FASTIX_WEXITED | FASTIX_WSTOPPED | FASTIX_WCONTINUED;
    uint64_t allowed = kinds | FASTIX_WNOHANG | FASTIX_WNOWAIT;
    int32_t wpid = -1;
    int r = 0;

    if ((options & ~allowed) != 0 || (options & kinds) == 0 ||
        (idtype != FASTIX_P_ALL && id > INT32_MAX)) {
        r = -FASTIX_EINVAL;
    } else if (idtype == FASTIX_P_PID && id > 0) {
        wpid = (int32_t)id;
    } else if (idtype == FASTIX_P_PGID) {
        wpid = id == 0 ? 0 : -(int32_t)id; /* 0 = caller's own group */
    } else if (idtype != FASTIX_P_ALL) {
        r = -FASTIX_EINVAL;
    }
    uint32_t child = 0, child_uid = 0;
    int status = 0;
    if (r == 0) {
        r = wait_buf_check(c, info_ptr, sizeof(struct fastix_siginfo));
    }
    if (r == 0) {
        r = proc_wait(c->p, wpid, options, &child, &status, &child_uid);
    }
    if (r == 1) {
        struct reply_obj *rep;
        r = take_reply(&rep);
        if (r == 0) {
            c->t->park_reply = rep;
            c->t->park_kind = PARK_WAITID;
            c->t->wait_pid = wpid;
            c->t->wait_options = options;
            c->t->wait_status_ptr = info_ptr;
            return OUT_PARKED;
        }
    }
    if (r == 0 && info_ptr != 0) {
        struct fastix_siginfo si;
        proc_wait_siginfo(child, status, child_uid, &si);
        r = vms_write_user(c->p->vs, info_ptr, &si, sizeof(si));
    }
    c->ret[0] = (uint64_t)(int64_t)r;
    return OUT_REPLY;
}

/* rt_sigtimedwait(set *, siginfo *, timespec *timeout, setsize): returns the signal number. */
static enum outcome sys_sigtimedwait(struct call *c)
{
    int r = sig_sys_timedwait(c->t, c->arg[0], c->arg[1], c->arg[2], c->arg[3]);
    if (r == SIG_TIMEDWAIT_PARK) {
        struct reply_obj *rep;
        int err = take_reply(&rep);
        if (err == 0) {
            c->t->park_reply = rep;
            c->t->park_kind = PARK_SIGWAIT;
            sig_timedwait_arm(c->t);
            return OUT_PARKED;
        }
        r = err;
    }
    c->ret[0] = (uint64_t)(int64_t)r;
    return OUT_REPLY;
}

static enum outcome sys_sigsuspend(struct call *c)
{
    int r = sig_sys_suspend(c->t, c->arg[0]);
    if (r == 1) {
        struct reply_obj *rep;
        int err = take_reply(&rep);
        if (err == 0) {
            c->t->park_reply = rep;
            c->t->park_kind = PARK_SIGSUSPEND;
            return OUT_PARKED;
        }
        r = err;
    }
    c->ret[0] = (uint64_t)(int64_t)r;
    return OUT_REPLY;
}

static enum outcome sys_nanosleep(struct call *c, int clockid, uint64_t flags, uint64_t req_u,
                                  uint64_t rem_u)
{
    int r = timer_sys_nanosleep(c->t, clockid, flags, req_u, rem_u);
    if (r == 1) {
        struct reply_obj *rep;
        int err = take_reply(&rep);
        if (err == 0) {
            c->t->park_reply = rep;
            c->t->park_kind = PARK_SLEEP;
            return OUT_PARKED;
        }
        timer_cancel_sleep(c->t);
        r = err;
    }
    c->ret[0] = (uint64_t)(int64_t)r;
    return OUT_REPLY;
}

static enum outcome sys_futex(struct call *c)
{
    bool park = false;
    int r = futex_sys_op(c->t, c->arg[0], (uint32_t)c->arg[1], (uint32_t)c->arg[2], c->arg[3],
                         c->arg[4], (uint32_t)c->arg[5], &park);
    if (park) {
        struct reply_obj *rep;
        int err = take_reply(&rep);
        if (err == 0) {
            c->t->park_reply = rep;
            c->t->park_kind = PARK_FUTEX;
            return OUT_PARKED;
        }
        futex_cancel_wait(c->t);
        r = err;
    }
    c->ret[0] = (uint64_t)(int64_t)r;
    return OUT_REPLY;
}

static enum outcome sys_getres3(struct call *c, uint32_t r, uint32_t e, uint32_t s)
{
    uint32_t vals[3] = { r, e, s };
    for (int i = 0; i < 3; i++) {
        if (c->arg[i] != 0) {
            int err = vms_write_user(c->p->vs, c->arg[i], &vals[i], sizeof(uint32_t));
            if (err != 0) {
                c->ret[0] = (uint64_t)(int64_t)err;
                return OUT_REPLY;
            }
        }
    }
    c->ret[0] = 0;
    c->ret[1] = r;
    c->ret[2] = e;
    c->ret[3] = s;
    c->nret = 4;
    return OUT_REPLY;
}

#ifdef FASTIX_TEST_HOOKS
static enum outcome test_hook(struct call *c)
{
    struct kobj_stats ks = kobj_stats();
    struct vm_stats vm = vms_stats();

    switch (c->label) {
    case FASTIX_TEST_PING:
        c->ret[0] = c->arg[0] + 1;
        return OUT_REPLY;
    case FASTIX_TEST_STATS:
        c->ret[1] = ks.free_bytes;
        c->ret[2] = ks.slots_used;
        c->ret[3] = frame_live();
        c->ret[4] = vm.pages;
        c->ret[5] = vm.vmas + (vm.pts << 32); /* low: VMAs, high: page tables */
        c->ret[6] = proc_count();
        c->nret = 7;
        return OUT_REPLY;
    case FASTIX_TEST_VM_STATS:
        c->ret[1] = c->p->vs->vmas.count;
        c->ret[2] = c->p->vs->pages.count;
        c->nret = 3;
        return OUT_REPLY;
    case FASTIX_TEST_LAST_KILL:
        if (last_kill.pid != c->arg[0]) {
            c->ret[0] = (uint64_t)-FASTIX_ESRCH;
            return OUT_REPLY;
        }
        c->ret[1] = (uint64_t)last_kill.sig;
        c->ret[2] = (uint64_t)last_kill.code;
        c->ret[3] = last_kill.addr;
        c->nret = 4;
        return OUT_REPLY;
    case FASTIX_TEST_IPC_COUNT:
        c->ret[1] = c->p->ipc_count;
        c->nret = 2;
        return OUT_REPLY;
    case FASTIX_TEST_SPAWN: {
        const struct image *img = image_get(c->arg[0]);
        if (img == NULL) {
            c->ret[0] = (uint64_t)-FASTIX_ENOENT;
            return OUT_REPLY;
        }
        const char *argv[] = { img->name, NULL };
        const char *envp[] = { "FASTIX=1", NULL };
        struct load_args la = {
            .elf = img->start,
            .elf_size = (size_t)(img->end - img->start),
            .argv = argv,
            .envp = envp,
            .random_seed = arch_read_counter() ^ c->p->pid,
        };
        struct proc *child;
        int err = proc_spawn(&la, c->p->pid, &child);
        c->ret[0] = err != 0 ? (uint64_t)(int64_t)err : child->pid;
        return OUT_REPLY;
    }
    case FASTIX_TEST_GET_DRV_EP: {
        int err =
            c->p->pid == 1 ? devboot_install_drv_ep(c->p, (uint32_t)c->arg[0]) : -FASTIX_EPERM;
        c->ret[0] = (uint64_t)(int64_t)err;
        return OUT_REPLY;
    }
    default:
        c->ret[0] = (uint64_t)-FASTIX_ENOSYS;
        return OUT_REPLY;
    }
}
#endif

static enum outcome handle_syscall(struct call *c)
{
    struct proc *p = c->p;
    uint64_t addr;
    uint32_t val;
    int err;

    switch (c->label) {
    case FASTIX_SYS_exit:
        proc_thread_exit(c->t, (int)c->arg[0]);
        return OUT_NONE;
    case FASTIX_SYS_exit_group:
        proc_exit(p, FASTIX_W_EXITED((int)c->arg[0]));
        return OUT_NONE;
    case FASTIX_SYS_thread_create: {
        uint32_t new_tid = 0;
        err = proc_thread_create(c->t, c->arg[0], c->arg[1], c->arg[2], c->arg[3], c->arg[4],
                                 (uint32_t)c->arg[5], c->arg[6], &new_tid);
        c->ret[0] = err != 0 ? (uint64_t)(int64_t)err : new_tid;
        return OUT_REPLY;
    }
    case FASTIX_SYS_set_tid_address:
        c->t->clear_child_tid = c->arg[0];
        c->ret[0] = c->t->tid;
        return OUT_REPLY;
    case FASTIX_SYS_set_tls:
        c->ret[0] = (uint64_t)(int64_t)kobj_sel4_err(seL4_TCB_SetTLSBase(c->t->tcb.cap, c->arg[0]));
        return OUT_REPLY;
    case FASTIX_SYS_fork:
        return park_for_vfs(c, start_fork);
    case FASTIX_SYS_vfork:
        return sys_vfork(c);
    case FASTIX_SYS_posix_spawn_fast:
        return park_for_vfs(c, start_spawn);
    case FASTIX_SYS_execve:
        return sys_execve(c);
    case FASTIX_SYS_wait4:
        return sys_wait4(c);
    case FASTIX_SYS_waitid:
        return sys_waitid(c);
    case FASTIX_SYS_getpid:
        c->ret[0] = p->pid;
        return OUT_REPLY;
    case FASTIX_SYS_getppid:
        c->ret[0] = p->ppid;
        return OUT_REPLY;
    case FASTIX_SYS_gettid:
        c->ret[0] = c->t->tid;
        return OUT_REPLY;
    case FASTIX_SYS_getpgid:
        err = proc_getpgid(p, (uint32_t)c->arg[0], &val);
        c->ret[0] = err != 0 ? (uint64_t)(int64_t)err : val;
        return OUT_REPLY;
    case FASTIX_SYS_setpgid:
        c->ret[0] = (uint64_t)(int64_t)proc_setpgid(p, (uint32_t)c->arg[0], (uint32_t)c->arg[1]);
        return OUT_REPLY;
    case FASTIX_SYS_getsid:
        err = proc_getsid(p, (uint32_t)c->arg[0], &val);
        c->ret[0] = err != 0 ? (uint64_t)(int64_t)err : val;
        return OUT_REPLY;
    case FASTIX_SYS_setsid:
        err = proc_setsid(p, &val);
        c->ret[0] = err != 0 ? (uint64_t)(int64_t)err : val;
        return OUT_REPLY;
    case FASTIX_SYS_getuid:
        c->ret[0] = p->uid;
        return OUT_REPLY;
    case FASTIX_SYS_geteuid:
        c->ret[0] = p->euid;
        return OUT_REPLY;
    case FASTIX_SYS_getgid:
        c->ret[0] = p->gid;
        return OUT_REPLY;
    case FASTIX_SYS_getegid:
        c->ret[0] = p->egid;
        return OUT_REPLY;
    case FASTIX_SYS_setuid:
        c->ret[0] = (uint64_t)(int64_t)proc_setuid(p, (uint32_t)c->arg[0]);
        return OUT_REPLY;
    case FASTIX_SYS_seteuid:
        c->ret[0] = (uint64_t)(int64_t)proc_seteuid(p, (uint32_t)c->arg[0]);
        return OUT_REPLY;
    case FASTIX_SYS_setreuid:
        c->ret[0] = (uint64_t)(int64_t)proc_setreuid(p, (uint32_t)c->arg[0], (uint32_t)c->arg[1]);
        return OUT_REPLY;
    case FASTIX_SYS_setresuid:
        c->ret[0] = (uint64_t)(int64_t)proc_setresuid(p, (uint32_t)c->arg[0], (uint32_t)c->arg[1],
                                                      (uint32_t)c->arg[2]);
        return OUT_REPLY;
    case FASTIX_SYS_getresuid:
        return sys_getres3(c, p->uid, p->euid, p->suid);
    case FASTIX_SYS_setgid:
        c->ret[0] = (uint64_t)(int64_t)proc_setgid(p, (uint32_t)c->arg[0]);
        return OUT_REPLY;
    case FASTIX_SYS_setegid:
        c->ret[0] = (uint64_t)(int64_t)proc_setegid(p, (uint32_t)c->arg[0]);
        return OUT_REPLY;
    case FASTIX_SYS_setregid:
        c->ret[0] = (uint64_t)(int64_t)proc_setregid(p, (uint32_t)c->arg[0], (uint32_t)c->arg[1]);
        return OUT_REPLY;
    case FASTIX_SYS_setresgid:
        c->ret[0] = (uint64_t)(int64_t)proc_setresgid(p, (uint32_t)c->arg[0], (uint32_t)c->arg[1],
                                                      (uint32_t)c->arg[2]);
        return OUT_REPLY;
    case FASTIX_SYS_getresgid:
        return sys_getres3(c, p->gid, p->egid, p->sgid);
    case FASTIX_SYS_umask:
        c->ret[0] = proc_umask(p, (uint32_t)c->arg[0]);
        return OUT_REPLY;
    case FASTIX_SYS_brk:
        vms_brk(p->vs, c->arg[0], &c->ret[0]);
        return OUT_REPLY;
    case FASTIX_SYS_mmap: /* addr, len, prot, flags, fd, offset */
        if (!(c->arg[3] & FASTIX_MAP_ANONYMOUS)) {
            return park_for_vfs(c, start_mmap_file);
        }
        err =
            vms_mmap(p->vs, c->arg[0], c->arg[1], (uint32_t)c->arg[2], (uint32_t)c->arg[3], &addr);
        c->ret[0] = err != 0 ? (uint64_t)(int64_t)err : addr;
        return OUT_REPLY;
    case FASTIX_SYS_munmap:
        c->ret[0] = (uint64_t)(int64_t)vms_munmap(p->vs, c->arg[0], c->arg[1]);
        return OUT_REPLY;
    case FASTIX_SYS_mprotect:
        c->ret[0] =
            (uint64_t)(int64_t)vms_mprotect(p->vs, c->arg[0], c->arg[1], (uint32_t)c->arg[2]);
        return OUT_REPLY;
    case FASTIX_SYS_msync:
        return sys_msync(c);
    case FASTIX_SYS_rt_sigaction:
        c->ret[0] = (uint64_t)(int64_t)sig_sys_action(p, (int)c->arg[0], c->arg[1], c->arg[2]);
        return OUT_REPLY;
    case FASTIX_SYS_rt_sigprocmask:
        c->ret[0] = (uint64_t)(int64_t)sig_sys_procmask(c->t, (int)c->arg[0], c->arg[1], c->arg[2]);
        return OUT_REPLY;
    case FASTIX_SYS_rt_sigpending:
        c->ret[0] = (uint64_t)(int64_t)sig_sys_pending(c->t, c->arg[0]);
        return OUT_REPLY;
    case FASTIX_SYS_rt_sigsuspend:
        return sys_sigsuspend(c);
    case FASTIX_SYS_rt_sigtimedwait:
        return sys_sigtimedwait(c);
    case FASTIX_SYS_rt_sigreturn:
        sig_sys_return(c->t, c->arg[0]);
        return OUT_NONE;
    case FASTIX_SYS_sigaltstack:
        c->ret[0] = (uint64_t)(int64_t)sig_sys_altstack(c->t, c->arg[0], c->arg[1]);
        return OUT_REPLY;
    case FASTIX_SYS_kill:
        c->ret[0] = (uint64_t)(int64_t)sig_sys_kill(p, (int32_t)c->arg[0], (int)c->arg[1]);
        return OUT_REPLY;
    case FASTIX_SYS_tkill:
        c->ret[0] = (uint64_t)(int64_t)sig_sys_tkill(p, (uint32_t)c->arg[0], (int)c->arg[1]);
        return OUT_REPLY;
    case FASTIX_SYS_tgkill:
        c->ret[0] = (uint64_t)(int64_t)sig_sys_tgkill(p, (uint32_t)c->arg[0], (uint32_t)c->arg[1],
                                                      (int)c->arg[2]);
        return OUT_REPLY;
    case FASTIX_SYS_rt_sigqueueinfo:
        c->ret[0] =
            (uint64_t)(int64_t)sig_sys_queueinfo(p, (uint32_t)c->arg[0], (int)c->arg[1], c->arg[2]);
        return OUT_REPLY;
    case FASTIX_SYS_clock_gettime:
        return sys_clock_gettime(c);
    case FASTIX_SYS_nanosleep:
        return sys_nanosleep(c, FASTIX_CLOCK_MONOTONIC, 0, c->arg[0], c->arg[1]);
    case FASTIX_SYS_clock_nanosleep:
        return sys_nanosleep(c, (int)c->arg[0], c->arg[1], c->arg[2], c->arg[3]);
    case FASTIX_SYS_setitimer:
        c->ret[0] = (uint64_t)(int64_t)timer_sys_setitimer(p, (int)c->arg[0], c->arg[1], c->arg[2]);
        return OUT_REPLY;
    case FASTIX_SYS_getitimer:
        c->ret[0] = (uint64_t)(int64_t)timer_sys_getitimer(p, (int)c->arg[0], c->arg[1]);
        return OUT_REPLY;
    case FASTIX_SYS_timer_create:
        c->ret[0] = (uint64_t)(int64_t)timer_sys_create(p, (int)c->arg[0], c->arg[1], c->arg[2]);
        return OUT_REPLY;
    case FASTIX_SYS_timer_settime:
        c->ret[0] = (uint64_t)(int64_t)timer_sys_settime(p, (int32_t)c->arg[0], c->arg[1],
                                                         c->arg[2], c->arg[3]);
        return OUT_REPLY;
    case FASTIX_SYS_timer_gettime:
        c->ret[0] = (uint64_t)(int64_t)timer_sys_gettime(p, (int32_t)c->arg[0], c->arg[1]);
        return OUT_REPLY;
    case FASTIX_SYS_timer_getoverrun: {
        int32_t ov = 0;
        err = timer_sys_getoverrun(p, (int32_t)c->arg[0], &ov);
        c->ret[0] = err != 0 ? (uint64_t)(int64_t)err : (uint64_t)(int64_t)ov;
        return OUT_REPLY;
    }
    case FASTIX_SYS_timer_delete:
        c->ret[0] = (uint64_t)(int64_t)timer_sys_delete(p, (int32_t)c->arg[0]);
        return OUT_REPLY;
    case FASTIX_SYS_futex:
        return sys_futex(c);
    case FASTIX_SYS_set_robust_list:
        c->ret[0] = (uint64_t)(int64_t)futex_sys_set_robust_list(c->t, c->arg[0], c->arg[1]);
        return OUT_REPLY;
    case FASTIX_SYS_get_robust_list:
        c->ret[0] = (uint64_t)(int64_t)futex_sys_get_robust_list(c->t, (uint32_t)c->arg[0],
                                                                 c->arg[1], c->arg[2]);
        return OUT_REPLY;
    case FASTIX_SYS_pipe2:
        return park_for_vfs(c, start_pipe2);
    case FASTIX_SYS_eventfd2:
        return park_for_vfs(c, start_eventfd2);
    case FASTIX_SYS_read:
        return sys_io_rw(c, false);
    case FASTIX_SYS_write:
        return sys_io_rw(c, true);
    case FASTIX_SYS_sched_yield:
        seL4_Yield();
        return OUT_REPLY;
    default:
#ifdef FASTIX_TEST_HOOKS
        if (c->label >= FASTIX_IPC_LABEL_TEST_BASE) {
            return test_hook(c);
        }
#endif
        c->ret[0] = (uint64_t)-FASTIX_ENOSYS;
        return OUT_REPLY;
    }
}

void server_kill_by_fault(struct proc *p, int sig, int code, uint64_t addr)
{
    last_kill.pid = p->pid;
    last_kill.sig = sig;
    last_kill.code = code;
    last_kill.addr = addr;
    kprint_str("procd: pid ");
    kprint_u64(p->pid);
    kprint_str(" killed by signal ");
    kprint_u64((uint64_t)sig);
    kprint_str(" at ");
    kprint_hex(addr);
    kprint_str("\n");
    proc_exit(p, FASTIX_W_SIGNALED(sig));
}

/* A syscall met a file-backed buffer page procd cannot touch yet (-FASTIX_EPAGEIN, before any
 * side effect). Load it through vfsd like a page fault; fmap_fault_complete then answers
 * -EPAGEIN (the stub repeats the call) or -EFAULT (e.g. past end of file). */
static enum outcome park_pagein(struct call *c)
{
    uint64_t addr = 0;
    bool write = false;
    int err = -FASTIX_EFAULT;
    if (vms_take_pagein(c->p->vs, &addr, &write)) {
        struct reply_obj *rep;
        err = take_reply(&rep);
        if (err == 0) {
            c->t->park_reply = rep;
            c->t->park_kind = PARK_VFS_FAULT;
            c->t->vfs_pagein = true;
            err = fmap_fault_start(c->t, addr, write ? VM_WRITE : VM_READ);
            if (err == 0) {
                return OUT_PARKED;
            }
            c->t->park_reply = NULL;
            c->t->park_kind = PARK_NONE;
            c->t->vfs_pagein = false;
            untake_reply(rep);
        }
    }
    c->ret[0] = (uint64_t)(int64_t)err;
    c->nret = 1;
    return OUT_REPLY;
}

static enum outcome park_file_fault(struct call *c, uint64_t addr, enum vm_access access)
{
    struct reply_obj *rep;
    int err = take_reply(&rep);
    if (err == 0) {
        c->t->park_reply = rep;
        c->t->park_kind = PARK_VFS_FAULT;
        c->t->vfs_pagein = false;
        err = fmap_fault_start(c->t, addr, access);
        if (err == 0) {
            return OUT_PARKED;
        }
        c->t->park_reply = NULL;
        c->t->park_kind = PARK_NONE;
        untake_reply(rep);
    }
    if (!sig_deliver_fault(c->t, FASTIX_SIGBUS, FASTIX_BUS_ADRERR, addr)) {
        server_kill_by_fault(c->p, FASTIX_SIGBUS, FASTIX_BUS_ADRERR, addr);
    }
    return OUT_NONE;
}

static enum outcome handle_fault(struct call *c)
{
    int sig = FASTIX_SIGSEGV, code = FASTIX_SEGV_MAPERR;
    uint64_t addr = 0;

    if (c->label == seL4_Fault_VMFault) {
        addr = seL4_GetMR(seL4_VMFault_Addr);
        enum vm_access access = VM_READ;
        if (seL4_GetMR(seL4_VMFault_PrefetchFault)) {
            access = VM_EXEC;
        } else if (arch_fault_is_write(seL4_GetMR(seL4_VMFault_FSR))) {
            access = VM_WRITE;
        }
        int fr = vms_fault(c->p->vs, addr, access, &sig, &code);
        if (fr == VM_FAULT_OK) {
            c->nret = 0; /* an empty reply resumes the faulting instruction */
            return OUT_REPLY;
        }
        if (fr == VM_FAULT_NEED_FILE) {
            return park_file_fault(c, addr, access);
        }
    } else if (c->label == seL4_Fault_UserException) {
        sig = FASTIX_SIGILL;
        code = FASTIX_ILL_ILLOPC;
        addr = seL4_GetMR(seL4_UserException_FaultIP);
    }
    if (sig_deliver_fault(c->t, sig, code, addr)) {
        return OUT_NONE; /* user signal handler is now running */
    }
    server_kill_by_fault(c->p, sig, code, addr);
    return OUT_NONE;
}

/* Reads the arguments and runs the syscall; -EPAGEIN parks the caller until vfsd loads the page. */
static enum outcome run_syscall(struct call *c, seL4_Word len)
{
    if (len > CALL_MAX_ARGS) {
        c->ret[0] = (uint64_t)-FASTIX_EINVAL;
        return OUT_REPLY;
    }
    for (seL4_Word i = 0; i < len; i++) {
        c->arg[i] = seL4_GetMR((int)i);
    }
    enum outcome o = handle_syscall(c);
    if (o == OUT_REPLY && (int64_t)c->ret[0] == -FASTIX_EPAGEIN) {
        o = park_pagein(c);
    }
    return o;
}

/* Handles one message. For OUT_REPLY the reply words are in the IPC buffer and *nret says how many. */
static enum outcome dispatch(seL4_Word badge, seL4_MessageInfo_t info, unsigned *nret)
{
    if (fastix_badge_type(badge) == FASTIX_BADGE_NOTIFY) {
        timer_tick();
        return OUT_NONE;
    }
    if (fastix_badge_type(badge) == FASTIX_BADGE_SERVER) {
        if (fastix_badge_pid(badge) == FASTIX_SRVID_VFSD) {
            vfslink_handle_server_msg(info, nret);
        } else {
            devboot_handle_server_msg(badge, info, nret);
        }
        return OUT_REPLY;
    }

    struct call c = { .label = seL4_MessageInfo_get_label(info), .nret = 1 };
    seL4_Word len = seL4_MessageInfo_get_length(info);

    c.t = proc_thread_from_badge(badge);
    if (c.t == NULL) {
        return OUT_NONE; /* sender is gone; nothing to answer */
    }
    c.p = c.t->proc;
    sig_set_active_caller(c.t);
    if (fastix_badge_type(badge) == FASTIX_BADGE_FAULT) {
        *nret = 0;
        enum outcome fo = handle_fault(&c);
        sig_set_active_caller(NULL);
        return fo;
    }
    c.p->ipc_count++;
    enum outcome o = run_syscall(&c, len);
    sig_set_active_caller(NULL);
    if (o == OUT_REPLY) {
        if (sig_check_on_return(c.t, c.nret, c.ret)) {
            return OUT_NONE; /* signal delivered on return path */
        }
        for (unsigned i = 0; i < c.nret; i++) {
            seL4_SetMR((int)i, c.ret[i]);
        }
        *nret = c.nret;
    }
    return o;
}

/* When PID 1 has ended, report its status and stop the machine. */
static void shutdown_if_init_exited(void)
{
    const struct proc *init = proc_get(1);
    if (init == NULL || !init->zombie) {
        return;
    }
    int sig = FASTIX_W_TERMSIG(init->status), code = FASTIX_W_EXITCODE(init->status);
    int rc = sig != 0 ? 128 + sig : code;
    kprint_str("procd: init exited, rc=");
    kprint_u64((uint64_t)rc);
    kprint_str(rc == 0 ? "\n[FASTIX-SUITE DONE rc=0]\n" : "\n[FASTIX-SUITE DONE rc=1]\n");
    arch_qemu_exit(rc == 0 ? 0 : 1);
    (void)seL4_TCB_Suspend(seL4_CapInitThreadTCB);
}

_Noreturn void server_run(void)
{
    bool have_reply = false;
    seL4_MessageInfo_t reply_info = seL4_MessageInfo_new(0, 0, 0, 0);

    for (;;) {
        seL4_Word badge;
        seL4_MessageInfo_t info =
            have_reply ? seL4_ReplyRecv(endpoint.cap, reply_info, &badge, current->obj.cap)
                       : seL4_Recv(endpoint.cap, &badge, current->obj.cap);
        unsigned nret = 0;
        have_reply = (dispatch(badge, info, &nret) == OUT_REPLY);
        reply_info = seL4_MessageInfo_new(0, 0, 0, nret);
        shutdown_if_init_exited();
    }
}
