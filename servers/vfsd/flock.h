/* flock.h - POSIX advisory record locks (fcntl F_GETLK/F_SETLK/F_SETLKW) in vfsd. */
#ifndef VFSD_FLOCK_H
#define VFSD_FLOCK_H

#include <stdint.h>

#include <fastix/fs_abi.h>

#include "vnode.h"

void flock_module_init(void);

/* F_GETLK: fills *fl with the first conflicting lock, or sets fl->l_type = FASTIX_F_UNLCK. */
int flock_get(const struct vnode *v, uint32_t pid, int64_t pos, struct fastix_flock *fl);

/* F_SETLK / F_SETLKW: acquires or releases a byte-range lock for `pid` on `v`. */
int flock_set(struct vnode *v, uint32_t pid, int64_t pos, uint32_t ofd_flags,
              const struct fastix_flock *fl);

/* Releases all record locks held by `pid` on `v` (called on close/dup3-overwrite/exit). */
void flock_release_pid(const struct vnode *v, uint32_t pid);

/* Active lock record count (for leak checks). */
uint64_t flock_count(void);

#endif /* VFSD_FLOCK_H */
