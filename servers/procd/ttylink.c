/* ttylink.c - procd's side of the ttyd link (see ttylink.h, docs/adr/0013-ttyd.md). */
#include <stdbool.h>
#include <stdint.h>

#include <arch/regs.h>
#include <fastix/config.h>
#include <fastix/cspace.h>
#include <fastix/dev_proto.h>
#include <fastix/errno.h>
#include <fastix/mman.h>
#include <fastix/poll_abi.h>
#include <fastix/signal_abi.h>
#include <fastix/tty_proto.h>
#include <fastix/vfs_proto.h>
#include <libos/mem.h>
#include <sel4/sel4.h>

#include "cspace.h"
#include "devboot.h"
#include "frame.h"
#include "kobj.h"
#include "loader.h"
#include "netlink.h"
#include "proc.h"
#include "proc_internal.h"
#include "server.h"
#include "signal.h"
#include "timer.h"
#include "ttylink.h"
#include "vdso.h"
#include "vfslink.h"
#include "vmspace.h"

extern const uint8_t fastix_image_ttyd_start[], fastix_image_ttyd_end[];

#define CANCEL_Q_CAP 64u
#define EXIT_SID_CAP 32u

static struct proc *ttyd;
static struct kobj service_ep, wake_ntfn, ttyd_reply;
static struct kobj waiter_replies[FASTIX_TTYD_MAX_WAITERS];
static seL4_CPtr wake_cancel_cap, wake_timer_cap;

static uint64_t cancel_q[CANCEL_Q_CAP];
static uint32_t cancel_head, cancel_tail, cancel_len;
static uint32_t exit_sid_q[EXIT_SID_CAP];
static uint32_t exit_sid_head, exit_sid_tail, exit_sid_len;
static uint64_t tty_timer_deadline;

int ttylink_init(void)
{
    int err = kobj_alloc(seL4_EndpointObject, 0, &service_ep);
    if (err == 0) {
        err = kobj_alloc(seL4_NotificationObject, 0, &wake_ntfn);
    }
    if (err == 0) {
        err = kobj_slot_get(&wake_cancel_cap);
    }
    if (err == 0) {
        err = kobj_slot_get(&wake_timer_cap);
    }
    if (err == 0) {
        err = kobj_sel4_err(seL4_CNode_Mint(cspace_root(), wake_cancel_cap, seL4_WordBits,
                                            cspace_root(), wake_ntfn.cap, seL4_WordBits,
                                            seL4_CanWrite, FASTIX_TTYD_WAKE_CANCEL));
    }
    if (err == 0) {
        err = kobj_sel4_err(seL4_CNode_Mint(cspace_root(), wake_timer_cap, seL4_WordBits,
                                            cspace_root(), wake_ntfn.cap, seL4_WordBits,
                                            seL4_CanWrite, FASTIX_TTYD_WAKE_TIMER));
    }
    return err;
}

seL4_CPtr ttylink_service_ep(void)
{
    return service_ep.cap;
}

int ttylink_mint_vfs_wake(seL4_CPtr vfsd_cnode)
{
    return kobj_sel4_err(seL4_CNode_Mint(vfsd_cnode, FASTIX_CAP_TTYD_EP, FASTIX_ROOT_CNODE_BITS,
                                         cspace_root(), wake_ntfn.cap, seL4_WordBits, seL4_CanWrite,
                                         FASTIX_TTYD_WAKE_VFS));
}

int ttylink_map_client(uint32_t slot, struct anon_shm *win, struct frame *info, struct frame *fdexp)
{
    if (ttyd == NULL) {
        return 0;
    }
    uint32_t rw = FASTIX_PROT_READ | FASTIX_PROT_WRITE;
    int err = vms_add_special_shm(ttyd->vs, fastix_vfsd_client_addr(slot, FASTIX_VFSD_WIN_OFF),
                                  FASTIX_IOWIN_REGION, rw, win);
    if (err == 0) {
        err = vms_add_special(ttyd->vs, fastix_vfsd_client_addr(slot, FASTIX_VFSD_INFO_OFF), info,
                              FASTIX_PROT_READ);
    }
    if (err == 0) {
        err = vms_add_special(ttyd->vs, fastix_vfsd_client_addr(slot, FASTIX_VFSD_FDEXP_OFF), fdexp,
                              FASTIX_PROT_READ);
    }
    if (err != 0) {
        vms_remove_special(ttyd->vs, fastix_vfsd_client_addr(slot, 0), FASTIX_VFSD_CLIENT_STRIDE);
    }
    return err;
}

int ttylink_set_window(uint32_t slot, struct anon_shm *win)
{
    if (ttyd == NULL) {
        return 0;
    }
    uint64_t addr = fastix_vfsd_client_addr(slot, FASTIX_VFSD_WIN_OFF);
    vms_remove_special(ttyd->vs, addr, FASTIX_IOWIN_REGION);
    return vms_add_special_shm(ttyd->vs, addr, FASTIX_IOWIN_REGION,
                               FASTIX_PROT_READ | FASTIX_PROT_WRITE, win);
}

void ttylink_unmap_client(uint32_t slot)
{
    if (ttyd != NULL) {
        vms_remove_special(ttyd->vs, fastix_vfsd_client_addr(slot, 0), FASTIX_VFSD_CLIENT_STRIDE);
    }
}

void ttylink_cancel_waiter(uint32_t pid, uint32_t tid)
{
    if (ttyd == NULL || pid == 0) {
        return;
    }
    uint64_t key = ((uint64_t)pid << 32) | (uint64_t)tid;
    if (cancel_len < CANCEL_Q_CAP) {
        cancel_q[cancel_head] = key;
        cancel_head = (cancel_head + 1u) % CANCEL_Q_CAP;
        cancel_len++;
    }
    seL4_Signal(wake_cancel_cap);
}

void ttylink_note_proc_exit(uint32_t pid, uint32_t exited_sid)
{
    if (ttyd == NULL) {
        return;
    }
    /* tid == 0 means "cancel any waiter belonging to pid". */
    ttylink_cancel_waiter(pid, 0);
    if (exited_sid != 0 && exit_sid_len < EXIT_SID_CAP) {
        exit_sid_q[exit_sid_head] = exited_sid;
        exit_sid_head = (exit_sid_head + 1u) % EXIT_SID_CAP;
        exit_sid_len++;
        seL4_Signal(wake_cancel_cap);
    }
}

void ttylink_tick(void)
{
    if (tty_timer_deadline == 0) {
        return;
    }
    if (vdso_mono_ns() >= tty_timer_deadline) {
        tty_timer_deadline = 0;
        timer_external_dec();
        seL4_Signal(wake_timer_cap);
    }
}

static int64_t srv_signal_pgid(uint32_t pgid, int sig)
{
    if (pgid == 0 || sig <= 0 || sig >= FASTIX_NSIG) {
        return -FASTIX_EINVAL;
    }
    struct fastix_siginfo si;
    memset(&si, 0, sizeof(si));
    si.si_signo = sig;
    si.si_code = FASTIX_SI_KERNEL;
    for (unsigned i = 0; i < FASTIX_MAX_PROCS; i++) {
        struct proc *p = proc_table_at(i);
        if (p != NULL && !p->zombie && !p->is_server && p->pgid == pgid) {
            (void)sig_send_proc(p, sig, &si);
        }
    }
    return 0;
}

static int64_t srv_pgid_in_sid(uint32_t pgid, uint32_t sid)
{
    if (pgid == 0 || sid == 0) {
        return 0;
    }
    for (unsigned i = 0; i < FASTIX_MAX_PROCS; i++) {
        const struct proc *p = proc_table_at(i);
        if (p != NULL && !p->is_server && p->pgid == pgid && p->sid == sid) {
            return 1;
        }
    }
    return 0;
}

static void srv_set_timer(uint64_t deadline)
{
    bool was = tty_timer_deadline != 0;
    bool now = deadline != 0;
    tty_timer_deadline = deadline;
    if (!was && now) {
        timer_external_inc();
    } else if (was && !now) {
        timer_external_dec();
    }
}

static int install_console_driver(seL4_MessageInfo_t info)
{
    if (seL4_MessageInfo_get_length(info) != 1) {
        return -FASTIX_EINVAL;
    }
    seL4_Word kind = seL4_GetMR(0);
    if (kind != FASTIX_DRV_UART && kind != FASTIX_DRV_GPU && kind != FASTIX_DRV_KBD) {
        return -FASTIX_EPERM;
    }
    return devboot_install_drv_ep(ttyd, (uint32_t)kind);
}

void ttylink_handle_server_msg(seL4_MessageInfo_t info, unsigned *nret)
{
    int64_t rc = 0;
    switch (seL4_MessageInfo_get_label(info)) {
    case FASTIX_SRV_GET_DRV_EP:
        rc = install_console_driver(info);
        break;
    case FASTIX_SRV_TTY_SIGNAL_PGID:
        rc = srv_signal_pgid((uint32_t)seL4_GetMR(0), (int)seL4_GetMR(1));
        break;
    case FASTIX_SRV_TTY_PGID_IN_SID:
        rc = srv_pgid_in_sid((uint32_t)seL4_GetMR(0), (uint32_t)seL4_GetMR(1));
        break;
    case FASTIX_SRV_TTY_PULL_CANCEL: {
        unsigned n = 0;
        while (n < 3u && cancel_len > 0) {
            seL4_SetMR((int)(1u + n), cancel_q[cancel_tail]);
            cancel_tail = (cancel_tail + 1u) % CANCEL_Q_CAP;
            cancel_len--;
            n++;
        }
        seL4_SetMR(0, n);
        *nret = 1u + n;
        return;
    }
    case FASTIX_SRV_TTY_PROCD_EXIT_SID: {
        unsigned n = 0;
        while (n < 4u && exit_sid_len > 0) {
            seL4_SetMR((int)(1u + n), exit_sid_q[exit_sid_tail]);
            exit_sid_tail = (exit_sid_tail + 1u) % EXIT_SID_CAP;
            exit_sid_len--;
            n++;
        }
        seL4_SetMR(0, n);
        *nret = 1u + n;
        return;
    }
    case FASTIX_SRV_TTY_SET_TIMER:
        srv_set_timer(seL4_GetMR(0));
        break;
    default:
        rc = -FASTIX_ENOSYS;
        break;
    }
    seL4_SetMR(0, (seL4_Word)rc);
    *nret = 1;
}

static int ttyd_waiter_replies(struct proc *p)
{
    for (uint32_t i = 0; i < FASTIX_TTYD_MAX_WAITERS; i++) {
        int err = kobj_alloc(seL4_ReplyObject, 0, &waiter_replies[i]);
        if (err != 0) {
            return err;
        }
        err = kobj_sel4_err(seL4_CNode_Copy(p->cnode.cap, FASTIX_CAP_RINGS_L1_FIRST + i,
                                            FASTIX_ROOT_CNODE_BITS, cspace_root(),
                                            waiter_replies[i].cap, seL4_WordBits, seL4_AllRights));
        if (err != 0) {
            return err;
        }
    }
    return 0;
}

static int ttyd_caps(struct proc *p)
{
    uint64_t srv_badge = fastix_badge_make(FASTIX_BADGE_SERVER, FASTIX_SRVID_TTYD, 0, 0);
    int err = kobj_alloc(seL4_ReplyObject, 0, &ttyd_reply);
    if (err != 0) {
        return err;
    }
    seL4_Error e = seL4_CNode_Copy(p->cnode.cap, FASTIX_CAP_SERVER_EP, FASTIX_ROOT_CNODE_BITS,
                                   cspace_root(), service_ep.cap, seL4_WordBits, seL4_AllRights);
    if (e == seL4_NoError) {
        e = seL4_CNode_Copy(p->cnode.cap, FASTIX_CAP_SERVER_REPLY, FASTIX_ROOT_CNODE_BITS,
                            cspace_root(), ttyd_reply.cap, seL4_WordBits, seL4_AllRights);
    }
    if (e == seL4_NoError) {
        e = seL4_CNode_Mint(p->cnode.cap, FASTIX_CAP_SERVER_PROCD, FASTIX_ROOT_CNODE_BITS,
                            cspace_root(), server_endpoint(), seL4_WordBits, CLIENT_EP_RIGHTS,
                            srv_badge);
    }
    if (e == seL4_NoError) {
        e = seL4_CNode_Mint(p->cnode.cap, FASTIX_CAP_VFSD_EP, FASTIX_ROOT_CNODE_BITS, cspace_root(),
                            vfslink_service_ep(), seL4_WordBits, CLIENT_EP_RIGHTS, srv_badge);
    }
    if (e == seL4_NoError) {
        e = seL4_CNode_Mint(p->cnode.cap, FASTIX_CAP_MAIN_NTFN, FASTIX_ROOT_CNODE_BITS,
                            cspace_root(), wake_ntfn.cap, seL4_WordBits, seL4_CanWrite,
                            FASTIX_TTYD_WAKE_UART);
    }
    if (e == seL4_NoError) {
        e = seL4_TCB_BindNotification(p->main_thread->tcb.cap, wake_ntfn.cap);
    }
    if (e == seL4_NoError) {
        e = seL4_TCB_SetPriority(p->main_thread->tcb.cap, seL4_CapInitThreadTCB, FASTIX_VFSD_PRIO);
    }
    err = kobj_sel4_err(e);
    if (err == 0) {
        err = netlink_mint_tty_wake(p->cnode.cap);
    }
    return err == 0 ? ttyd_waiter_replies(p) : err;
}

int ttylink_start(void)
{
    const char *argv[] = { "ttyd", NULL };
    const char *envp[] = { NULL };
    struct load_args la = {
        .elf = fastix_image_ttyd_start,
        .elf_size = (size_t)(fastix_image_ttyd_end - fastix_image_ttyd_start),
        .argv = argv,
        .envp = envp,
        .vdso_ehdr = FASTIX_VDSO_CODE_ADDR,
    };
    struct proc *p;
    uint64_t entry = 0, sp = 0;
    int err = proc_create_empty(NULL, 0, &p);
    if (err != 0) {
        return err;
    }
    p->is_server = true;
    proc_set_exec_meta(p, "/sbin/ttyd", argv);
    err = loader_load(p->vs, &la, &entry, &sp);
    if (err == 0 && netlink_tty_ready_frame() != NULL) {
        err = vms_add_special(p->vs, FASTIX_TTY_READY_VADDR, netlink_tty_ready_frame(),
                              FASTIX_PROT_READ | FASTIX_PROT_WRITE);
    }
    if (err == 0) {
        err = ttyd_caps(p);
    }
    if (err == 0) {
        ttyd = p;
        arch_regs_init_entry(&p->start_regs, entry, sp, 0);
        err = proc_thread_start(p->main_thread, &p->start_regs);
    }
    if (err != 0) {
        ttyd = NULL;
        proc_discard(p);
    }
    return err;
}
