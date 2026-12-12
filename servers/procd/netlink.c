/* netlink.c - procd's side of the netd link (see netlink.h, AGENTS.md 6.3 F, 14.5). */
#include <stdbool.h>
#include <stdint.h>

#include <arch/regs.h>
#include <fastix/config.h>
#include <fastix/cspace.h>
#include <fastix/dev_proto.h>
#include <fastix/errno.h>
#include <fastix/mman.h>
#include <fastix/net_proto.h>
#include <fastix/poll_abi.h>
#include <fastix/signal_abi.h>
#include <fastix/vfs_proto.h>
#include <libos/mem.h>
#include <sel4/sel4.h>

#include "cspace.h"
#include "devboot.h"
#include "frame.h"
#include "kobj.h"
#include "loader.h"
#include "netlink.h"
#include "pipe.h"
#include "proc.h"
#include "proc_internal.h"
#include "server.h"
#include "signal.h"
#include "timer.h"
#include "vdso.h"
#include "vfslink.h"
#include "vmspace.h"

extern const uint8_t fastix_image_netd_start[], fastix_image_netd_end[];

#define CANCEL_Q_CAP 64u

static struct proc *netd;
static struct kobj service_ep, wake_ntfn, netd_reply;
static struct kobj waiter_replies[FASTIX_NETD_MAX_WAITERS];
static seL4_CPtr wake_cancel_cap, wake_timer_cap, wake_procd_cap;
static struct frame *tty_ready_frame;
static bool procd_poll_armed;

static uint64_t cancel_q[CANCEL_Q_CAP];
static uint32_t cancel_head, cancel_tail, cancel_len;
static bool cancel_all; /* cancel_q overflowed: netd makes every waiter repeat its call */
static uint64_t net_timer_deadline;

static int mint_wake_cap(seL4_CPtr *out, uint64_t badge)
{
    int err = kobj_slot_get(out);
    if (err == 0) {
        err = kobj_sel4_err(seL4_CNode_Mint(cspace_root(), *out, seL4_WordBits, cspace_root(),
                                            wake_ntfn.cap, seL4_WordBits, seL4_CanWrite, badge));
    }
    return err;
}

int netlink_init(void)
{
    int err = kobj_alloc(seL4_EndpointObject, 0, &service_ep);
    if (err == 0) {
        err = kobj_alloc(seL4_NotificationObject, 0, &wake_ntfn);
    }
    if (err == 0) {
        err = frame_new(&tty_ready_frame);
    }
    if (err == 0) {
        err = mint_wake_cap(&wake_cancel_cap, FASTIX_NETD_WAKE_CANCEL);
    }
    if (err == 0) {
        err = mint_wake_cap(&wake_timer_cap, FASTIX_NETD_WAKE_TIMER);
    }
    if (err == 0) {
        err = mint_wake_cap(&wake_procd_cap, FASTIX_NETD_WAKE_PROCD);
    }
    return err;
}

seL4_CPtr netlink_service_ep(void)
{
    return service_ep.cap;
}

int netlink_mint_vfs_wake(seL4_CPtr vfsd_cnode)
{
    return kobj_sel4_err(seL4_CNode_Mint(vfsd_cnode, FASTIX_CAP_NETD_EP, FASTIX_ROOT_CNODE_BITS,
                                         cspace_root(), wake_ntfn.cap, seL4_WordBits, seL4_CanWrite,
                                         FASTIX_NETD_WAKE_VFS));
}

int netlink_mint_tty_wake(seL4_CPtr ttyd_cnode)
{
    return kobj_sel4_err(seL4_CNode_Mint(ttyd_cnode, FASTIX_CAP_NETD_EP, FASTIX_ROOT_CNODE_BITS,
                                         cspace_root(), wake_ntfn.cap, seL4_WordBits, seL4_CanWrite,
                                         FASTIX_NETD_WAKE_TTY));
}

struct frame *netlink_tty_ready_frame(void)
{
    return tty_ready_frame;
}

int netlink_map_client(uint32_t slot, struct anon_shm *win, struct frame *info, struct frame *fdexp)
{
    if (netd == NULL) {
        return 0;
    }
    uint32_t rw = FASTIX_PROT_READ | FASTIX_PROT_WRITE;
    int err = vms_add_special_shm(netd->vs, fastix_vfsd_client_addr(slot, FASTIX_VFSD_WIN_OFF),
                                  FASTIX_IOWIN_REGION, rw, win);
    if (err == 0) {
        err = vms_add_special(netd->vs, fastix_vfsd_client_addr(slot, FASTIX_VFSD_INFO_OFF), info,
                              FASTIX_PROT_READ);
    }
    if (err == 0) {
        err = vms_add_special(netd->vs, fastix_vfsd_client_addr(slot, FASTIX_VFSD_FDEXP_OFF), fdexp,
                              FASTIX_PROT_READ);
    }
    if (err != 0) {
        vms_remove_special(netd->vs, fastix_vfsd_client_addr(slot, 0), FASTIX_VFSD_CLIENT_STRIDE);
    }
    return err;
}

int netlink_set_window(uint32_t slot, struct anon_shm *win)
{
    if (netd == NULL) {
        return 0;
    }
    uint64_t addr = fastix_vfsd_client_addr(slot, FASTIX_VFSD_WIN_OFF);
    vms_remove_special(netd->vs, addr, FASTIX_IOWIN_REGION);
    return vms_add_special_shm(netd->vs, addr, FASTIX_IOWIN_REGION,
                               FASTIX_PROT_READ | FASTIX_PROT_WRITE, win);
}

void netlink_unmap_client(uint32_t slot)
{
    if (netd != NULL) {
        vms_remove_special(netd->vs, fastix_vfsd_client_addr(slot, 0), FASTIX_VFSD_CLIENT_STRIDE);
    }
}

void netlink_cancel_waiter(uint32_t pid, uint32_t tid)
{
    if (netd == NULL || pid == 0) {
        return;
    }
    uint64_t key = ((uint64_t)pid << 32) | (uint64_t)tid;
    if (cancel_len < CANCEL_Q_CAP) {
        cancel_q[cancel_head] = key;
        cancel_head = (cancel_head + 1u) % CANCEL_Q_CAP;
        cancel_len++;
    } else {
        cancel_all = true;
    }
    seL4_Signal(wake_cancel_cap);
}

void netlink_note_proc_exit(uint32_t pid)
{
    if (netd != NULL) {
        netlink_cancel_waiter(pid, 0);
    }
}

void netlink_signal_procd_wake(void)
{
    if (netd != NULL && procd_poll_armed) {
        procd_poll_armed = false;
        seL4_Signal(wake_procd_cap);
    }
}

void netlink_tick(void)
{
    if (net_timer_deadline == 0) {
        return;
    }
    if (vdso_mono_ns() >= net_timer_deadline) {
        net_timer_deadline = 0;
        timer_external_dec();
        seL4_Signal(wake_timer_cap);
    }
}

/* netd names a thread by tid_slot + 1. */
static struct thread *find_slot_thread(struct proc *p, uint32_t tid)
{
    struct list_node *n;
    LIST_FOREACH(n, &p->threads)
    {
        struct thread *t = LIST_ENTRY(n, struct thread, link);
        if (!t->exited && t->tid_slot + 1u == tid) {
            return t;
        }
    }
    return NULL;
}

/*
 * netd asks this right before it parks a caller. A signal that came before is seen here; one that
 * comes later finds the parked caller through the cancel queue. Neither can be lost in between.
 */
static int64_t srv_sig_pending(uint32_t pid, uint32_t tid)
{
    struct proc *p = proc_get(pid);
    const struct thread *t = p != NULL && !p->zombie ? find_slot_thread(p, tid) : NULL;
    return t == NULL || sig_must_interrupt(t) ? 1 : 0;
}

static unsigned srv_poll_cancel(void)
{
    unsigned n = 0;
    if (cancel_all) {
        cancel_all = false;
        seL4_SetMR(1, 0); /* key 0: every waiter */
        n = 1;
    }
    while (n < 4u && cancel_len > 0) {
        seL4_SetMR((int)(1u + n), cancel_q[cancel_tail]);
        cancel_tail = (cancel_tail + 1u) % CANCEL_Q_CAP;
        cancel_len--;
        n++;
    }
    seL4_SetMR(0, n);
    return 1u + n;
}

static int64_t srv_signal_pid(uint32_t pid, int sig, uint32_t tid)
{
    if (pid == 0 || sig <= 0 || sig >= FASTIX_NSIG) {
        return -FASTIX_EINVAL;
    }
    struct proc *p = proc_get(pid);
    if (p == NULL || p->zombie || p->is_server) {
        return -FASTIX_ESRCH;
    }
    struct fastix_siginfo si;
    memset(&si, 0, sizeof(si));
    si.si_signo = sig;
    si.si_code = FASTIX_SI_USER;
    if (tid != 0) {
        struct thread *t = find_slot_thread(p, tid);
        if (t != NULL) {
            return sig_send_thread(t, sig, &si);
        }
    }
    return sig_send_proc(p, sig, &si);
}

static void srv_set_timer(uint64_t deadline)
{
    bool was = net_timer_deadline != 0;
    bool now = deadline != 0;
    net_timer_deadline = deadline;
    if (!was && now) {
        timer_external_inc();
    } else if (was && !now) {
        timer_external_dec();
    }
}

void netlink_handle_server_msg(seL4_MessageInfo_t info, unsigned *nret)
{
    int64_t rc = 0;
    switch (seL4_MessageInfo_get_label(info)) {
    case FASTIX_SRV_GET_DRV_EP:
        rc = (seL4_GetMR(0) == FASTIX_DRV_NET) ? devboot_install_drv_ep(netd, FASTIX_DRV_NET)
                                               : -FASTIX_EPERM;
        break;
    case FASTIX_SRV_NET_SIGNAL_PID:
        rc = srv_signal_pid((uint32_t)seL4_GetMR(0), (int)seL4_GetMR(1), (uint32_t)seL4_GetMR(2));
        break;
    case FASTIX_SRV_NET_SIG_PENDING:
        rc = srv_sig_pending((uint32_t)seL4_GetMR(0), (uint32_t)seL4_GetMR(1));
        break;
    case FASTIX_SRV_NET_POLL_CANCEL:
        *nret = srv_poll_cancel();
        return;
    case FASTIX_SRV_NET_SET_TIMER:
        srv_set_timer(seL4_GetMR(0));
        break;
    case FASTIX_SRV_NET_POLL_PROCD: {
        uint32_t pid = (uint32_t)seL4_GetMR(0);
        uint32_t o[4] = { (uint32_t)seL4_GetMR(1), (uint32_t)seL4_GetMR(2), (uint32_t)seL4_GetMR(3),
                          (uint32_t)seL4_GetMR(4) };
        struct proc *p = proc_get(pid);
        procd_poll_armed = true;
        for (unsigned i = 0; i < 4u; i++) {
            seL4_SetMR((int)i, o[i] != 0 ? pipe_poll_obj(p, o[i]) : 0u);
        }
        *nret = 4;
        return;
    }
    default:
        rc = -FASTIX_ENOSYS;
        break;
    }
    seL4_SetMR(0, (seL4_Word)rc);
    *nret = 1;
}

static int netd_waiter_replies(struct proc *p)
{
    for (uint32_t i = 0; i < FASTIX_NETD_MAX_WAITERS; i++) {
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

static int netd_caps(struct proc *p)
{
    uint64_t srv_badge = fastix_badge_make(FASTIX_BADGE_SERVER, FASTIX_SRVID_NETD, 0, 0);
    int err = kobj_alloc(seL4_ReplyObject, 0, &netd_reply);
    if (err != 0) {
        return err;
    }
    seL4_Error e = seL4_CNode_Copy(p->cnode.cap, FASTIX_CAP_SERVER_EP, FASTIX_ROOT_CNODE_BITS,
                                   cspace_root(), service_ep.cap, seL4_WordBits, seL4_AllRights);
    if (e == seL4_NoError) {
        e = seL4_CNode_Copy(p->cnode.cap, FASTIX_CAP_SERVER_REPLY, FASTIX_ROOT_CNODE_BITS,
                            cspace_root(), netd_reply.cap, seL4_WordBits, seL4_AllRights);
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
                            FASTIX_NETD_WAKE_NET);
    }
    if (e == seL4_NoError) {
        e = seL4_TCB_BindNotification(p->main_thread->tcb.cap, wake_ntfn.cap);
    }
    if (e == seL4_NoError) {
        e = seL4_TCB_SetPriority(p->main_thread->tcb.cap, seL4_CapInitThreadTCB, FASTIX_VFSD_PRIO);
    }
    err = kobj_sel4_err(e);
    return err == 0 ? netd_waiter_replies(p) : err;
}

int netlink_start(void)
{
    const char *argv[] = { "netd", NULL };
    const char *envp[] = { NULL };
    struct load_args la = {
        .elf = fastix_image_netd_start,
        .elf_size = (size_t)(fastix_image_netd_end - fastix_image_netd_start),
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
    proc_set_exec_meta(p, "/sbin/netd", argv);
    err = loader_load(p->vs, &la, &entry, &sp);
    if (err == 0 && tty_ready_frame != NULL) {
        err = vms_add_special(p->vs, FASTIX_TTY_READY_VADDR, tty_ready_frame, FASTIX_PROT_READ);
    }
    if (err == 0) {
        err = netd_caps(p);
    }
    if (err == 0) {
        netd = p;
        arch_regs_init_entry(&p->start_regs, entry, sp, 0);
        err = proc_thread_start(p->main_thread, &p->start_regs);
    }
    if (err != 0) {
        netd = NULL;
        proc_discard(p);
    }
    return err;
}
