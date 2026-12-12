/*
 * devfs.h - virtual /dev filesystem: null, zero, full, random, urandom, console,
 * vda (VirtIO block), pts/, and shm/. Talks downward to isolated Rank 20 drivers.
 */
#ifndef VFSD_DEVFS_H
#define VFSD_DEVFS_H

#include <libos/compiler.h>

#include "blkio.h"
#include "vnode.h"

void devfs_module_init(void);

/* Creates a new devfs instance; *root gets 1 reference (pass to vfs_mount_typed). */
LIBOS_MUST_CHECK int devfs_new(const struct cred *cr, struct vnode **root);

/* Fills *io for block device vnode `v` (direct page-cache DMA). -ENOTBLK if `v` is no disk. */
LIBOS_MUST_CHECK int devfs_blk_io(struct vnode *v, struct blk_io *io);

/* Fills `len` cryptographically random bytes for getrandom(2) (Rank 30 -> Rank 20). */
int64_t devfs_getrandom(void *dst, size_t len, uint32_t flags);

/* TTY/PTY integration with ttyd (Rank 40 -> Rank 30): active /dev/pts/N bitmap and stat helper. */
void devfs_set_pts_mask(uint32_t mask);
uint32_t devfs_tty_token(const struct vnode *v);
void devfs_stat_tty_obj(uint32_t tty_obj, struct fastix_stat *st);

#endif /* VFSD_DEVFS_H */
