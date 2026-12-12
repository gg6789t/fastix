/*
 * tty.h - ttyd console and PTY table, job control, and POSIX TTY/PTY operations
 * (docs/adr/0013-ttyd.md, AGENTS.md 6.3 E).
 */
#ifndef TTYD_TTY_H
#define TTYD_TTY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/tty_proto.h>

struct tty_procinfo {
    uint32_t pid;
    uint32_t pgid;
    uint32_t sid;
    uint32_t euid;
};

struct tty_park {
    bool park;
    bool is_write;
    bool is_master;
    uint32_t tty_idx;
    uint64_t deadline_ns;
};

/* Services provided by main.c to tty.c (IPC downward + waiter pool). */
void *ttyd_uptr(uint32_t slot, uint64_t uaddr, size_t len);
struct tty_procinfo ttyd_read_procinfo(uint32_t slot);
uint32_t ttyd_read_fdexp(uint32_t slot, int64_t fd);
int64_t ttyd_vfs_install(uint32_t slot, uint32_t pid, uint32_t tty_obj, uint32_t flags);
void ttyd_vfs_set_pts_mask(uint32_t mask);
void ttyd_signal_pgid(uint32_t pgid, int sig);
bool ttyd_pgid_in_sid(uint32_t pgid, uint32_t sid);
void ttyd_console_write(unsigned vt, const uint8_t *buf, size_t len);
void ttyd_wake_waiters(uint32_t tty_idx, bool is_write, bool is_master, int64_t rc, uint64_t mr1);
void ttyd_arm_vtime_waiters(uint32_t tty_idx, uint64_t now_ns, uint32_t vtime_ds);

void tty_init(bool native);
int64_t tty_open(uint32_t slot, uint32_t pid, uint32_t dev_tok, uint32_t flags);
int64_t tty_read(uint32_t slot, int64_t fd, uint64_t uaddr, size_t len, bool timed_out,
                 struct tty_park *park, uint32_t *owner_out);
int64_t tty_write(uint32_t slot, int64_t fd, uint64_t uaddr, size_t len, struct tty_park *park,
                  uint32_t *owner_out);
int64_t tty_ioctl(uint32_t slot, int64_t fd, uint64_t cmd, uint64_t arg, uint32_t *owner_out);

void tty_on_input(unsigned vt, const uint8_t *buf, size_t len);
void tty_on_release(uint32_t tty_obj);
void tty_on_session_exit(uint32_t sid);
bool tty_input_ready(uint32_t tty_idx);
uint32_t tty_active_pty_count(void);

#endif /* TTYD_TTY_H */
