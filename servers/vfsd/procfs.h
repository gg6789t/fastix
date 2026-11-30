/*
 * procfs.h - virtual /proc filesystem: /proc/{self,version,uptime,mounts,meminfo,
 * cpuinfo,loadavg,stat,kmsg} and /proc/<pid>/{stat,status,cmdline,environ,maps,exe,cwd,fd/}.
 * Queries procd strictly downward (Rank 30 -> Rank 10).
 */
#ifndef VFSD_PROCFS_H
#define VFSD_PROCFS_H

#include <stdint.h>

#include <libos/compiler.h>

#include "vnode.h"

void procfs_module_init(void);

/* Creates a new procfs instance; *root gets 1 reference (pass to vfs_mount_typed). */
LIBOS_MUST_CHECK int procfs_new(const struct cred *cr, struct vnode **root);

/* Number of live transient procfs vnodes (for leak checks). */
uint64_t procfs_live_nodes(void);

#endif /* VFSD_PROCFS_H */
