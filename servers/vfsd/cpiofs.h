/*
 * cpiofs.h - unpacks an SVR4 newc CPIO initramfs into a root filesystem (tmpfs).
 * Host-testable: no seL4 dependency.
 */
#ifndef VFSD_CPIOFS_H
#define VFSD_CPIOFS_H

#include <stddef.h>

#include <libos/compiler.h>

#include "vnode.h"

/*
 * Unpacks all entries from [archive, archive + len) into `root`.
 * Creates missing parent directories, regular files, symlinks, and hardlinks.
 * Returns 0 on success or -errno on malformed archive / allocation failure.
 */
LIBOS_MUST_CHECK int cpio_unpack(struct vnode *root, const void *archive, size_t len);

#endif /* VFSD_CPIOFS_H */
