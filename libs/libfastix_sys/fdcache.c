/*
 * fdcache.c - lock-free FD-owner hint cache in libfastix_sys (AGENTS.md 6.4, Phase 5E).
 * Maps fd -> FASTIX_OWNER_* so pipe/eventfd read/write/readv/writev call procd directly
 * without an extra vfsd detour IPC. Hints are never authoritative: both procd and vfsd check
 * vfsd's real FD table and reply -FASTIX_ESTALEFD + real owner on any mismatch.
 */
#include <stdatomic.h>
#include <stdint.h>

#include <fastix/config.h>
#include <fastix/vfs_proto.h>

#include "sys_internal.h"

static _Atomic uint8_t fd_owners[FASTIX_DEFAULT_NOFILE];

uint32_t fdcache_get(int32_t fd)
{
    if (fd < 0 || fd >= (int32_t)FASTIX_DEFAULT_NOFILE) {
        return FASTIX_OWNER_NONE;
    }
    return atomic_load_explicit(&fd_owners[fd], memory_order_relaxed);
}

void fdcache_set(int32_t fd, uint32_t owner)
{
    if (fd < 0 || fd >= (int32_t)FASTIX_DEFAULT_NOFILE) {
        return;
    }
    atomic_store_explicit(&fd_owners[fd], (uint8_t)owner, memory_order_relaxed);
}

void fdcache_clear(int32_t fd)
{
    fdcache_set(fd, FASTIX_OWNER_NONE);
}
