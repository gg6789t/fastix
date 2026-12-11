/*
 * syscall.c - musl's system calls on Fastix (docs/adr/0008-syscall-bridge.md).
 * musl keeps Linux's SYS_* numbers; this maps each to its Fastix number and calls
 * libfastix_sys. The few Linux calls with no Fastix twin are handled here.
 */
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>

/* Include signal_abi.h before musl <signal.h>, which #defines si_pid/si_addr/... as macros. */
#include <fastix/abi.h>
#include <fastix/errno.h>
#include <fastix/futex_abi.h>
#include <fastix/signal_abi.h>
#include <fastix_sys/syscall.h>

enum {
    FX_OFF_SI_PID = offsetof(struct fastix_siginfo, si_pid),
    FX_OFF_SI_UID = offsetof(struct fastix_siginfo, si_uid),
    FX_OFF_SI_STATUS = offsetof(struct fastix_siginfo, si_status),
    FX_OFF_SI_VALUE = offsetof(struct fastix_siginfo, si_value),
    FX_OFF_SI_ADDR = offsetof(struct fastix_siginfo, si_addr),
    FX_OFF_SI_TIMERID = offsetof(struct fastix_siginfo, si_timerid),
};

#include <sched.h>
#include <signal.h>
#include <sys/syscall.h>
#include <ucontext.h>

/* Prove musl's AArch64 signal/clone ABIs match Fastix's headers and assembly constants. */
_Static_assert(sizeof(siginfo_t) == sizeof(struct fastix_siginfo), "siginfo_t size");
_Static_assert(offsetof(siginfo_t, si_pid) == FX_OFF_SI_PID, "si_pid");
_Static_assert(offsetof(siginfo_t, si_uid) == FX_OFF_SI_UID, "si_uid");
_Static_assert(offsetof(siginfo_t, si_status) == FX_OFF_SI_STATUS, "si_status");
_Static_assert(offsetof(siginfo_t, si_value) == FX_OFF_SI_VALUE, "si_value");
_Static_assert(offsetof(siginfo_t, si_addr) == FX_OFF_SI_ADDR, "si_addr");
_Static_assert(offsetof(siginfo_t, si_timerid) == FX_OFF_SI_TIMERID, "si_timerid");
_Static_assert(sizeof(ucontext_t) == sizeof(struct fastix_ucontext), "ucontext_t size");
_Static_assert(offsetof(ucontext_t, uc_sigmask) == offsetof(struct fastix_ucontext, uc_sigmask),
               "uc_sigmask");
_Static_assert(offsetof(ucontext_t, uc_mcontext) == offsetof(struct fastix_ucontext, uc_mcontext),
               "uc_mcontext");
_Static_assert(offsetof(mcontext_t, pc) == offsetof(struct fastix_sigcontext, pc), "mcontext pc");
_Static_assert(offsetof(mcontext_t, sp) == offsetof(struct fastix_sigcontext, sp), "mcontext sp");
_Static_assert(offsetof(mcontext_t, regs) == offsetof(struct fastix_sigcontext, x),
               "mcontext regs");
_Static_assert(offsetof(mcontext_t, __reserved) == offsetof(struct fastix_sigcontext, reserved),
               "mcontext reserved");
_Static_assert(sizeof(struct fpsimd_context) == sizeof(struct fastix_fpu_state), "fpsimd_context");
_Static_assert(MINSIGSTKSZ == FASTIX_MINSIGSTKSZ, "MINSIGSTKSZ");
_Static_assert(CLONE_VM == 0x00000100 && CLONE_VFORK == 0x00004000 && CLONE_THREAD == 0x00010000,
               "clone.s bit positions");
_Static_assert(CLONE_SETTLS == FASTIX_CLONE_SETTLS &&
                   CLONE_PARENT_SETTID == FASTIX_CLONE_PARENT_SETTID &&
                   CLONE_CHILD_CLEARTID == FASTIX_CLONE_CHILD_CLEARTID &&
                   CLONE_CHILD_SETTID == FASTIX_CLONE_CHILD_SETTID,
               "CLONE_* thread flags");
_Static_assert(FASTIX_EPAGEIN == 4094, "syscall_cp.s EPAGEIN constant");
_Static_assert(FASTIX_ENOSYS == 38, "clone.s ENOSYS constant");

/* Fastix number + 1 for each Linux SYS_* number (0 = no Fastix call). */
#define MAP(name) [SYS_##name] = FASTIX_SYS_##name + 1

static const uint16_t sysmap[] = {
    MAP(exit),
    MAP(exit_group),
    MAP(execve),
    MAP(execveat),
    MAP(wait4),
    MAP(waitid),
    MAP(set_tid_address),
    MAP(getpid),
    MAP(getppid),
    MAP(gettid),
    MAP(getpgid),
    MAP(setpgid),
    MAP(getsid),
    MAP(setsid),
    MAP(getuid),
    MAP(geteuid),
    MAP(getgid),
    MAP(getegid),
    MAP(setuid),
    MAP(setreuid),
    MAP(setresuid),
    MAP(getresuid),
    MAP(setgid),
    MAP(setregid),
    MAP(setresgid),
    MAP(getresgid),
    MAP(getgroups),
    MAP(setgroups),
    MAP(umask),
    MAP(getrlimit),
    MAP(setrlimit),
    MAP(prlimit64),
    MAP(getrusage),
    MAP(times),
    MAP(brk),
    MAP(mmap),
    MAP(munmap),
    MAP(mprotect),
    MAP(mremap),
    MAP(msync),
    MAP(madvise),
    MAP(mincore),
    MAP(mlock),
    MAP(munlock),
    MAP(rt_sigaction),
    MAP(rt_sigprocmask),
    MAP(rt_sigpending),
    MAP(rt_sigsuspend),
    MAP(rt_sigtimedwait),
    MAP(rt_sigreturn),
    MAP(sigaltstack),
    MAP(kill),
    MAP(tkill),
    MAP(tgkill),
    MAP(rt_sigqueueinfo),
    MAP(signalfd4),
    MAP(clock_gettime),
    MAP(clock_settime),
    MAP(clock_getres),
    MAP(clock_nanosleep),
    MAP(nanosleep),
    MAP(setitimer),
    MAP(getitimer),
    MAP(timer_create),
    MAP(timer_settime),
    MAP(timer_gettime),
    MAP(timer_getoverrun),
    MAP(timer_delete),
    MAP(timerfd_create),
    MAP(timerfd_settime),
    MAP(timerfd_gettime),
    MAP(sched_yield),
    MAP(sched_getparam),
    MAP(sched_setparam),
    MAP(sched_getscheduler),
    MAP(sched_setscheduler),
    MAP(sched_getaffinity),
    MAP(sched_setaffinity),
    MAP(getpriority),
    MAP(setpriority),
    MAP(futex),
    MAP(set_robust_list),
    MAP(get_robust_list),
    MAP(pipe2),
    MAP(eventfd2),
    MAP(mq_open),
    MAP(mq_unlink),
    MAP(mq_timedsend),
    MAP(mq_timedreceive),
    MAP(mq_getsetattr),
    MAP(semget),
    MAP(semop),
    MAP(semctl),
    MAP(shmget),
    MAP(shmat),
    MAP(shmdt),
    MAP(shmctl),
    MAP(openat),
    MAP(close),
    MAP(read),
    MAP(write),
    MAP(pread64),
    MAP(pwrite64),
    MAP(readv),
    MAP(writev),
    MAP(preadv),
    MAP(pwritev),
    MAP(lseek),
    MAP(dup),
    MAP(dup3),
    MAP(fcntl),
    MAP(ioctl),
    MAP(flock),
    MAP(fsync),
    MAP(fdatasync),
    MAP(sync),
    MAP(syncfs),
    MAP(truncate),
    MAP(ftruncate),
    MAP(fallocate),
    MAP(fstat),
    MAP(newfstatat),
    MAP(statfs),
    MAP(fstatfs),
    MAP(faccessat),
    MAP(fchmod),
    MAP(fchmodat),
    MAP(fchown),
    MAP(fchownat),
    MAP(utimensat),
    MAP(mkdirat),
    MAP(mknodat),
    MAP(unlinkat),
    MAP(renameat2),
    /* Linux renameat (used by rename()) is renameat2 with flags 0; musl passes 0 there. */
    [SYS_renameat] = FASTIX_SYS_renameat2 + 1,
    MAP(linkat),
    MAP(symlinkat),
    MAP(readlinkat),
    MAP(getdents64),
    MAP(getcwd),
    MAP(chdir),
    MAP(fchdir),
    MAP(chroot),
    MAP(mount),
    MAP(umount2),
    MAP(pivot_root),
    MAP(sendfile),
    MAP(copy_file_range),
    MAP(socket),
    MAP(socketpair),
    MAP(bind),
    MAP(listen),
    MAP(accept4),
    MAP(connect),
    MAP(getsockname),
    MAP(getpeername),
    MAP(sendto),
    MAP(recvfrom),
    MAP(sendmsg),
    MAP(recvmsg),
    MAP(setsockopt),
    MAP(getsockopt),
    MAP(shutdown),
    MAP(ppoll),
    MAP(pselect6),
    MAP(epoll_create1),
    MAP(epoll_ctl),
    MAP(epoll_pwait),
    MAP(uname),
    MAP(sethostname),
    MAP(setdomainname),
    MAP(getrandom),
    MAP(sysinfo),
    MAP(reboot),
    MAP(syslog),
    MAP(prctl),
};

/* Linux clone(): plain fork (SIGCHLD, no new stack); thread/vfork go through clone.s. */
static long fastix_clone(const uint64_t a[6])
{
    if (a[0] == SIGCHLD && a[1] == 0) {
        return (long)fastix_syscall(FASTIX_SYS_fork, a);
    }
    return -FASTIX_ENOSYS;
}

static int map_sysno(long n, uint32_t *out)
{
    if (n < 0 || (unsigned long)n >= sizeof(sysmap) / sizeof(sysmap[0]) || sysmap[n] == 0) {
        return 0;
    }
    *out = sysmap[n] - 1u;
    return 1;
}

__attribute__((visibility("hidden"))) long __fastix_syscall(long n, long a, long b, long c, long d,
                                                            long e, long f)
{
    const uint64_t args[6] = { (uint64_t)a, (uint64_t)b, (uint64_t)c,
                               (uint64_t)d, (uint64_t)e, (uint64_t)f };
    uint32_t fnr = 0;
    if (n == SYS_clone) {
        return fastix_clone(args);
    }
    if (!map_sysno(n, &fnr)) {
        return -FASTIX_ENOSYS;
    }
    return (long)fastix_syscall(fnr, args);
}

/* Called from syscall_cp.s before [__cp_begin, __cp_end): 1 = run svc #0 with *plan, 0 = done. */
__attribute__((visibility("hidden"))) int
__fastix_cp_prep(long n, const uint64_t a[6], struct fastix_cp_plan *plan, int64_t *done_res)
{
    uint32_t fnr = 0;
    if (n == SYS_clone) {
        *done_res = fastix_clone(a);
        return 0;
    }
    if (!map_sysno(n, &fnr)) {
        *done_res = -FASTIX_ENOSYS;
        return 0;
    }
    return fastix_syscall_cp_prep(fnr, a, plan, done_res);
}

/* Called from clone.s for CLONE_THREAD (pthread_create). */
__attribute__((visibility("hidden"))) long __fastix_clone_thread(uint64_t entry, uint64_t sp,
                                                                 uint32_t flags, uint64_t ptid,
                                                                 uint64_t tls, uint64_t ctid)
{
    uint32_t mask = FASTIX_CLONE_SETTLS | FASTIX_CLONE_PARENT_SETTID | FASTIX_CLONE_CHILD_CLEARTID |
                    FASTIX_CLONE_CHILD_SETTID;
    return (long)fastix_thread_create(entry, sp, 0, tls, ctid, flags & mask, ptid);
}

/* Called from clone.s for non-CLONE_VM fork on a supplied child stack (faccessat, clone(2)). */
__attribute__((visibility("hidden"))) long __fastix_clone_fork(void)
{
    const uint64_t z[6] = { 0 };
    return (long)fastix_syscall(FASTIX_SYS_fork, z);
}

/* Called from clone.s when the child/thread start function returns. */
__attribute__((visibility("hidden"))) _Noreturn void __fastix_clone_exit(long code)
{
    const uint64_t a[6] = { (uint64_t)code, 0, 0, 0, 0, 0 };
    for (;;) {
        (void)fastix_syscall(FASTIX_SYS_exit, a);
    }
}
