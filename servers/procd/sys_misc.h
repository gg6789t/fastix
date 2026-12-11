/* sys_misc.h - procd misc syscalls: uname, rlimits, times, getrusage, sched_affinity, madvise/mremap. */
#ifndef PROCD_SYS_MISC_H
#define PROCD_SYS_MISC_H

#include <stdbool.h>
#include <stdint.h>

#include "server_internal.h"

/* Initializes rlimits and start timestamp for a new process (inheriting from `parent` if any). */
void sys_misc_init_proc(struct proc *p, const struct proc *parent);

/* Snapshots elapsed time and RSS on exit, and accumulates them when a parent reaps `child`. */
void sys_misc_on_exit(struct proc *p);
void sys_misc_on_reap(struct proc *parent, const struct proc *child);

/* Dispatches misc/Phase 5D syscalls. Returns true if handled (setting *out). */
bool sys_misc_dispatch(struct call *c, enum outcome *out);

#endif /* PROCD_SYS_MISC_H */
