/*
 * libos/cpio.h - bounds-checked reader for SVR4 newc ("070701") CPIO archives.
 * Used by procd (boot PID 1), devd (driver ELFs), and vfsd (initramfs unpack).
 */
#ifndef LIBOS_CPIO_H
#define LIBOS_CPIO_H

#include <stddef.h>
#include <stdint.h>

#include <libos/compiler.h>

struct cpio_entry {
    const char *name; /* NUL-terminated path with leading '/' and "./" stripped */
    size_t name_len;
    const uint8_t *data;
    uint32_t size;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t ino;
    uint32_t nlink;
    uint32_t mtime;
    uint32_t devmajor;
    uint32_t devminor;
};

/*
 * Parses the next entry starting at `*cursor` in [archive, archive + len).
 * Returns 1 and fills *out (advancing *cursor) for an entry, 0 at TRAILER!!!,
 * or -FASTIX_EINVAL if the archive is truncated or malformed.
 */
LIBOS_MUST_CHECK int cpio_next(const void *archive, size_t len, size_t *cursor,
                               struct cpio_entry *out);

/*
 * Looks up `path` (leading '/' or "./" ignored) inside a newc CPIO archive.
 * Returns 0 and fills *out if found, -FASTIX_ENOENT if absent, or -FASTIX_EINVAL if malformed.
 */
LIBOS_MUST_CHECK int cpio_find(const void *archive, size_t len, const char *path,
                               struct cpio_entry *out);

#endif /* LIBOS_CPIO_H */
