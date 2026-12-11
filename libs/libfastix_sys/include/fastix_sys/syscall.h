/*
 * fastix_sys/syscall.h - the one entry point libc uses for every system call (Phase 5B).
 * Pure C (no seL4 headers), so musl's port can include it.
 */
#ifndef FASTIX_SYS_SYSCALL_H
#define FASTIX_SYS_SYSCALL_H

#include <stdint.h>

/* Prepared procd IPC for cancellation-point assembly (__cp_begin..__cp_end in syscall_cp.s). */
struct fastix_cp_plan {
    uint64_t ep;
    uint64_t msginfo;
    uint64_t mr[4];
};

/*
 * Runs Fastix system call `nr` (enum fastix_sysno) with Linux-style arguments a[0..5].
 * Clock and id reads are answered from the VDSO and procinfo pages, file calls go to vfsd
 * through this thread's I/O window, the rest to procd. Returns >= 0 or -errno.
 */
int64_t fastix_syscall(uint32_t nr, const uint64_t a[6]);

/*
 * Prepares a cancellation-point syscall `nr`. Returns 1 when the caller should run `svc #0`
 * directly with `*plan` inside [__cp_begin, __cp_end) (for blocking procd calls and procd-owned
 * pipe/eventfd read/write), or 0 when the call already finished with `*done_res`.
 */
int fastix_syscall_cp_prep(uint32_t nr, const uint64_t a[6], struct fastix_cp_plan *plan,
                           int64_t *done_res);

/* Handles a stale FD-owner hint after syscall_cp's direct procd svc #0 returns -FASTIX_ESTALEFD. */
int64_t fastix_cp_stale_fd(uint32_t nr, int32_t fd, void *buf, uint64_t len, uint32_t new_owner);

/* Creates a thread in procd (7-arg FASTIX_SYS_thread_create, incl. optional ptid pointer). */
int64_t fastix_thread_create(uint64_t entry, uint64_t stack, uint64_t arg, uint64_t tls,
                             uint64_t ctid, uint32_t flags, uint64_t ptid);

/* Stackless leaf-assembly helpers (arch/aarch64/fastix_sys_leaf.S). */
int64_t fastix_vfork_raw(void);
_Noreturn void fastix_unmapself_raw(void *base, uint64_t size);
_Noreturn void fastix_sigreturn_raw(void);

#endif /* FASTIX_SYS_SYSCALL_H */
