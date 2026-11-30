/*
 * exec.h - file-backed execve (ELF + #! scripts up to depth 4) and posix_spawn_fast,
 * loading executable files asynchronously through vfsd (rank 10 -> work queue -> rank 30).
 */
#ifndef PROCD_EXEC_H
#define PROCD_EXEC_H

#include <stdbool.h>
#include <stdint.h>

#include <libos/compiler.h>

#include "proc.h"

void exec_module_init(void);

/*
 * Starts execve(path_u, argv_u, envp_u) for `caller`.
 * On 0 the caller was either parked in PARK_VFS (waiting for vfsd) or PARK_EXEC_WAIT
 * (queued behind another exec); caller must already hold `caller->park_reply`.
 * Returns -errno on immediate failure (caller NOT parked; reply immediately).
 */
LIBOS_MUST_CHECK int proc_execve_start(struct thread *caller, uint64_t path_u, uint64_t argv_u,
                                       uint64_t envp_u);

/* Same as proc_execve_start(), for posix_spawn_fast(args_u). */
LIBOS_MUST_CHECK int proc_posix_spawn_start(struct thread *caller, uint64_t args_u);

/* Removes a thread killed while parked in PARK_EXEC_WAIT. */
void exec_cancel_wait(struct thread *t);

/* Called by vfslink when a FASTIX_VFSW_EXEC_LOAD item completes. */
void exec_load_complete(uint32_t pid, uint32_t tid, int64_t result, uint64_t file_size,
                        uint32_t mode, uint32_t uid, uint32_t gid, struct vmspace *vfsd_vs);

#endif /* PROCD_EXEC_H */
