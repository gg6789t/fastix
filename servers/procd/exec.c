/* exec.c - file-backed execve and posix_spawn_fast via vfsd (see exec.h). */
#include <stddef.h>
#include <stdint.h>

#include <arch/counter.h>
#include <arch/regs.h>
#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/signal_abi.h>
#include <fastix/vfs_proto.h>
#include <fastix/vspace.h>
#include <libos/list.h>
#include <libos/mem.h>

#include "exec.h"
#include "loader.h"
#include "reply.h"
#include "signal.h"
#include "timer.h"
#include "vdso.h"
#include "vfslink.h"

#define SHEBANG_PEEK 256u

/* Single-threaded procd scratch for the one active EXEC_LOAD. */
struct exec_buf {
    char pool[FASTIX_ARG_MAX];
    size_t used;
    const char *argv[FASTIX_EXEC_MAX_ARGS + 1];
    size_t argc;
    const char *envp[FASTIX_EXEC_MAX_ARGS + 1];
    size_t envc;
    char path[FASTIX_PATH_MAX];
    char cur_path[FASTIX_PATH_MAX];
    bool is_spawn;
    struct fastix_spawn_args sa;
    unsigned depth;
};

static struct exec_buf ebuf;
static bool exec_busy;
static struct list_node exec_waitq;

void exec_module_init(void)
{
    list_init(&exec_waitq);
    exec_busy = false;
}

static char *pool_dup(struct exec_buf *b, const char *s)
{
    size_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    if (n + 1 > sizeof(b->pool) - b->used) {
        return NULL;
    }
    char *dst = b->pool + b->used;
    memcpy(dst, s, n + 1);
    b->used += n + 1;
    return dst;
}

static int copy_str_vec(struct vmspace *vs, uint64_t vec_u, struct exec_buf *b,
                        const char **out, size_t max, size_t *count)
{
    *count = 0;
    if (vec_u == 0) {
        out[0] = NULL;
        return 0;
    }
    for (size_t i = 0; i < max; i++) {
        uint64_t ptr = 0;
        int err = vms_read(vs, vec_u + i * sizeof(uint64_t), &ptr, sizeof(ptr));
        if (err != 0) {
            return err;
        }
        if (ptr == 0) {
            out[i] = NULL;
            *count = i;
            return 0;
        }
        size_t avail = sizeof(b->pool) - b->used;
        if (avail == 0) {
            return -FASTIX_E2BIG;
        }
        char *dst = b->pool + b->used;
        err = vms_read_str(vs, ptr, dst, avail);
        if (err == -FASTIX_ENAMETOOLONG) {
            return -FASTIX_E2BIG;
        }
        if (err != 0) {
            return err;
        }
        size_t len = 0;
        while (dst[len] != '\0') {
            len++;
        }
        b->used += len + 1;
        out[i] = dst;
    }
    return -FASTIX_E2BIG;
}

static int prepend_shebang(struct exec_buf *b, const char *interp, const char *opt_arg,
                           const char *script_path)
{
    size_t add = (opt_arg[0] != '\0') ? 2u : 1u;
    size_t tail = b->argc > 0 ? b->argc - 1u : 0u;
    if (add + 1u + tail > FASTIX_EXEC_MAX_ARGS) {
        return -FASTIX_E2BIG;
    }
    char *s_interp = pool_dup(b, interp);
    char *s_script = pool_dup(b, script_path);
    char *s_opt = (opt_arg[0] != '\0') ? pool_dup(b, opt_arg) : NULL;
    if (s_interp == NULL || s_script == NULL || (opt_arg[0] != '\0' && s_opt == NULL)) {
        return -FASTIX_E2BIG;
    }
    for (size_t i = tail; i > 0; i--) {
        b->argv[add + 1u + (i - 1u)] = b->argv[1u + (i - 1u)];
    }
    b->argv[0] = s_interp;
    if (s_opt != NULL) {
        b->argv[1] = s_opt;
        b->argv[2] = s_script;
    } else {
        b->argv[1] = s_script;
    }
    b->argc = add + 1u + tail;
    b->argv[b->argc] = NULL;
    return 0;
}

static void copy_cstr(char *dst, size_t cap, const char *src)
{
    size_t n = 0;
    while (n + 1 < cap && src[n] != '\0') {
        dst[n] = src[n];
        n++;
    }
    dst[n] = '\0';
}

static void reply_parked(struct thread *t, int64_t val)
{
    struct reply_obj *rep = t->park_reply;
    t->park_reply = NULL;
    t->park_kind = PARK_NONE;
    if (rep != NULL) {
        uint64_t mr[1] = { (uint64_t)val };
        reply_send(rep, 1, mr);
    }
}

static int begin_exec_now(struct thread *caller, const uint64_t a[3], bool is_spawn)
{
    struct vmspace *vs = caller->proc->vs;
    ebuf.used = 0;
    ebuf.argc = 0;
    ebuf.envc = 0;
    ebuf.depth = 0;
    ebuf.is_spawn = is_spawn;

    uint64_t path_u = a[0], argv_u = a[1], envp_u = a[2];
    if (is_spawn) {
        int err = vms_read(vs, a[0], &ebuf.sa, sizeof(ebuf.sa));
        if (err != 0) {
            return err;
        }
        uint32_t allowed = FASTIX_SPAWN_SETPGROUP | FASTIX_SPAWN_SETSIGDEF |
                           FASTIX_SPAWN_SETSIGMASK;
        if ((ebuf.sa.flags & ~allowed) != 0) {
            return -FASTIX_EINVAL;
        }
        path_u = ebuf.sa.path;
        argv_u = ebuf.sa.argv;
        envp_u = ebuf.sa.envp;
    }

    int err = vms_read_str(vs, path_u, ebuf.path, sizeof(ebuf.path));
    if (err == 0) {
        err = copy_str_vec(vs, argv_u, &ebuf, ebuf.argv, FASTIX_EXEC_MAX_ARGS, &ebuf.argc);
    }
    if (err == 0) {
        err = copy_str_vec(vs, envp_u, &ebuf, ebuf.envp, FASTIX_EXEC_MAX_ARGS, &ebuf.envc);
    }
    if (err != 0) {
        return err;
    }
    copy_cstr(ebuf.cur_path, sizeof(ebuf.cur_path), ebuf.path);
    err = vfslink_exec_load(caller, ebuf.cur_path);
    if (err != 0) {
        return err;
    }
    exec_busy = true;
    caller->park_kind = PARK_VFS;
    return 0;
}

static void kick_next_waiter(void)
{
    while (!exec_busy) {
        struct list_node *n = list_pop(&exec_waitq);
        if (n == NULL) {
            return;
        }
        struct thread *t = LIST_ENTRY(n, struct thread, exec_link);
        int err = begin_exec_now(t, t->exec_arg, t->exec_is_spawn);
        if (err != 0) {
            reply_parked(t, err);
        }
    }
}

static int start_common(struct thread *caller, const uint64_t a[3], bool is_spawn)
{
    if (exec_busy) {
        caller->exec_arg[0] = a[0];
        caller->exec_arg[1] = a[1];
        caller->exec_arg[2] = a[2];
        caller->exec_is_spawn = is_spawn;
        caller->park_kind = PARK_EXEC_WAIT;
        list_push_back(&exec_waitq, &caller->exec_link);
        return 0;
    }
    return begin_exec_now(caller, a, is_spawn);
}

int proc_execve_start(struct thread *caller, uint64_t path_u, uint64_t argv_u, uint64_t envp_u)
{
    uint64_t a[3] = { path_u, argv_u, envp_u };
    return start_common(caller, a, false);
}

int proc_posix_spawn_start(struct thread *caller, uint64_t args_u)
{
    uint64_t a[3] = { args_u, 0, 0 };
    return start_common(caller, a, true);
}

void exec_cancel_wait(struct thread *t)
{
    list_remove(&t->exec_link);
}

static int finish_execve(struct thread *caller, struct vmspace *vfsd_vs, uint64_t file_size,
                         uint32_t mode, uint32_t fuid, uint32_t fgid)
{
    struct proc *p = caller->proc;
    struct vmspace *new_vs = NULL;
    struct frame *new_ipcbuf = NULL;
    struct anon_shm *old_win = NULL;
    uint64_t entry = 0, sp = 0;

    uint32_t new_euid = p->euid, new_egid = p->egid;
    uint32_t secure = 0;
    if ((mode & FASTIX_S_ISUID) && new_euid != fuid) {
        new_euid = fuid;
        secure = 1;
    }
    if ((mode & FASTIX_S_ISGID) && new_egid != fgid) {
        new_egid = fgid;
        secure = 1;
    }

    int err = vms_create(&new_vs);
    if (err == 0 && p->vfork_parent_pid != 0) {
        err = frame_new(&new_ipcbuf);
    }
    struct frame *use_ipcbuf = new_ipcbuf != NULL ? new_ipcbuf : caller->ipcbuf;
    if (err == 0 && p->vfork_parent_pid != 0) {
        old_win = p->iowin;
        err = vms_shm_new(&p->iowin);
        if (err != 0) {
            p->iowin = old_win;
            old_win = NULL;
        }
    }
    if (err == 0) {
        err = proc_map_special_pages(p, new_vs, use_ipcbuf);
    }
    if (err == 0) {
        struct load_args la = {
            .src_vs = vfsd_vs,
            .src_base = FASTIX_VFSD_EXEC_BASE,
            .elf_size = (size_t)file_size,
            .argv = ebuf.argv,
            .envp = ebuf.envp,
            .random_seed = arch_read_counter() ^ p->pid,
            .uid = p->uid,
            .euid = new_euid,
            .gid = p->gid,
            .egid = new_egid,
            .secure = secure,
            .vdso_ehdr = FASTIX_VDSO_CODE_ADDR,
        };
        err = loader_load(new_vs, &la, &entry, &sp);
    }
    vfslink_exec_release();
    if (err != 0) {
        if (new_ipcbuf != NULL) {
            frame_put(new_ipcbuf);
        }
        if (old_win != NULL) {
            vms_shm_put(p->iowin);
            p->iowin = old_win;
        }
        vms_put(new_vs);
        return err;
    }

    /* Point of no return: discard parked execve reply and commit new image. */
    if (caller->park_reply != NULL) {
        reply_put(caller->park_reply);
        caller->park_reply = NULL;
    }
    caller->park_kind = PARK_NONE;

    (void)seL4_TCB_Suspend(caller->tcb.cap);
    proc_kill_other_threads(caller);
    if (new_ipcbuf != NULL) {
        frame_put(caller->ipcbuf);
        caller->ipcbuf = new_ipcbuf;
    }
    err = proc_tcb_set_space(p, caller, new_vs);
    if (err == 0) {
        err = kobj_sel4_err(seL4_TCB_SetIPCBuffer(caller->tcb.cap, FASTIX_IPCBUF_BASE,
                                                  caller->ipcbuf->cap));
    }
    if (err != 0) {
        vms_put(new_vs);
        proc_exit(p, FASTIX_W_SIGNALED(FASTIX_SIGKILL));
        return 0;
    }

    struct vmspace *old_vs = p->vs;
    p->vs = new_vs;
    p->did_exec = true;
    p->euid = new_euid;
    p->suid = new_euid;
    p->egid = new_egid;
    p->sgid = new_egid;
    proc_set_exec_meta(p, ebuf.cur_path, ebuf.argv);
    vms_put(old_vs);
    sig_on_exec(p, caller);
    timer_proc_cleanup(p);
    proc_sync_info(p);
    if (old_win != NULL) {
        vms_shm_put(old_win);
        err = vfslink_set_window(p);
    }
    proc_vfork_wake_parent(p);

    arch_regs_init_entry(&p->start_regs, entry, sp, 0);
    if (err != 0 || vfslink_exec(p) != 0) {
        proc_exit(p, FASTIX_W_SIGNALED(FASTIX_SIGKILL));
    }
    return 0;
}

static int finish_spawn(struct thread *caller, struct vmspace *vfsd_vs, uint64_t file_size,
                        uint32_t mode, uint32_t fuid, uint32_t fgid)
{
    struct proc *parent = caller->proc;
    struct proc *child = NULL;
    int err = proc_create_empty(parent, parent->pid, &child);
    if (err != 0) {
        vfslink_exec_release();
        return err;
    }
    if (ebuf.sa.flags & FASTIX_SPAWN_SETPGROUP) {
        err = proc_setpgid(parent, child->pid, ebuf.sa.pgroup);
        if (err != 0) {
            vfslink_exec_release();
            proc_discard(child);
            return err;
        }
    }
    sig_thread_init(child->main_thread, caller);
    if (ebuf.sa.flags & FASTIX_SPAWN_SETSIGMASK) {
        uint64_t uncatch = fastix_sig_bit(FASTIX_SIGKILL) | fastix_sig_bit(FASTIX_SIGSTOP);
        child->main_thread->sigmask = ebuf.sa.sigmask & ~uncatch;
    }
    if (ebuf.sa.flags & FASTIX_SPAWN_SETSIGDEF) {
        for (int s = 1; s < FASTIX_NSIG; s++) {
            if (ebuf.sa.sigdefault & fastix_sig_bit(s)) {
                child->sigact[s] = (struct fastix_sigaction){ 0 };
            }
        }
    }
    sig_on_exec(child, child->main_thread);

    uint32_t secure = 0;
    if ((mode & FASTIX_S_ISUID) && child->euid != fuid) {
        child->euid = fuid;
        child->suid = fuid;
        secure = 1;
    }
    if ((mode & FASTIX_S_ISGID) && child->egid != fgid) {
        child->egid = fgid;
        child->sgid = fgid;
        secure = 1;
    }
    if (secure != 0) {
        proc_sync_info(child);
    }

    struct load_args la = {
        .src_vs = vfsd_vs,
        .src_base = FASTIX_VFSD_EXEC_BASE,
        .elf_size = (size_t)file_size,
        .argv = ebuf.argv,
        .envp = ebuf.envp,
        .random_seed = arch_read_counter() ^ child->pid,
        .uid = child->uid,
        .euid = child->euid,
        .gid = child->gid,
        .egid = child->egid,
        .secure = secure,
        .vdso_ehdr = FASTIX_VDSO_CODE_ADDR,
    };
    uint64_t entry = 0, sp = 0;
    err = loader_load(child->vs, &la, &entry, &sp);
    vfslink_exec_release();
    if (err == 0) {
        child->did_exec = true;
        proc_set_exec_meta(child, ebuf.cur_path, ebuf.argv);
        arch_regs_init_entry(&child->start_regs, entry, sp, 0);
        err = vfslink_new(child, parent, caller, true);
    }
    if (err != 0) {
        proc_discard(child);
    }
    return err;
}

void exec_load_complete(uint32_t pid, uint32_t tid, int64_t result, uint64_t file_size,
                        uint32_t mode, uint32_t uid, uint32_t gid, struct vmspace *vfsd_vs)
{
    struct proc *p = proc_get(pid);
    struct thread *t = (p != NULL && !p->zombie) ? proc_find_thread(p, tid) : NULL;
    if (t == NULL || t->park_kind != PARK_VFS) {
        vfslink_exec_release();
        exec_busy = false;
        kick_next_waiter();
        return;
    }
    if (result < 0) {
        vfslink_exec_release();
        reply_parked(t, result);
        exec_busy = false;
        kick_next_waiter();
        return;
    }

    /* Check for #! shebang script before trying to load as ELF. */
    uint8_t peek[SHEBANG_PEEK];
    size_t peek_len = file_size < sizeof(peek) ? (size_t)file_size : sizeof(peek);
    int err = peek_len > 0 ? vms_read(vfsd_vs, FASTIX_VFSD_EXEC_BASE, peek, peek_len) : 0;
    if (err == 0) {
        char interp[FASTIX_PATH_MAX];
        char opt_arg[256];
        int sb = loader_parse_shebang(peek, peek_len, interp, sizeof(interp), opt_arg,
                                      sizeof(opt_arg));
        if (sb < 0) {
            err = sb;
        } else if (sb == 1) {
            vfslink_exec_release();
            if (ebuf.depth >= FASTIX_SHEBANG_MAX_DEPTH) {
                err = -FASTIX_ELOOP;
            } else {
                ebuf.depth++;
                err = prepend_shebang(&ebuf, interp, opt_arg, ebuf.cur_path);
                if (err == 0) {
                    copy_cstr(ebuf.cur_path, sizeof(ebuf.cur_path), ebuf.argv[0]);
                    err = vfslink_exec_load(t, ebuf.cur_path);
                }
                if (err == 0) {
                    return; /* another EXEC_LOAD is in flight for the interpreter */
                }
            }
            reply_parked(t, err);
            exec_busy = false;
            kick_next_waiter();
            return;
        }
    }
    if (err != 0) {
        vfslink_exec_release();
        reply_parked(t, err);
        exec_busy = false;
        kick_next_waiter();
        return;
    }

    err = ebuf.is_spawn ? finish_spawn(t, vfsd_vs, file_size, mode, uid, gid)
                        : finish_execve(t, vfsd_vs, file_size, mode, uid, gid);
    if (err != 0) {
        reply_parked(t, err);
    }
    exec_busy = false;
    kick_next_waiter();
}
