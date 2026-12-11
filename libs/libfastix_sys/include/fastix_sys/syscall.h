/*
 * fastix_sys/syscall.h - the one entry point libc uses for every system call (Phase 5B).
 * Pure C (no seL4 headers), so musl's port can include it.
 */
#ifndef FASTIX_SYS_SYSCALL_H
#define FASTIX_SYS_SYSCALL_H

#include <stdint.h>

/*
 * Runs Fastix system call `nr` (enum fastix_sysno) with Linux-style arguments a[0..5].
 * Clock and id reads are answered from the VDSO and procinfo pages, file calls go to vfsd
 * through this thread's I/O window, the rest to procd. Returns >= 0 or -errno.
 */
int64_t fastix_syscall(uint32_t nr, const uint64_t a[6]);

#endif /* FASTIX_SYS_SYSCALL_H */
