/*
 * fastix_sys_leaf.S - AArch64 stackless leaf seL4 calls for musl's vfork, __unmapself,
 * and __restore_rt. Never allocates a stack frame (vfork shares the parent's stack;
 * __unmapself has just unmapped its own stack).
 */
#include <arch/sel4_sysno.h>
#include <fastix/abi.h>
#include <fastix/cspace.h>

/* Loads fastix_cptr_thread_ep(tpidrro_el0) into \reg using \tmp; touches no stack. */
.macro load_procd_ep reg, tmp
    mrs     \reg, tpidrro_el0
    cbnz    \reg, 1f
    mov     \reg, #FASTIX_CAP_PROCD_EP_MAIN
    lsl     \reg, \reg, #FASTIX_CSPACE_L2_BITS
    b       2f
1:
    mov     \tmp, #FASTIX_CAP_THREAD_CNODE
    lsl     \reg, \reg, #1
    orr     \reg, \reg, \tmp, lsl #FASTIX_CSPACE_L2_BITS
2:
.endm

    .text
    .balign 4

/*
 * int64_t fastix_vfork_raw(void)
 * Issues FASTIX_SYS_vfork using zero stack and only x0..x7 (x8..x30 and sp preserved).
 * Returns 0 in child, child_pid or -errno in parent.
 */
    .global fastix_vfork_raw
    .type   fastix_vfork_raw, %function
fastix_vfork_raw:
    load_procd_ep x0, x1
    movz    x1, #(FASTIX_VFORK_MSGINFO & 0xFFFF)
    movk    x1, #((FASTIX_VFORK_MSGINFO >> 16) & 0xFFFF), lsl #16
    mov     x2, #0
    mov     x3, #0
    mov     x4, #0
    mov     x5, #0
    mov     x6, #0
    mov     x7, #ARCH_SEL4_SYS_CALL
    svc     #0
    mov     x0, x2
    ret

/*
 * _Noreturn void fastix_unmapself_raw(void *base, uint64_t size)
 * Unmaps the calling detached thread's own stack and calls FASTIX_SYS_exit(0) without
 * touching memory in between.
 */
    .global fastix_unmapself_raw
    .type   fastix_unmapself_raw, %function
fastix_unmapself_raw:
    mov     x2, x0
    mov     x3, x1
    load_procd_ep x9, x1
    mov     x0, x9
    movz    x1, #(FASTIX_MUNMAP_MSGINFO & 0xFFFF)
    movk    x1, #((FASTIX_MUNMAP_MSGINFO >> 16) & 0xFFFF), lsl #16
    mov     x4, #0
    mov     x5, #0
    mov     x6, #0
    mov     x7, #ARCH_SEL4_SYS_CALL
    svc     #0

    mov     x0, x9
    movz    x1, #(FASTIX_EXIT_MSGINFO & 0xFFFF)
    movk    x1, #((FASTIX_EXIT_MSGINFO >> 16) & 0xFFFF), lsl #16
    mov     x2, #0
    mov     x3, #0
    mov     x4, #0
    mov     x5, #0
    mov     x6, #0
    mov     x7, #ARCH_SEL4_SYS_CALL
    svc     #0
1:  b       1b

/*
 * _Noreturn void fastix_sigreturn_raw(void)
 * Fallback for musl's __restore/__restore_rt: jumps straight to the VDSO sigreturn trampoline
 * without modifying sp (which already points to struct fastix_sigframe).
 */
    .global fastix_sigreturn_raw
    .type   fastix_sigreturn_raw, %function
fastix_sigreturn_raw:
    adrp    x9, fastix_vdso_sigreturn_pc
    ldr     x9, [x9, :lo12:fastix_vdso_sigreturn_pc]
    br      x9
