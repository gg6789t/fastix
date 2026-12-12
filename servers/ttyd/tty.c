/*
 * tty.c - console + PTY pool (32 PTYs), job control, and POSIX TTY/PTY operations
 * (see tty.h, docs/adr/0013-ttyd.md).
 */
#include <stdbool.h>
#include <stdint.h>

#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/poll_abi.h>
#include <fastix/signal_abi.h>
#include <fastix/tty_proto.h>
#include <fastix/vfs_proto.h>
#include <fastix_sys/sys.h>
#include <libos/mem.h>

#include "ldisc.h"
#include "tty.h"

#define TTY_COUNT     (FASTIX_VT_COUNT + FASTIX_MAX_PTYS)
#define VTIME_UNIT_NS 100000000ULL /* 0.1 s in nanoseconds */

struct tty_dev {
    struct ldisc ld;
    bool active;
    bool is_console;
    bool locked;
    bool master_closed;
    bool slave_ever_open;
    uint32_t gen;
    uint32_t master_refs;
    uint32_t slave_refs;
    uint32_t session_id;
    uint32_t fg_pgid;
    uint32_t in_seen, out_seen;          /* buffer levels at the last tty_sync_ready() */
    uint32_t in_seq, in_free_seq;        /* input arrived / input read (ready words) */
    uint32_t out_seq_data, out_free_seq; /* output arrived / output read */
};

static struct tty_dev ttys[TTY_COUNT];
static uint32_t pts_mask;

_Static_assert(FASTIX_TTY_SLOT_END <= FASTIX_TTY_READY_SLOTS, "TTY readiness page capacity");

static uint32_t vt_index(unsigned vt)
{
    return vt == 0 ? 0 : FASTIX_MAX_PTYS + vt;
}

static unsigned vt_number(uint32_t idx)
{
    return idx == 0 ? 0 : idx - FASTIX_MAX_PTYS;
}

static uint32_t console_slot(uint32_t idx)
{
    return idx == 0 ? FASTIX_TTY_SLOT_CONSOLE : FASTIX_TTY_SLOT_TTY2 + vt_number(idx) - 1u;
}

static uint32_t pty_master_slot(uint32_t pty_idx)
{
    return 2u + 2u * pty_idx;
}

static uint32_t pty_slave_slot(uint32_t pty_idx)
{
    return 3u + 2u * pty_idx;
}

static void tty_publish_slot(uint32_t ep_slot, uint64_t word)
{
    if (ep_slot >= FASTIX_TTY_READY_SLOTS) {
        return;
    }
    struct fastix_tty_ready_page *pg =
        (struct fastix_tty_ready_page *)(uintptr_t)FASTIX_TTY_READY_VADDR;
    uint64_t prev = __atomic_load_n(&pg->ready[ep_slot], __ATOMIC_RELAXED);
    if (prev != word) {
        __atomic_store_n(&pg->ready[ep_slot], word, __ATOMIC_RELEASE);
        seL4_Signal(fastix_cptr_l1(FASTIX_CAP_NETD_EP));
    }
}

/* Counts arrivals and reads since the last call from how the buffer levels changed. */
static void tty_count_changes(struct tty_dev *t)
{
    uint32_t in = ldisc_in_avail(&t->ld), out = ldisc_out_avail(&t->ld);
    t->in_seq += in > t->in_seen ? 1u : 0u;
    t->in_free_seq += in < t->in_seen ? 1u : 0u;
    t->out_seq_data += out > t->out_seen ? 1u : 0u;
    t->out_free_seq += out < t->out_seen ? 1u : 0u;
    t->in_seen = in;
    t->out_seen = out;
}

/* Call after every change of a terminal's buffers or open ends: one change per call. */
static void tty_sync_ready(uint32_t tty_idx)
{
    if (tty_idx >= TTY_COUNT) {
        return;
    }
    struct tty_dev *t = &ttys[tty_idx];
    tty_count_changes(t);
    if (t->is_console) {
        uint32_t ev = FASTIX_POLLOUT | (ldisc_in_avail(&t->ld) > 0 ? FASTIX_POLLIN : 0u);
        tty_publish_slot(console_slot(tty_idx), fastix_ready_make(ev, t->in_seq, 0));
        return;
    }
    uint32_t pty_idx = tty_idx - 1u;
    uint32_t m_ev = 0, s_ev = 0;
    if (t->active) {
        m_ev = FASTIX_POLLOUT | (ldisc_out_avail(&t->ld) > 0 ? FASTIX_POLLIN : 0u);
        if (t->slave_ever_open && t->slave_refs == 0) {
            m_ev |= FASTIX_POLLHUP;
        }
        if (t->master_closed) {
            s_ev = FASTIX_POLLHUP | FASTIX_POLLIN;
        } else {
            s_ev = (ldisc_in_avail(&t->ld) > 0 ? FASTIX_POLLIN : 0u) |
                   (ldisc_out_avail(&t->ld) < LDISC_BUF_SZ ? FASTIX_POLLOUT : 0u);
        }
    }
    tty_publish_slot(pty_master_slot(pty_idx),
                     fastix_ready_make(m_ev, t->out_seq_data, t->in_free_seq));
    tty_publish_slot(pty_slave_slot(pty_idx), fastix_ready_make(s_ev, t->in_seq, t->out_free_seq));
}

void tty_init(bool native)
{
    memset(ttys, 0, sizeof(ttys));
    pts_mask = 0;
    for (unsigned vt = 0; vt < (native ? FASTIX_VT_COUNT : 1); vt++) {
        uint32_t idx = vt_index(vt);
        ttys[idx].active = true;
        ttys[idx].is_console = true;
        ttys[idx].gen = 1;
        ldisc_init(&ttys[idx].ld);
        tty_sync_ready(idx);
    }
}

static struct tty_dev *find_ctty(uint32_t sid, uint32_t *idx_out)
{
    if (sid == 0) {
        return NULL;
    }
    for (uint32_t i = 0; i < TTY_COUNT; i++) {
        if (ttys[i].active && ttys[i].session_id == sid) {
            if (idx_out != NULL) {
                *idx_out = i;
            }
            return &ttys[i];
        }
    }
    return NULL;
}

static void maybe_attach_ctty(struct tty_dev *t, const struct tty_procinfo *pi, uint32_t flags)
{
    if ((flags & FASTIX_O_NOCTTY) != 0 || pi->sid == 0 || pi->pid != pi->sid) {
        return;
    }
    if (t->session_id != 0 || find_ctty(pi->sid, NULL) != NULL) {
        return;
    }
    t->session_id = pi->sid;
    t->fg_pgid = pi->pgid;
}

static struct tty_dev *resolve_fd(uint32_t slot, int64_t fd, uint32_t *tty_idx, bool *is_master,
                                  bool *nonblock, uint32_t *owner_out, int64_t *err_out)
{
    uint32_t w = ttyd_read_fdexp(slot, fd);
    uint32_t owner = fastix_fdexp_owner(w);
    if (owner == 0) {
        *err_out = -FASTIX_EBADF;
        return NULL;
    }
    if (owner != FASTIX_OWNER_TTYD) {
        *owner_out = owner;
        *err_out = -FASTIX_ESTALEFD;
        return NULL;
    }
    *nonblock = (w & FASTIX_FDEXP_NONBLOCK) != 0;
    uint32_t obj = fastix_fdexp_index(w);
    uint32_t ep_slot = fastix_tty_obj_slot(obj);
    uint32_t gen = fastix_tty_obj_gen(obj);
    uint32_t idx = 0;
    bool master = false;
    if (ep_slot == FASTIX_TTY_SLOT_CONSOLE) {
        idx = 0;
    } else if (ep_slot >= FASTIX_TTY_SLOT_TTY2 && ep_slot < FASTIX_TTY_SLOT_END) {
        idx = vt_index(ep_slot - FASTIX_TTY_SLOT_TTY2 + 1u);
    } else if (ep_slot >= 2u && ep_slot < FASTIX_TTY_SLOT_TTY2) {
        idx = 1u + (ep_slot - 2u) / 2u;
        master = (ep_slot & 1u) == 0u;
    } else {
        *err_out = -FASTIX_EIO;
        return NULL;
    }
    struct tty_dev *t = &ttys[idx];
    if (!t->active || t->gen != gen) {
        *err_out = -FASTIX_EIO;
        return NULL;
    }
    *tty_idx = idx;
    *is_master = master;
    return t;
}

static void flush_console_out(struct tty_dev *t)
{
    uint8_t buf[256];
    for (;;) {
        size_t n = ldisc_out_drain(&t->ld, buf, sizeof(buf));
        if (n == 0) {
            return;
        }
        ttyd_console_write(vt_number((uint32_t)(t - ttys)), buf, n);
    }
}

static void notify_input(uint32_t tty_idx)
{
    struct tty_dev *t = &ttys[tty_idx];
    if (ldisc_read_ready(&t->ld, false)) {
        ttyd_wake_waiters(tty_idx, false, false, -FASTIX_EAGAIN, FASTIX_TTY_RETRY);
        return;
    }
    /* Non-canonical VMIN > 0, VTIME > 0: start/reset inter-byte timer once bytes arrive. */
    if ((t->ld.tio.c_lflag & FASTIX_ICANON) == 0 && t->ld.tio.c_cc[FASTIX_VMIN] > 0 &&
        t->ld.tio.c_cc[FASTIX_VTIME] > 0 && ldisc_in_avail(&t->ld) > 0) {
        ttyd_arm_vtime_waiters(tty_idx, fastix_clock_mono_ns(), t->ld.tio.c_cc[FASTIX_VTIME]);
    }
}

static void feed_input(uint32_t tty_idx, const uint8_t *buf, size_t len)
{
    struct tty_dev *t = &ttys[tty_idx];
    size_t pos = 0;
    while (pos < len) {
        int sig = 0;
        size_t consumed = ldisc_input(&t->ld, buf + pos, len - pos, &sig);
        pos += consumed;
        if (sig != 0 && t->fg_pgid != 0) {
            ttyd_signal_pgid(t->fg_pgid, sig);
        }
    }
    if (t->is_console) {
        flush_console_out(t);
    } else if (ldisc_out_avail(&t->ld) > 0) {
        ttyd_wake_waiters(tty_idx, false, true, -FASTIX_EAGAIN, FASTIX_TTY_RETRY);
    }
    notify_input(tty_idx);
    tty_sync_ready(tty_idx);
}

/* ---- open ---- */

static int64_t open_ptmx(uint32_t slot, uint32_t pid, uint32_t flags)
{
    uint32_t pty_idx = FASTIX_MAX_PTYS;
    for (uint32_t i = 0; i < FASTIX_MAX_PTYS; i++) {
        if (!ttys[1u + i].active) {
            pty_idx = i;
            break;
        }
    }
    if (pty_idx >= FASTIX_MAX_PTYS) {
        return -FASTIX_ENOSPC;
    }
    struct tty_dev *t = &ttys[1u + pty_idx];
    uint32_t next_gen = (t->gen + 1u) & FASTIX_TTY_GEN_MASK;
    if (next_gen == 0) {
        next_gen = 1u;
    }
    memset(t, 0, sizeof(*t));
    ldisc_init(&t->ld);
    t->active = true;
    t->locked = true;
    t->gen = next_gen;
    t->master_refs = 1;
    uint32_t obj = fastix_tty_obj_make(pty_master_slot(pty_idx), t->gen);
    int64_t fd = ttyd_vfs_install(slot, pid, obj, flags);
    if (fd < 0) {
        t->active = false;
        t->master_refs = 0;
        return fd;
    }
    pts_mask |= (1u << pty_idx);
    ttyd_vfs_set_pts_mask(pts_mask);
    tty_sync_ready(1u + pty_idx);
    return fd;
}

static int64_t open_pts_slave(uint32_t slot, uint32_t pid, uint32_t pty_idx, uint32_t flags,
                              const struct tty_procinfo *pi)
{
    if (pty_idx >= FASTIX_MAX_PTYS) {
        return -FASTIX_ENOENT;
    }
    struct tty_dev *t = &ttys[1u + pty_idx];
    if (!t->active || t->locked || t->master_closed) {
        return -FASTIX_EIO;
    }
    uint32_t obj = fastix_tty_obj_make(pty_slave_slot(pty_idx), t->gen);
    int64_t fd = ttyd_vfs_install(slot, pid, obj, flags);
    if (fd < 0) {
        return fd;
    }
    t->slave_refs++;
    t->slave_ever_open = true;
    maybe_attach_ctty(t, pi, flags);
    tty_sync_ready(1u + pty_idx);
    return fd;
}

int64_t tty_open(uint32_t slot, uint32_t pid, uint32_t dev_tok, uint32_t flags)
{
    struct tty_procinfo pi = ttyd_read_procinfo(slot);
    if (dev_tok == FASTIX_TTYDEV_CONSOLE ||
        (dev_tok >= FASTIX_TTYDEV_VT_BASE && dev_tok < FASTIX_TTYDEV_VT_BASE + FASTIX_VT_COUNT)) {
        uint32_t idx =
            vt_index(dev_tok == FASTIX_TTYDEV_CONSOLE ? 0 : dev_tok - FASTIX_TTYDEV_VT_BASE);
        if (!ttys[idx].active) {
            return -FASTIX_ENODEV;
        }
        uint32_t obj = fastix_tty_obj_make(console_slot(idx), ttys[idx].gen);
        int64_t fd = ttyd_vfs_install(slot, pid, obj, flags);
        if (fd >= 0) {
            maybe_attach_ctty(&ttys[idx], &pi, flags);
        }
        return fd;
    }
    if (dev_tok == FASTIX_TTYDEV_CTTY) {
        uint32_t idx = 0;
        struct tty_dev *t = find_ctty(pi.sid, &idx);
        if (t == NULL) {
            return -FASTIX_ENXIO;
        }
        if (t->is_console) {
            uint32_t obj = fastix_tty_obj_make(console_slot(idx), t->gen);
            return ttyd_vfs_install(slot, pid, obj, flags);
        }
        return open_pts_slave(slot, pid, idx - 1u, flags | FASTIX_O_NOCTTY, &pi);
    }
    if (dev_tok == FASTIX_TTYDEV_PTMX) {
        return open_ptmx(slot, pid, flags);
    }
    if (dev_tok >= FASTIX_TTYDEV_PTS_BASE && dev_tok < FASTIX_TTYDEV_PTS_BASE + FASTIX_MAX_PTYS) {
        return open_pts_slave(slot, pid, dev_tok - FASTIX_TTYDEV_PTS_BASE, flags, &pi);
    }
    return -FASTIX_ENODEV;
}

/* ---- read / write ---- */

static int64_t read_master(struct tty_dev *t, uint32_t tty_idx, uint8_t *dst, size_t len,
                           bool nonblock, struct tty_park *park)
{
    size_t got = ldisc_out_drain(&t->ld, dst, len);
    if (got > 0) {
        ttyd_wake_waiters(tty_idx, true, false, -FASTIX_EAGAIN, FASTIX_TTY_RETRY);
        tty_sync_ready(tty_idx);
        return (int64_t)got;
    }
    if (t->slave_ever_open && t->slave_refs == 0) {
        return -FASTIX_EIO;
    }
    if (nonblock) {
        return -FASTIX_EAGAIN;
    }
    *park = (struct tty_park){ .park = true, .is_master = true, .tty_idx = tty_idx };
    return 0;
}

static uint64_t slave_read_deadline(const struct tty_dev *t)
{
    if ((t->ld.tio.c_lflag & FASTIX_ICANON) != 0) {
        return 0;
    }
    uint8_t vmin = t->ld.tio.c_cc[FASTIX_VMIN];
    uint8_t vtime = t->ld.tio.c_cc[FASTIX_VTIME];
    if (vtime == 0) {
        return 0;
    }
    if (vmin == 0 || ldisc_in_avail(&t->ld) > 0) {
        return fastix_clock_mono_ns() + (uint64_t)vtime * VTIME_UNIT_NS;
    }
    return 0; /* VMIN > 0, 0 bytes so far: start inter-byte timer on first byte */
}

int64_t tty_read(uint32_t slot, int64_t fd, uint64_t uaddr, size_t len, bool timed_out,
                 struct tty_park *park, uint32_t *owner_out)
{
    uint32_t tty_idx = 0;
    bool is_master = false, nonblock = false;
    int64_t err = 0;
    struct tty_dev *t = resolve_fd(slot, fd, &tty_idx, &is_master, &nonblock, owner_out, &err);
    if (t == NULL) {
        return err;
    }
    if (len == 0) {
        return 0;
    }
    uint8_t *dst = ttyd_uptr(slot, uaddr, len);
    if (dst == NULL) {
        return -FASTIX_EFAULT;
    }
    if (is_master) {
        return read_master(t, tty_idx, dst, len, nonblock, park);
    }
    struct tty_procinfo pi = ttyd_read_procinfo(slot);
    if (t->session_id != 0 && t->session_id == pi.sid && t->fg_pgid != 0 && pi.pgid != t->fg_pgid) {
        ttyd_signal_pgid(pi.pgid, FASTIX_SIGTTIN);
        return -FASTIX_EINTR;
    }
    int64_t n = ldisc_read(&t->ld, dst, len, timed_out);
    if (n != -FASTIX_EAGAIN) {
        tty_sync_ready(tty_idx);
        return n;
    }
    if (!t->is_console && t->master_closed) {
        return 0;
    }
    if (nonblock) {
        return -FASTIX_EAGAIN;
    }
    *park = (struct tty_park){
        .park = true,
        .tty_idx = tty_idx,
        .deadline_ns = slave_read_deadline(t),
    };
    return 0;
}

int64_t tty_write(uint32_t slot, int64_t fd, uint64_t uaddr, size_t len, struct tty_park *park,
                  uint32_t *owner_out)
{
    uint32_t tty_idx = 0;
    bool is_master = false, nonblock = false;
    int64_t err = 0;
    struct tty_dev *t = resolve_fd(slot, fd, &tty_idx, &is_master, &nonblock, owner_out, &err);
    if (t == NULL) {
        return err;
    }
    if (len == 0) {
        return 0;
    }
    const uint8_t *src = ttyd_uptr(slot, uaddr, len);
    if (src == NULL) {
        return -FASTIX_EFAULT;
    }
    if (is_master) {
        feed_input(tty_idx, src, len);
        return (int64_t)len;
    }
    if (!t->is_console && t->master_closed) {
        return -FASTIX_EIO;
    }
    struct tty_procinfo pi = ttyd_read_procinfo(slot);
    if ((t->ld.tio.c_lflag & FASTIX_TOSTOP) != 0 && t->session_id != 0 && t->session_id == pi.sid &&
        t->fg_pgid != 0 && pi.pgid != t->fg_pgid) {
        ttyd_signal_pgid(pi.pgid, FASTIX_SIGTTOU);
        return -FASTIX_EINTR;
    }
    int64_t n = ldisc_write(&t->ld, src, len);
    if (n == -FASTIX_EAGAIN) {
        if (nonblock) {
            return -FASTIX_EAGAIN;
        }
        *park = (struct tty_park){ .park = true, .is_write = true, .tty_idx = tty_idx };
        return 0;
    }
    if (t->is_console) {
        flush_console_out(t);
    } else if (ldisc_out_avail(&t->ld) > 0) {
        ttyd_wake_waiters(tty_idx, false, true, -FASTIX_EAGAIN, FASTIX_TTY_RETRY);
    }
    tty_sync_ready(tty_idx);
    return n;
}

/* ---- ioctls ---- */

static int64_t ioctl_termios(struct tty_dev *t, uint32_t tty_idx, uint32_t slot, uint64_t cmd,
                             uint64_t arg)
{
    if (cmd == FASTIX_TCGETS) {
        struct fastix_termios *out = ttyd_uptr(slot, arg, sizeof(*out));
        if (out == NULL) {
            return -FASTIX_EFAULT;
        }
        *out = t->ld.tio;
        return 0;
    }
    const struct fastix_termios *in = ttyd_uptr(slot, arg, sizeof(*in));
    if (in == NULL) {
        return -FASTIX_EFAULT;
    }
    ldisc_set_termios(&t->ld, in, cmd == FASTIX_TCSETSF);
    notify_input(tty_idx);
    return 0;
}

static int64_t ioctl_winsz(struct tty_dev *t, uint32_t slot, uint64_t cmd, uint64_t arg)
{
    if (cmd == FASTIX_TIOCGWINSZ) {
        struct fastix_winsize *out = ttyd_uptr(slot, arg, sizeof(*out));
        if (out == NULL) {
            return -FASTIX_EFAULT;
        }
        *out = t->ld.ws;
        return 0;
    }
    const struct fastix_winsize *in = ttyd_uptr(slot, arg, sizeof(*in));
    if (in == NULL) {
        return -FASTIX_EFAULT;
    }
    bool changed = (in->ws_row != t->ld.ws.ws_row || in->ws_col != t->ld.ws.ws_col);
    t->ld.ws = *in;
    if (changed && t->fg_pgid != 0) {
        ttyd_signal_pgid(t->fg_pgid, FASTIX_SIGWINCH);
    }
    return 0;
}

static int64_t ioctl_ctty(struct tty_dev *t, const struct tty_procinfo *pi, uint64_t cmd,
                          uint64_t arg)
{
    if (cmd == FASTIX_TIOCSCTTY) {
        if (pi->sid == 0 || pi->pid != pi->sid) {
            return -FASTIX_EPERM;
        }
        struct tty_dev *cur = find_ctty(pi->sid, NULL);
        if (cur != NULL && cur != t) {
            return -FASTIX_EPERM;
        }
        if (t->session_id != 0 && t->session_id != pi->sid && (arg != 1u || pi->euid != 0)) {
            return -FASTIX_EPERM;
        }
        t->session_id = pi->sid;
        t->fg_pgid = pi->pgid;
        return 0;
    }
    if (t->session_id == 0 || t->session_id != pi->sid) {
        return -FASTIX_ENOTTY;
    }
    if (pi->pid == pi->sid) {
        if (t->fg_pgid != 0) {
            ttyd_signal_pgid(t->fg_pgid, FASTIX_SIGHUP);
            ttyd_signal_pgid(t->fg_pgid, FASTIX_SIGCONT);
        }
        t->session_id = 0;
        t->fg_pgid = 0;
    }
    return 0;
}

static int64_t ioctl_job(struct tty_dev *t, uint32_t slot, uint64_t cmd, uint64_t arg)
{
    struct tty_procinfo pi = ttyd_read_procinfo(slot);
    if (cmd == FASTIX_TIOCSCTTY || cmd == FASTIX_TIOCNOTTY) {
        return ioctl_ctty(t, &pi, cmd, arg);
    }
    if (t->session_id == 0 || t->session_id != pi.sid) {
        return -FASTIX_ENOTTY;
    }
    int32_t *vp = ttyd_uptr(slot, arg, sizeof(*vp));
    if (vp == NULL) {
        return -FASTIX_EFAULT;
    }
    if (cmd == FASTIX_TIOCGPGRP) {
        *vp = (int32_t)t->fg_pgid;
        return 0;
    }
    if (cmd == FASTIX_TIOCGSID) {
        *vp = (int32_t)t->session_id;
        return 0;
    }
    if (*vp <= 0) {
        return -FASTIX_EINVAL;
    }
    if (!ttyd_pgid_in_sid((uint32_t)*vp, t->session_id)) {
        return -FASTIX_EPERM;
    }
    t->fg_pgid = (uint32_t)*vp;
    return 0;
}

static int64_t ioctl_pty(struct tty_dev *t, uint32_t tty_idx, bool is_master, uint32_t slot,
                         uint64_t cmd, uint64_t arg)
{
    if (t->is_console || !is_master) {
        return -FASTIX_ENOTTY;
    }
    int32_t *vp = ttyd_uptr(slot, arg, sizeof(*vp));
    if (vp == NULL) {
        return -FASTIX_EFAULT;
    }
    if (cmd == FASTIX_TIOCGPTN) {
        *vp = (int32_t)(tty_idx - 1u);
        return 0;
    }
    if (cmd == FASTIX_TIOCSPTLCK) {
        t->locked = (*vp != 0);
        return 0;
    }
    *vp = t->locked ? 1 : 0;
    return 0;
}

static int64_t ioctl_misc(struct tty_dev *t, uint32_t tty_idx, bool is_master, uint32_t slot,
                          uint64_t cmd, uint64_t arg)
{
    if (cmd == FASTIX_TCSBRK) {
        return 0;
    }
    if (cmd == FASTIX_TCFLSH) {
        if (arg > FASTIX_TCIOFLUSH) {
            return -FASTIX_EINVAL;
        }
        ldisc_flush(&t->ld, (uint32_t)arg);
        if (!t->is_console && (arg == FASTIX_TCOFLUSH || arg == FASTIX_TCIOFLUSH)) {
            ttyd_wake_waiters(tty_idx, true, false, -FASTIX_EAGAIN, FASTIX_TTY_RETRY);
        }
        return 0;
    }
    if (cmd == FASTIX_TCXONC) {
        if (arg > FASTIX_TCION) {
            return -FASTIX_EINVAL;
        }
        ldisc_flow(&t->ld, (uint32_t)arg);
        if (arg == FASTIX_TCOON) {
            if (t->is_console) {
                flush_console_out(t);
            } else if (ldisc_out_avail(&t->ld) > 0) {
                ttyd_wake_waiters(tty_idx, false, true, -FASTIX_EAGAIN, FASTIX_TTY_RETRY);
            }
        }
        return 0;
    }
    int32_t *vp = ttyd_uptr(slot, arg, sizeof(*vp));
    if (vp == NULL) {
        return -FASTIX_EFAULT;
    }
    bool want_in = (cmd == FASTIX_FIONREAD) ? !is_master : is_master;
    *vp = (int32_t)(want_in ? ldisc_in_avail(&t->ld) : ldisc_out_avail(&t->ld));
    return 0;
}

int64_t tty_ioctl(uint32_t slot, int64_t fd, uint64_t cmd, uint64_t arg, uint32_t *owner_out)
{
    cmd = (uint32_t)cmd;
    uint32_t tty_idx = 0;
    bool is_master = false, nonblock = false;
    int64_t err = 0;
    struct tty_dev *t = resolve_fd(slot, fd, &tty_idx, &is_master, &nonblock, owner_out, &err);
    if (t == NULL) {
        return err;
    }
    switch (cmd) {
    case FASTIX_TCGETS:
    case FASTIX_TCSETS:
    case FASTIX_TCSETSW:
    case FASTIX_TCSETSF:
        err = ioctl_termios(t, tty_idx, slot, cmd, arg);
        tty_sync_ready(tty_idx); /* leaving canonical mode can make typed input readable */
        return err;
    case FASTIX_TIOCGWINSZ:
    case FASTIX_TIOCSWINSZ:
        return ioctl_winsz(t, slot, cmd, arg);
    case FASTIX_TIOCSCTTY:
    case FASTIX_TIOCNOTTY:
    case FASTIX_TIOCGPGRP:
    case FASTIX_TIOCSPGRP:
    case FASTIX_TIOCGSID:
        return ioctl_job(t, slot, cmd, arg);
    case FASTIX_TIOCGPTN:
    case FASTIX_TIOCSPTLCK:
    case FASTIX_TIOCGPTLCK:
        return ioctl_pty(t, tty_idx, is_master, slot, cmd, arg);
    case FASTIX_TCSBRK:
    case FASTIX_TCFLSH:
    case FASTIX_TCXONC:
    case FASTIX_FIONREAD:
    case FASTIX_TIOCOUTQ:
        err = ioctl_misc(t, tty_idx, is_master, slot, cmd, arg);
        tty_sync_ready(tty_idx); /* TCFLSH empties the buffers */
        return err;
    default:
        return -FASTIX_ENOTTY;
    }
}

/* ---- async events ---- */

void tty_on_input(unsigned vt, const uint8_t *buf, size_t len)
{
    if (vt < FASTIX_VT_COUNT && ttys[vt_index(vt)].active) {
        feed_input(vt_index(vt), buf, len);
    }
}

void tty_on_release(uint32_t tty_obj)
{
    uint32_t ep_slot = fastix_tty_obj_slot(tty_obj);
    uint32_t gen = fastix_tty_obj_gen(tty_obj);
    if (ep_slot < 2u || ep_slot >= FASTIX_TTY_SLOT_TTY2) {
        return;
    }
    uint32_t pty_idx = (ep_slot - 2u) / 2u;
    uint32_t tty_idx = 1u + pty_idx;
    bool is_master = (ep_slot & 1u) == 0u;
    struct tty_dev *t = &ttys[tty_idx];
    if (!t->active || t->gen != gen) {
        return;
    }
    if (is_master) {
        if (t->master_refs > 0) {
            t->master_refs--;
        }
        if (t->master_refs == 0 && !t->master_closed) {
            t->master_closed = true;
            pts_mask &= ~(1u << pty_idx);
            ttyd_vfs_set_pts_mask(pts_mask);
            if (t->fg_pgid != 0) {
                ttyd_signal_pgid(t->fg_pgid, FASTIX_SIGHUP);
                ttyd_signal_pgid(t->fg_pgid, FASTIX_SIGCONT);
            }
            t->session_id = 0;
            t->fg_pgid = 0;
            ttyd_wake_waiters(tty_idx, false, false, 0, 0);
            ttyd_wake_waiters(tty_idx, true, false, -FASTIX_EIO, 0);
        }
    } else {
        if (t->slave_refs > 0) {
            t->slave_refs--;
        }
        if (t->slave_refs == 0) {
            ttyd_wake_waiters(tty_idx, false, true, -FASTIX_EAGAIN, FASTIX_TTY_RETRY);
        }
    }
    if (t->master_refs == 0 && t->slave_refs == 0) {
        t->active = false;
    }
    tty_sync_ready(tty_idx);
}

void tty_on_session_exit(uint32_t sid)
{
    struct tty_dev *t = find_ctty(sid, NULL);
    if (t == NULL) {
        return;
    }
    uint32_t fg = t->fg_pgid;
    t->session_id = 0;
    t->fg_pgid = 0;
    if (fg != 0) {
        ttyd_signal_pgid(fg, FASTIX_SIGHUP);
        ttyd_signal_pgid(fg, FASTIX_SIGCONT);
    }
}

bool tty_input_ready(uint32_t tty_idx)
{
    if (tty_idx >= TTY_COUNT || !ttys[tty_idx].active) {
        return false;
    }
    return ldisc_in_avail(&ttys[tty_idx].ld) > 0;
}

uint32_t tty_active_pty_count(void)
{
    uint32_t n = 0;
    for (uint32_t i = 1u; i <= FASTIX_MAX_PTYS; i++) {
        if (ttys[i].active) {
            n++;
        }
    }
    return n;
}
