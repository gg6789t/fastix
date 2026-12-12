/*
 * main.c - ttyd entry, downward IPC wrappers, MCS waiter pool, and event loop
 * (Rank 40; AGENTS.md 6.3 E, 14.5; docs/adr/0013-ttyd.md).
 */
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix/cspace.h>
#include <fastix/dev_proto.h>
#include <fastix/errno.h>
#include <fastix/tty_proto.h>
#include <fastix/vdso.h>
#include <fastix/vfs_proto.h>
#include <fastix_sys/sys.h>
#include <libos/mem.h>
#include <sel4/sel4.h>

#include "keyboard.h"
#include "tty.h"

#define VTIME_UNIT_NS 100000000ULL

struct tty_waiter {
    bool used;
    bool is_write;
    bool is_master;
    uint32_t tty_idx;
    uint32_t pid;
    uint32_t tid;
    uint64_t deadline_ns;
    seL4_CPtr reply_cap;
};

static struct tty_waiter waiters[FASTIX_TTYD_MAX_WAITERS];
static seL4_CPtr free_replies[FASTIX_TTYD_MAX_WAITERS];
static uint32_t n_free_replies;
static seL4_CPtr cur_reply;
static uint64_t armed_timer_ns;
static bool have_uart, have_gpu, have_keyboard;
static unsigned visible;
static struct keyboard keyboard_state;

/* ---- client shared-memory views (same layout as vfsd) ---- */

void *ttyd_uptr(uint32_t slot, uint64_t uaddr, size_t len)
{
    if (slot >= FASTIX_VFS_MAX_CLIENTS || uaddr < FASTIX_IOWIN_BASE || len > FASTIX_IOWIN_REGION ||
        uaddr - FASTIX_IOWIN_BASE > FASTIX_IOWIN_REGION - len) {
        return NULL;
    }
    return (void *)(uintptr_t)(fastix_vfsd_client_addr(slot, FASTIX_VFSD_WIN_OFF) +
                               (uaddr - FASTIX_IOWIN_BASE));
}

struct tty_procinfo ttyd_read_procinfo(uint32_t slot)
{
    const struct fastix_procinfo *pi =
        (const struct fastix_procinfo *)(uintptr_t)fastix_vfsd_client_addr(slot,
                                                                           FASTIX_VFSD_INFO_OFF);
    for (;;) {
        uint32_t s1 = atomic_load_explicit(&pi->seq, memory_order_acquire);
        struct tty_procinfo r = { pi->pid, pi->pgid, pi->sid, pi->euid };
        atomic_thread_fence(memory_order_acquire);
        if ((s1 & 1u) == 0 && atomic_load_explicit(&pi->seq, memory_order_relaxed) == s1) {
            return r;
        }
    }
}

uint32_t ttyd_read_fdexp(uint32_t slot, int64_t fd)
{
    if (slot >= FASTIX_VFS_MAX_CLIENTS || fd < 0 || fd >= FASTIX_DEFAULT_NOFILE) {
        return 0;
    }
    const uint32_t *tab =
        (const uint32_t *)(uintptr_t)fastix_vfsd_client_addr(slot, FASTIX_VFSD_FDEXP_OFF);
    return __atomic_load_n(&tab[fd], __ATOMIC_ACQUIRE);
}

/* ---- downward IPC (Rank 40 -> Rank 30 vfsd, Rank 20 uart_pl011, Rank 10 procd) ---- */

static int64_t procd_call(uint64_t label, unsigned n, const uint64_t *mr)
{
    for (unsigned i = 0; i < n; i++) {
        seL4_SetMR((int)i, mr[i]);
    }
    (void)seL4_Call(fastix_cptr_l1(FASTIX_CAP_SERVER_PROCD), seL4_MessageInfo_new(label, 0, 0, n));
    return (int64_t)seL4_GetMR(0);
}

static int64_t vfsd_call(uint64_t label, unsigned n, const uint64_t *mr)
{
    for (unsigned i = 0; i < n; i++) {
        seL4_SetMR((int)i, mr[i]);
    }
    (void)seL4_Call(fastix_cptr_l1(FASTIX_CAP_VFSD_EP), seL4_MessageInfo_new(label, 0, 0, n));
    return (int64_t)seL4_GetMR(0);
}

int64_t ttyd_vfs_install(uint32_t slot, uint32_t pid, uint32_t tty_obj, uint32_t flags)
{
    uint64_t mr[4] = { slot, pid, tty_obj, flags };
    return vfsd_call(FASTIX_VFS_TTYD_INSTALL, 4, mr);
}

void ttyd_vfs_set_pts_mask(uint32_t mask)
{
    uint64_t mr = mask;
    (void)vfsd_call(FASTIX_VFS_TTYD_PTS_MASK, 1, &mr);
}

void ttyd_signal_pgid(uint32_t pgid, int sig)
{
    uint64_t mr[2] = { pgid, (uint64_t)(int64_t)sig };
    (void)procd_call(FASTIX_SRV_TTY_SIGNAL_PGID, 2, mr);
}

bool ttyd_pgid_in_sid(uint32_t pgid, uint32_t sid)
{
    uint64_t mr[2] = { pgid, sid };
    return procd_call(FASTIX_SRV_TTY_PGID_IN_SID, 2, mr) > 0;
}

static seL4_CPtr driver_ep(unsigned kind)
{
    return fastix_cptr_l1(fastix_cap_drv_slot(kind));
}

static bool setup_input(uint64_t kind, unsigned op)
{
    if (procd_call(FASTIX_SRV_GET_DRV_EP, 1, &kind) != 0) {
        return false;
    }
    seL4_SetCap(0, fastix_cptr_l1(FASTIX_CAP_MAIN_NTFN));
    (void)seL4_Call(driver_ep((unsigned)kind), seL4_MessageInfo_new(op, 0, 1, 0));
    return seL4_GetMR(0) == 0;
}

static bool show_vt(unsigned vt)
{
    seL4_SetMR(0, vt);
    (void)seL4_Call(driver_ep(FASTIX_DRV_GPU), seL4_MessageInfo_new(GPU_OP_SHOW, 0, 0, 1));
    if (seL4_GetMR(0) != 0) {
        return false;
    }
    visible = vt;
    return true;
}

static void console_setup(void)
{
    have_uart = setup_input(FASTIX_DRV_UART, UART_OP_SET_NTFN);
    uint64_t kind = FASTIX_DRV_GPU;
    have_gpu = procd_call(FASTIX_SRV_GET_DRV_EP, 1, &kind) == 0 && show_vt(0);
    have_keyboard = have_gpu && setup_input(FASTIX_DRV_KBD, KBD_OP_SET_NTFN);
}

static void drain_keyboard(void)
{
    while (have_keyboard) {
        seL4_MessageInfo_t r =
            seL4_Call(driver_ep(FASTIX_DRV_KBD), seL4_MessageInfo_new(KBD_OP_READ, 0, 0, 0));
        if (seL4_MessageInfo_get_length(r) != 3 || seL4_GetMR(0) != 1) {
            return;
        }
        struct key_action a =
            keyboard_event(&keyboard_state, (unsigned)seL4_GetMR(1), (unsigned)seL4_GetMR(2));
        if (a.switch_to && visible != a.switch_to - 1) {
            (void)show_vt(a.switch_to - 1);
        } else if (a.len) {
            tty_on_input(visible, a.bytes, a.len);
        }
    }
}

static void write_driver(unsigned kind, unsigned vt, const uint8_t *buf, size_t len)
{
    bool gpu = kind == FASTIX_DRV_GPU;
    unsigned first = gpu ? 2u : 1u;
    unsigned op = gpu ? GPU_OP_WRITE : UART_OP_WRITE;
    while (len) {
        size_t chunk = len > FASTIX_IPC_INLINE_DATA_MAX ? FASTIX_IPC_INLINE_DATA_MAX : len;
        uint64_t words[FASTIX_IPC_INLINE_DATA_MAX / sizeof(uint64_t)] = { 0 };
        memcpy(words, buf, chunk);
        size_t nw = (chunk + sizeof(uint64_t) - 1) / sizeof(uint64_t);
        if (gpu) {
            seL4_SetMR(0, vt);
        }
        seL4_SetMR(first - 1, chunk);
        for (size_t i = 0; i < nw; i++) {
            seL4_SetMR((int)(first + i), words[i]);
        }
        (void)seL4_Call(driver_ep(kind), seL4_MessageInfo_new(op, 0, 0, first + nw));
        int64_t rc = (int64_t)seL4_GetMR(0);
        if ((gpu && rc != 0) || (!gpu && (rc <= 0 || (size_t)rc > chunk))) {
            return;
        }
        size_t done = gpu ? chunk : (size_t)rc;
        len -= done;
        buf += done;
    }
}

void ttyd_console_write(unsigned vt, const uint8_t *buf, size_t len)
{
    if (vt == 0) {
        if (!have_uart) {
            have_uart = setup_input(FASTIX_DRV_UART, UART_OP_SET_NTFN);
        }
        if (have_uart) {
            write_driver(FASTIX_DRV_UART, vt, buf, len);
        }
    }
    if (have_gpu) {
        write_driver(FASTIX_DRV_GPU, vt, buf, len);
    }
}

static void uart_drain_rx(void)
{
    if (!have_uart) {
        return;
    }
    for (;;) {
        seL4_SetMR(0, FASTIX_IPC_INLINE_DATA_MAX);
        seL4_MessageInfo_t r =
            seL4_Call(driver_ep(FASTIX_DRV_UART), seL4_MessageInfo_new(UART_OP_READ, 0, 0, 1));
        int64_t rc = (int64_t)seL4_GetMR(0);
        if (rc <= 0) {
            return;
        }
        size_t got = (size_t)rc;
        if (got > FASTIX_IPC_INLINE_DATA_MAX) {
            got = FASTIX_IPC_INLINE_DATA_MAX;
        }
        size_t nw = (got + 7u) / 8u;
        if (seL4_MessageInfo_get_length(r) < 1u + nw) {
            return;
        }
        uint8_t tmp[FASTIX_IPC_INLINE_DATA_MAX];
        for (size_t i = 0; i < nw; i++) {
            uint64_t w = seL4_GetMR((int)(1u + i));
            memcpy(tmp + i * 8u, &w, 8u);
        }
        tty_on_input(0, tmp, got);
    }
}

/* ---- MCS reply pool & waiter table ---- */

static void waiter_init(void)
{
    cur_reply = fastix_cptr_l1(FASTIX_CAP_SERVER_REPLY);
    n_free_replies = FASTIX_TTYD_MAX_WAITERS;
    for (uint32_t i = 0; i < FASTIX_TTYD_MAX_WAITERS; i++) {
        free_replies[i] = fastix_cptr_l1(FASTIX_CAP_RINGS_L1_FIRST + i);
    }
}

static void refresh_timer(void)
{
    uint64_t earliest = 0;
    for (uint32_t i = 0; i < FASTIX_TTYD_MAX_WAITERS; i++) {
        if (waiters[i].used && waiters[i].deadline_ns != 0) {
            if (earliest == 0 || waiters[i].deadline_ns < earliest) {
                earliest = waiters[i].deadline_ns;
            }
        }
    }
    if (earliest != armed_timer_ns) {
        armed_timer_ns = earliest;
        (void)procd_call(FASTIX_SRV_TTY_SET_TIMER, 1, &earliest);
    }
}

static void finish_waiter(struct tty_waiter *w, int64_t rc, uint64_t mr1)
{
    seL4_CPtr rep = w->reply_cap;
    w->used = false;
    w->deadline_ns = 0;
    seL4_SetMR(0, (uint64_t)rc);
    unsigned n = 1;
    if (mr1 != 0) {
        seL4_SetMR(1, mr1);
        n = 2;
    }
    seL4_Send(rep, seL4_MessageInfo_new(0, 0, 0, n));
    free_replies[n_free_replies++] = rep;
}

static bool park_current(const struct tty_park *pk, uint32_t pid, uint32_t tid)
{
    if (n_free_replies == 0) {
        return false;
    }
    for (uint32_t i = 0; i < FASTIX_TTYD_MAX_WAITERS; i++) {
        if (!waiters[i].used) {
            seL4_CPtr fresh = free_replies[--n_free_replies];
            waiters[i] = (struct tty_waiter){
                .used = true,
                .is_write = pk->is_write,
                .is_master = pk->is_master,
                .tty_idx = pk->tty_idx,
                .pid = pid,
                .tid = tid,
                .deadline_ns = pk->deadline_ns,
                .reply_cap = cur_reply,
            };
            cur_reply = fresh;
            if (pk->deadline_ns != 0) {
                refresh_timer();
            }
            return true;
        }
    }
    return false;
}

void ttyd_wake_waiters(uint32_t tty_idx, bool is_write, bool is_master, int64_t rc, uint64_t mr1)
{
    bool changed_timer = false;
    for (uint32_t i = 0; i < FASTIX_TTYD_MAX_WAITERS; i++) {
        struct tty_waiter *w = &waiters[i];
        if (w->used && w->tty_idx == tty_idx && w->is_write == is_write &&
            w->is_master == is_master) {
            if (w->deadline_ns != 0) {
                changed_timer = true;
            }
            finish_waiter(w, rc, mr1);
        }
    }
    if (changed_timer) {
        refresh_timer();
    }
}

void ttyd_arm_vtime_waiters(uint32_t tty_idx, uint64_t now_ns, uint32_t vtime_ds)
{
    uint64_t dl = now_ns + (uint64_t)vtime_ds * VTIME_UNIT_NS;
    bool updated = false;
    for (uint32_t i = 0; i < FASTIX_TTYD_MAX_WAITERS; i++) {
        struct tty_waiter *w = &waiters[i];
        if (w->used && w->tty_idx == tty_idx && !w->is_write && !w->is_master) {
            w->deadline_ns = dl;
            updated = true;
        }
    }
    if (updated) {
        refresh_timer();
    }
}

/* ---- async notification handlers ---- */

static void drain_cancels(void)
{
    bool changed_timer = false;
    for (;;) {
        int64_t n = procd_call(FASTIX_SRV_TTY_PULL_CANCEL, 0, NULL);
        if (n <= 0) {
            break;
        }
        uint64_t keys[3];
        unsigned cnt = n > 3 ? 3u : (unsigned)n;
        for (unsigned i = 0; i < cnt; i++) {
            keys[i] = seL4_GetMR((int)(1u + i));
        }
        for (unsigned k = 0; k < cnt; k++) {
            uint32_t pid = (uint32_t)(keys[k] >> 32);
            uint32_t tid = (uint32_t)(keys[k] & 0xFFFFFFFFu);
            for (uint32_t i = 0; i < FASTIX_TTYD_MAX_WAITERS; i++) {
                struct tty_waiter *w = &waiters[i];
                if (w->used && w->pid == pid && (tid == 0 || w->tid == tid)) {
                    if (w->deadline_ns != 0) {
                        changed_timer = true;
                    }
                    finish_waiter(w, -FASTIX_EINTR, 0);
                }
            }
        }
    }
    for (;;) {
        int64_t n = procd_call(FASTIX_SRV_TTY_PROCD_EXIT_SID, 0, NULL);
        if (n <= 0) {
            break;
        }
        uint32_t sids[4];
        unsigned cnt = n > 4 ? 4u : (unsigned)n;
        for (unsigned i = 0; i < cnt; i++) {
            sids[i] = (uint32_t)seL4_GetMR((int)(1u + i));
        }
        for (unsigned i = 0; i < cnt; i++) {
            tty_on_session_exit(sids[i]);
        }
    }
    if (changed_timer) {
        refresh_timer();
    }
}

static void drain_vfs_releases(void)
{
    for (;;) {
        int64_t n = vfsd_call(FASTIX_VFS_TTYD_POLL_REL, 0, NULL);
        if (n <= 0) {
            return;
        }
        uint32_t objs[4];
        unsigned cnt = n > 4 ? 4u : (unsigned)n;
        for (unsigned i = 0; i < cnt; i++) {
            objs[i] = (uint32_t)seL4_GetMR((int)(1u + i));
        }
        for (unsigned i = 0; i < cnt; i++) {
            tty_on_release(objs[i]);
        }
    }
}

static void expire_timers(void)
{
    uint64_t now = fastix_clock_mono_ns();
    for (uint32_t i = 0; i < FASTIX_TTYD_MAX_WAITERS; i++) {
        struct tty_waiter *w = &waiters[i];
        if (w->used && w->deadline_ns != 0 && now >= w->deadline_ns) {
            if (tty_input_ready(w->tty_idx)) {
                finish_waiter(w, -FASTIX_EAGAIN, FASTIX_TTY_RETRY_TIMED);
            } else {
                finish_waiter(w, 0, 0);
            }
        }
    }
    armed_timer_ns = 0;
    refresh_timer();
}

static void handle_notify(uint64_t badge)
{
    /* Cancel/exit first so dead waiters are cleared before any wake events. */
    if ((badge & FASTIX_TTYD_WAKE_BIT_CANCEL) != 0) {
        drain_cancels();
    }
    if ((badge & FASTIX_TTYD_WAKE_BIT_VFS) != 0) {
        drain_vfs_releases();
    }
    if ((badge & FASTIX_TTYD_WAKE_BIT_UART) != 0) {
        uart_drain_rx();
        drain_keyboard();
    }
    if ((badge & FASTIX_TTYD_WAKE_BIT_TIMER) != 0) {
        expire_timers();
    }
}

/* ---- client dispatch ---- */

static uint32_t active_waiter_count(void)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < FASTIX_TTYD_MAX_WAITERS; i++) {
        if (waiters[i].used) {
            n++;
        }
    }
    return n;
}

static int64_t dispatch_tty(uint64_t label, uint32_t slot, uint32_t pid, const uint64_t a[6],
                            struct tty_park *pk, uint32_t *owner)
{
    switch (label) {
    case FASTIX_TTY_OPEN:
        return tty_open(slot, pid, (uint32_t)a[0], (uint32_t)a[1]);
    case FASTIX_SYS_read:
        return tty_read(slot, (int64_t)a[0], a[1], (size_t)a[2], a[3] != 0, pk, owner);
    case FASTIX_SYS_write:
        return tty_write(slot, (int64_t)a[0], a[1], (size_t)a[2], pk, owner);
    case FASTIX_SYS_ioctl:
        return tty_ioctl(slot, (int64_t)a[0], a[1], a[2], owner);
    default:
        return -FASTIX_ENOSYS;
    }
}

static bool handle_call(uint64_t badge, seL4_MessageInfo_t info, unsigned *nret)
{
    uint64_t a[6] = { 0 };
    unsigned n = (unsigned)seL4_MessageInfo_get_length(info);
    for (unsigned i = 0; i < n && i < 6; i++) {
        a[i] = seL4_GetMR((int)i);
    }
    uint64_t label = seL4_MessageInfo_get_label(info);
    if (label == FASTIX_TTY_TEST_STATS) {
        seL4_SetMR(0, 0);
        seL4_SetMR(1, tty_active_pty_count());
        seL4_SetMR(2, active_waiter_count());
        *nret = 3;
        return true;
    }
    uint32_t slot = fastix_badge_tid_slot(badge);
    uint32_t pid = fastix_badge_pid(badge);
    if (fastix_badge_type(badge) != FASTIX_BADGE_SYSCALL || slot >= FASTIX_VFS_MAX_CLIENTS) {
        seL4_SetMR(0, (uint64_t)(int64_t)-FASTIX_ESRCH);
        *nret = 1;
        return true;
    }
    uint32_t owner = 0;
    struct tty_park pk = { 0 };
    int64_t r = dispatch_tty(label, slot, pid, a, &pk, &owner);
    uint32_t tid = a[4] != 0 ? (uint32_t)a[4] : 1u;
    if (pk.park && park_current(&pk, pid, tid)) {
        return false;
    }
    if (pk.park) {
        r = -FASTIX_EAGAIN;
    }
    seL4_SetMR(0, (uint64_t)r);
    if (r == -FASTIX_ESTALEFD) {
        seL4_SetMR(1, owner);
        *nret = 2;
        return true;
    }
    *nret = 1;
    return true;
}

_Noreturn void ttyd_main(void);

_Noreturn void ttyd_main(void)
{
    fastix_sys_init();
    waiter_init();
    console_setup();
    tty_init(have_keyboard);

    seL4_CPtr ep = fastix_cptr_l1(FASTIX_CAP_SERVER_EP);
    seL4_Word badge = 0;
    seL4_MessageInfo_t info = seL4_Recv(ep, &badge, cur_reply);
    for (;;) {
        if (fastix_badge_type(badge) == FASTIX_BADGE_NOTIFY) {
            handle_notify(badge);
            info = seL4_Recv(ep, &badge, cur_reply);
            continue;
        }
        unsigned nret = 1;
        if (handle_call(badge, info, &nret)) {
            info = seL4_ReplyRecv(ep, seL4_MessageInfo_new(0, 0, 0, nret), &badge, cur_reply);
        } else {
            info = seL4_Recv(ep, &badge, cur_reply);
        }
    }
}
