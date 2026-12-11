/* sys_internal.h - functions shared between libfastix_sys's .c files (not installed). */
#ifndef FASTIX_SYS_INTERNAL_H
#define FASTIX_SYS_INTERNAL_H

#include <stdint.h>

/* Lock-free FD-owner hint cache (fdcache.c): 0 = unknown, FASTIX_OWNER_{VFSD,PROCD}. */
uint32_t fdcache_get(int32_t fd);
void fdcache_set(int32_t fd, uint32_t owner);
void fdcache_clear(int32_t fd);

/* Cached read/write routing: uses fdcache to call procd or vfsd directly, self-heals on stale. */
int64_t sys_fd_rw(uint32_t nr, int32_t fd, void *buf, uint64_t len);

/* A file system call (FASTIX_SYSGRP_FS group) to vfsd, buffers copied through the I/O window. */
int64_t sys_vfs_call(uint32_t nr, const uint64_t a[6]);

#endif /* FASTIX_SYS_INTERNAL_H */
