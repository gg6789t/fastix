/*
 * fastix/signal_abi.h - signal numbers, flags, si_code values, wait() status
 * encoding, and the user-stack signal frame / VDSO trampoline ABI.
 * Numbers match musl (AArch64/generic) so libc needs no translation table.
 */
#ifndef FASTIX_SIGNAL_ABI_H
#define FASTIX_SIGNAL_ABI_H

#define FASTIX_SIGHUP    1
#define FASTIX_SIGINT    2
#define FASTIX_SIGQUIT   3
#define FASTIX_SIGILL    4
#define FASTIX_SIGTRAP   5
#define FASTIX_SIGABRT   6
#define FASTIX_SIGBUS    7
#define FASTIX_SIGFPE    8
#define FASTIX_SIGKILL   9
#define FASTIX_SIGUSR1   10
#define FASTIX_SIGSEGV   11
#define FASTIX_SIGUSR2   12
#define FASTIX_SIGPIPE   13
#define FASTIX_SIGALRM   14
#define FASTIX_SIGTERM   15
#define FASTIX_SIGSTKFLT 16
#define FASTIX_SIGCHLD   17
#define FASTIX_SIGCONT   18
#define FASTIX_SIGSTOP   19
#define FASTIX_SIGTSTP   20
#define FASTIX_SIGTTIN   21
#define FASTIX_SIGTTOU   22
#define FASTIX_SIGURG    23
#define FASTIX_SIGXCPU   24
#define FASTIX_SIGXFSZ   25
#define FASTIX_SIGVTALRM 26
#define FASTIX_SIGPROF   27
#define FASTIX_SIGWINCH  28
#define FASTIX_SIGIO     29
#define FASTIX_SIGPWR    30
#define FASTIX_SIGSYS    31
#define FASTIX_SIGRTMIN  32
#define FASTIX_SIGRTMAX  64
#define FASTIX_NSIG      65 /* signals 1..64 */

/* Special handler values */
#define FASTIX_SIG_DFL 0ULL
#define FASTIX_SIG_IGN 1ULL

/* sigaction flags (match musl <signal.h>) */
#define FASTIX_SA_NOCLDSTOP 0x00000001ULL
#define FASTIX_SA_NOCLDWAIT 0x00000002ULL
#define FASTIX_SA_SIGINFO   0x00000004ULL
#define FASTIX_SA_ONSTACK   0x08000000ULL
#define FASTIX_SA_RESTART   0x10000000ULL
#define FASTIX_SA_NODEFER   0x40000000ULL
#define FASTIX_SA_RESETHAND 0x80000000ULL

/* sigprocmask how values */
#define FASTIX_SIG_BLOCK   0
#define FASTIX_SIG_UNBLOCK 1
#define FASTIX_SIG_SETMASK 2

/* sigaltstack flags & minimum size (matches musl AArch64 MINSIGSTKSZ) */
#define FASTIX_SS_ONSTACK  1
#define FASTIX_SS_DISABLE  2
#define FASTIX_MINSIGSTKSZ 6144

/* si_code values */
#define FASTIX_SI_USER   0
#define FASTIX_SI_KERNEL 0x80
#define FASTIX_SI_QUEUE  (-1)
#define FASTIX_SI_TIMER  (-2)
#define FASTIX_SI_TKILL  (-6)

#define FASTIX_ILL_ILLOPC  1
#define FASTIX_SEGV_MAPERR 1 /* address not mapped */
#define FASTIX_SEGV_ACCERR 2 /* mapped, but access not allowed */
#define FASTIX_BUS_ADRALN  1
#define FASTIX_BUS_ADRERR  2

#define FASTIX_CLD_EXITED    1
#define FASTIX_CLD_KILLED    2
#define FASTIX_CLD_STOPPED   5
#define FASTIX_CLD_CONTINUED 6

/* wait() status words (same encoding as musl's W* macros) */
#define FASTIX_W_EXITED(code)    (((code) & 0xff) << 8)
#define FASTIX_W_SIGNALED(sig)   ((sig) & 0x7f)
#define FASTIX_W_STOPPED(sig)    ((((sig) & 0xff) << 8) | 0x7f)
#define FASTIX_W_CONTINUED       0xffff
#define FASTIX_W_TERMSIG(st)     ((st) & 0x7f) /* 0 if it exited normally */
#define FASTIX_W_EXITCODE(st)    (((st) >> 8) & 0xff)
#define FASTIX_W_IFSTOPPED(st)   (((st) & 0xff) == 0x7f)
#define FASTIX_W_STOPSIG(st)     (((st) >> 8) & 0xff)
#define FASTIX_W_IFCONTINUED(st) ((st) == 0xffff)

/* Fixed VDSO code page offsets & signal frame offsets shared with assembly. */
#define FASTIX_VDSO_SIGENTER_OFF  0x100
#define FASTIX_VDSO_SIGRETURN_OFF 0x200
#define FASTIX_SIGFRAME_EP_OFF    16
#define FASTIX_SIGFRAME_FPU_OFF   640
#define FASTIX_FPSIMD_MAGIC       0x46508001u /* Linux AArch64 fpsimd_context magic */
#define FASTIX_FPU_FPSR_OFF       8           /* within struct fastix_fpu_state */
#define FASTIX_FPU_FPCR_OFF       12
#define FASTIX_FPU_V_OFF          16
#define FASTIX_SIGFRAME_MAGIC     0x465853494746524DULL

/* seL4_MessageInfo word for FASTIX_SYS_rt_sigreturn (label=85, length=1). */
#define FASTIX_SIGRETURN_MSGINFO ((85 << 12) | 1)

#ifndef __ASSEMBLER__

#include <stddef.h>
#include <stdint.h>

struct fastix_sigaction {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
};

struct fastix_sigaltstack {
    uint64_t ss_sp;
    int32_t ss_flags;
    uint32_t pad;
    uint64_t ss_size;
};

/* Matches musl/Linux AArch64 siginfo_t (128 bytes) so waitid/sigtimedwait/handlers need no copy. */
struct fastix_siginfo {
    int32_t si_signo;
    int32_t si_errno;
    int32_t si_code;
    uint32_t pad;
    union {
        uint8_t si_pad[112];
        uint64_t si_addr; /* fault signals (SIGSEGV/SIGBUS/SIGILL/SIGFPE) */
        struct {
            union {
                struct {
                    uint32_t si_pid;
                    uint32_t si_uid;
                };
                struct {
                    int32_t si_timerid;
                    int32_t si_overrun;
                };
            };
            union {
                int32_t si_status;
                uint64_t si_value;
            };
        };
    };
};

/* AArch64 NEON/FP state (matches struct fpsimd_context), saved & restored by VDSO trampoline. */
struct fastix_fpu_state {
    uint32_t magic;
    uint32_t size;
    uint32_t fpsr;
    uint32_t fpcr;
    uint64_t v[64]; /* q0..q31: 32 x 128-bit = 512 bytes */
};

/* Matches musl/Linux AArch64 mcontext_t (struct sigcontext, 4384 bytes). */
struct fastix_sigcontext {
    uint64_t fault_addr;
    uint64_t x[31]; /* x0..x30 */
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
    uint64_t pad;
    union {
        struct fastix_fpu_state fpu;
        uint8_t reserved[4096];
    };
};

/* Matches musl/Linux AArch64 ucontext_t (4560 bytes). */
struct fastix_ucontext {
    uint64_t uc_flags;
    uint64_t uc_link;
    struct fastix_sigaltstack uc_stack;
    uint64_t uc_sigmask[16]; /* sigset_t (128 bytes); word 0 holds signals 1..64 */
    uint64_t uc_pad;         /* aligns uc_mcontext to 16 bytes (offset 176) */
    struct fastix_sigcontext uc_mcontext;
};

/*
 * IPC buffer message words procd saves in each signal frame and restores on sigreturn:
 * arguments 5+ of a call and reply words 5+ live there, not in registers, so a handler's own
 * calls would overwrite them for the call it interrupted (one about to start, restarting, or
 * just answered).
 */
#define FASTIX_SIGFRAME_MR_FIRST 4u
#define FASTIX_SIGFRAME_MR_COUNT 4u

struct fastix_sigframe {
    uint64_t magic;
    uint64_t handler;
    uint64_t procd_ep;
    uint64_t saved_on_altstack;
    uint64_t tls; /* saved user TLS register (e.g. AArch64 TPIDR_EL0) */
    uint64_t pad;
    struct fastix_siginfo info;
    struct fastix_ucontext uc;
    uint64_t saved_mr[FASTIX_SIGFRAME_MR_COUNT]; /* IPC buffer msg[MR_FIRST..] */
};

static inline uint64_t fastix_sig_bit(int sig)
{
    return 1ULL << (unsigned)(sig - 1);
}

_Static_assert(sizeof(struct fastix_siginfo) == 128, "siginfo size mismatch");
_Static_assert(offsetof(struct fastix_siginfo, si_pid) == 16, "si_pid offset mismatch");
_Static_assert(offsetof(struct fastix_siginfo, si_uid) == 20, "si_uid offset mismatch");
_Static_assert(offsetof(struct fastix_siginfo, si_status) == 24, "si_status offset mismatch");
_Static_assert(offsetof(struct fastix_siginfo, si_value) == 24, "si_value offset mismatch");
_Static_assert(offsetof(struct fastix_siginfo, si_addr) == 16, "si_addr offset mismatch");
_Static_assert(offsetof(struct fastix_siginfo, si_timerid) == 16, "si_timerid offset mismatch");
_Static_assert(sizeof(struct fastix_ucontext) == 4560, "ucontext size mismatch");
_Static_assert(offsetof(struct fastix_ucontext, uc_sigmask) == 40, "uc_sigmask offset mismatch");
_Static_assert(offsetof(struct fastix_ucontext, uc_mcontext) == 176, "uc_mcontext offset mismatch");
_Static_assert(offsetof(struct fastix_sigcontext, pc) == 264, "sigcontext pc offset mismatch");
_Static_assert(offsetof(struct fastix_sigframe, procd_ep) == FASTIX_SIGFRAME_EP_OFF,
               "sigframe procd_ep offset mismatch");
_Static_assert(offsetof(struct fastix_sigframe, uc) +
                       offsetof(struct fastix_ucontext, uc_mcontext) +
                       offsetof(struct fastix_sigcontext, fpu) ==
                   FASTIX_SIGFRAME_FPU_OFF,
               "sigframe FPU offset mismatch");
_Static_assert((FASTIX_SIGFRAME_FPU_OFF & 15) == 0, "FPU state must be 16-byte aligned");
_Static_assert(offsetof(struct fastix_fpu_state, fpsr) == FASTIX_FPU_FPSR_OFF,
               "fpsr offset mismatch");
_Static_assert(offsetof(struct fastix_fpu_state, fpcr) == FASTIX_FPU_FPCR_OFF,
               "fpcr offset mismatch");
_Static_assert(offsetof(struct fastix_fpu_state, v) == FASTIX_FPU_V_OFF, "v offset mismatch");
_Static_assert(sizeof(struct fastix_fpu_state) == 528, "fpsimd_context size mismatch");

#endif /* !__ASSEMBLER__ */

#endif /* FASTIX_SIGNAL_ABI_H */
