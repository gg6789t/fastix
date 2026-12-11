/* sys_internal.h - functions shared between libfastix_sys's .c files (not installed). */
#ifndef FASTIX_SYS_INTERNAL_H
#define FASTIX_SYS_INTERNAL_H

#include <stdint.h>

/* A file system call (FASTIX_SYSGRP_FS group) to vfsd, buffers copied through the I/O window. */
int64_t sys_vfs_call(uint32_t nr, const uint64_t a[6]);

/* Tries read/write at vfsd; sets *procd_fd = 1 without calling procd if procd owns `fd`. */
int64_t sys_vfs_try_rw(uint32_t nr, int32_t fd, void *buf, uint64_t len, int *procd_fd);

#endif /* FASTIX_SYS_INTERNAL_H */
