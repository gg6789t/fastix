/*
 * fdobj.h - timerfd_* and signalfd4 objects hosted inside procd's unified FD object table
 * (pipe.c), supporting read, poll/epoll readiness, timer ticks, and signal wakeups.
 */
#ifndef PROCD_FDOBJ_H
#define PROCD_FDOBJ_H

#include <stdint.h>

#include "proc.h"

struct fd_obj;

void fdobj_module_init(void);

/* timerfd_create / timerfd_settime / timerfd_gettime / signalfd4 syscalls. */
int fdobj_sys_timerfd_create(struct thread *t, int clockid, uint32_t flags);
int fdobj_sys_timerfd_settime(struct proc *p, int32_t fd, uint32_t flags, uint64_t new_u,
                              uint64_t old_u);
int fdobj_sys_timerfd_gettime(struct proc *p, int32_t fd, uint64_t curr_u);

/* signalfd4: sets *parked = true if a new FD is being installed in vfsd (returns 0),
 * else returns fd (>= 0) on in-place mask update or -errno. */
int64_t fdobj_sys_signalfd4(struct thread *t, int32_t fd, uint64_t mask_u, uint64_t sigsetsize,
                            uint32_t flags, bool *parked);

/* Hooks called by pipe.c for FDOBJ_TIMERFD and FDOBJ_SIGNALFD objects. */
int64_t fdobj_read(struct thread *t, struct fd_obj *o, uint32_t obj_kind, void *priv,
                   uint32_t status_flags, uint64_t buf_u, uint64_t len, enum park_kind *park_out);
uint64_t fdobj_poll(struct proc *p, uint32_t obj_kind, void *priv); /* ready word */
void fdobj_destroy(uint32_t obj_kind, void *priv);

/* Called from timer.c tick and signal.c enqueue. */
void fdobj_tick(void);
void fdobj_note_signal(struct proc *p, int sig);

#endif /* PROCD_FDOBJ_H */
