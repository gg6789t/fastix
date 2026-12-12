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
#include <fastix/fs_abi.h>
#include <fastix/futex_abi.h>
#include <fastix/mman.h>
#include <fastix/net_proto.h>
#include <fastix/poll_abi.h>
#include <fastix/signal_abi.h>
#include <fastix/sys_abi.h>
#include <fastix/time_abi.h>
#include <fastix/tty_proto.h>
#include <fastix_sys/syscall.h>

enum {
    FX_OFF_SI_PID = offsetof(struct fastix_siginfo, si_pid),
    FX_OFF_SI_UID = offsetof(struct fastix_siginfo, si_uid),
    FX_OFF_SI_STATUS = offsetof(struct fastix_siginfo, si_status),
    FX_OFF_SI_VALUE = offsetof(struct fastix_siginfo, si_value),
    FX_OFF_SI_ADDR = offsetof(struct fastix_siginfo, si_addr),
    FX_OFF_SI_TIMERID = offsetof(struct fastix_siginfo, si_timerid),
};

#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/signalfd.h>
#include <sys/sysinfo.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/times.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <termios.h>
#include <time.h>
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
_Static_assert(FASTIX_ESTALEFD == 4095, "syscall_cp.s ESTALEFD constant");
_Static_assert(FASTIX_ENOSYS == 38, "clone.s ENOSYS constant");

/* Prove musl's Step 5D structs and constants match include/fastix/. */
_Static_assert(sizeof(struct utsname) == sizeof(struct fastix_utsname), "utsname size");
_Static_assert(sizeof(struct rlimit) == sizeof(struct fastix_rlimit), "rlimit size");
_Static_assert(RLIM_NLIMITS == FASTIX_RLIM_NLIMITS && RLIM_INFINITY == FASTIX_RLIM_INFINITY &&
                   RLIMIT_DATA == FASTIX_RLIMIT_DATA && RLIMIT_STACK == FASTIX_RLIMIT_STACK &&
                   RLIMIT_NPROC == FASTIX_RLIMIT_NPROC && RLIMIT_NOFILE == FASTIX_RLIMIT_NOFILE &&
                   RLIMIT_AS == FASTIX_RLIMIT_AS,
               "rlimit constants");
_Static_assert(sizeof(struct flock) == sizeof(struct fastix_flock) &&
                   offsetof(struct flock, l_type) == offsetof(struct fastix_flock, l_type) &&
                   offsetof(struct flock, l_whence) == offsetof(struct fastix_flock, l_whence) &&
                   offsetof(struct flock, l_start) == offsetof(struct fastix_flock, l_start) &&
                   offsetof(struct flock, l_len) == offsetof(struct fastix_flock, l_len) &&
                   offsetof(struct flock, l_pid) == offsetof(struct fastix_flock, l_pid) &&
                   F_GETLK == FASTIX_F_GETLK && F_SETLK == FASTIX_F_SETLK &&
                   F_SETLKW == FASTIX_F_SETLKW && F_RDLCK == FASTIX_F_RDLCK &&
                   F_WRLCK == FASTIX_F_WRLCK && F_UNLCK == FASTIX_F_UNLCK,
               "flock ABI");
_Static_assert(sizeof(struct tms) == sizeof(struct fastix_tms), "tms size");
_Static_assert(offsetof(struct rusage, ru_nivcsw) + sizeof(long) == sizeof(struct fastix_rusage) &&
                   offsetof(struct rusage, ru_maxrss) ==
                       offsetof(struct fastix_rusage, ru_maxrss) &&
                   RUSAGE_SELF == FASTIX_RUSAGE_SELF && RUSAGE_CHILDREN == FASTIX_RUSAGE_CHILDREN &&
                   RUSAGE_THREAD == FASTIX_RUSAGE_THREAD,
               "rusage ABI");
_Static_assert(sizeof(struct statfs) == sizeof(struct fastix_statfs) &&
                   offsetof(struct statfs, f_namelen) ==
                       offsetof(struct fastix_statfs, f_namelen) &&
                   offsetof(struct statfs, f_frsize) == offsetof(struct fastix_statfs, f_frsize),
               "statfs ABI");
_Static_assert(UTIME_NOW == FASTIX_UTIME_NOW && UTIME_OMIT == FASTIX_UTIME_OMIT, "UTIME_*");
_Static_assert(TIOCGWINSZ == FASTIX_TIOCGWINSZ && TCGETS == FASTIX_TCGETS &&
                   TCSETS == FASTIX_TCSETS && TCSETSW == FASTIX_TCSETSW &&
                   TCSETSF == FASTIX_TCSETSF && TCSBRK == FASTIX_TCSBRK &&
                   TCXONC == FASTIX_TCXONC && TCFLSH == FASTIX_TCFLSH &&
                   TIOCSCTTY == FASTIX_TIOCSCTTY && TIOCGPGRP == FASTIX_TIOCGPGRP &&
                   TIOCSPGRP == FASTIX_TIOCSPGRP && TIOCOUTQ == FASTIX_TIOCOUTQ &&
                   TIOCSWINSZ == FASTIX_TIOCSWINSZ && TIOCNOTTY == FASTIX_TIOCNOTTY &&
                   TIOCGSID == FASTIX_TIOCGSID && TIOCGPTN == FASTIX_TIOCGPTN &&
                   TIOCSPTLCK == FASTIX_TIOCSPTLCK && TIOCGPTLCK == FASTIX_TIOCGPTLCK &&
                   FIONREAD == FASTIX_FIONREAD && FIONBIO == FASTIX_FIONBIO &&
                   FIONCLEX == FASTIX_FIONCLEX && FIOCLEX == FASTIX_FIOCLEX,
               "ioctl constants");
_Static_assert(sizeof(struct termios) == sizeof(struct fastix_termios) &&
                   offsetof(struct termios, c_cc) == offsetof(struct fastix_termios, c_cc) &&
                   sizeof(struct winsize) == sizeof(struct fastix_winsize) &&
                   VINTR == FASTIX_VINTR && VQUIT == FASTIX_VQUIT && VERASE == FASTIX_VERASE &&
                   VKILL == FASTIX_VKILL && VEOF == FASTIX_VEOF && VTIME == FASTIX_VTIME &&
                   VMIN == FASTIX_VMIN && VSUSP == FASTIX_VSUSP && VEOL == FASTIX_VEOL &&
                   VWERASE == FASTIX_VWERASE && ISIG == FASTIX_ISIG && ICANON == FASTIX_ICANON &&
                   ECHO == FASTIX_ECHO && ECHOE == FASTIX_ECHOE && ECHOK == FASTIX_ECHOK &&
                   ECHONL == FASTIX_ECHONL && NOFLSH == FASTIX_NOFLSH && TOSTOP == FASTIX_TOSTOP &&
                   ECHOCTL == FASTIX_ECHOCTL && OPOST == FASTIX_OPOST && ONLCR == FASTIX_ONLCR &&
                   OCRNL == FASTIX_OCRNL && ONOCR == FASTIX_ONOCR && ONLRET == FASTIX_ONLRET &&
                   TAB3 == FASTIX_TAB3 && ICRNL == FASTIX_ICRNL && IGNCR == FASTIX_IGNCR &&
                   INLCR == FASTIX_INLCR && IXON == FASTIX_IXON && IXANY == FASTIX_IXANY &&
                   IUTF8 == FASTIX_IUTF8,
               "termios ABI");
_Static_assert(GRND_NONBLOCK == FASTIX_GRND_NONBLOCK && GRND_RANDOM == FASTIX_GRND_RANDOM,
               "GRND_*");
_Static_assert(MADV_NORMAL == FASTIX_MADV_NORMAL && MADV_RANDOM == FASTIX_MADV_RANDOM &&
                   MADV_SEQUENTIAL == FASTIX_MADV_SEQUENTIAL &&
                   MADV_WILLNEED == FASTIX_MADV_WILLNEED && MADV_DONTNEED == FASTIX_MADV_DONTNEED &&
                   MADV_FREE == FASTIX_MADV_FREE,
               "MADV_*");
_Static_assert(MREMAP_MAYMOVE == FASTIX_MREMAP_MAYMOVE && MREMAP_FIXED == FASTIX_MREMAP_FIXED &&
                   MREMAP_DONTUNMAP == FASTIX_MREMAP_DONTUNMAP,
               "MREMAP_*");
_Static_assert(CLOCK_PROCESS_CPUTIME_ID == FASTIX_CLOCK_PROCESS_CPUTIME_ID &&
                   CLOCK_THREAD_CPUTIME_ID == FASTIX_CLOCK_THREAD_CPUTIME_ID &&
                   CLOCK_MONOTONIC_RAW == FASTIX_CLOCK_MONOTONIC_RAW &&
                   CLOCK_REALTIME_COARSE == FASTIX_CLOCK_REALTIME_COARSE &&
                   CLOCK_MONOTONIC_COARSE == FASTIX_CLOCK_MONOTONIC_COARSE,
               "CLOCK_*");
_Static_assert(SCHED_OTHER == FASTIX_SCHED_OTHER && SCHED_FIFO == FASTIX_SCHED_FIFO &&
                   SCHED_RR == FASTIX_SCHED_RR,
               "SCHED_*");
_Static_assert(RB_AUTOBOOT == FASTIX_RB_AUTOBOOT && RB_HALT_SYSTEM == FASTIX_RB_HALT_SYSTEM &&
                   RB_POWER_OFF == FASTIX_RB_POWER_OFF,
               "RB_*");
_Static_assert(offsetof(struct sysinfo, mem_unit) == offsetof(struct fastix_sysinfo, mem_unit),
               "struct sysinfo layout mismatch");
_Static_assert(
    sizeof(struct sockaddr_un) == sizeof(struct fastix_sockaddr_un) &&
        sizeof(struct ucred) == sizeof(struct fastix_ucred) &&
        sizeof(struct linger) == sizeof(struct fastix_linger) &&
        sizeof(struct cmsghdr) == sizeof(struct fastix_cmsghdr) &&
        sizeof(struct msghdr) == sizeof(struct fastix_msghdr) &&
        offsetof(struct msghdr, msg_control) == offsetof(struct fastix_msghdr, msg_control) &&
        offsetof(struct msghdr, msg_flags) == offsetof(struct fastix_msghdr, msg_flags) &&
        AF_UNIX == FASTIX_AF_UNIX && AF_INET == FASTIX_AF_INET && AF_INET6 == FASTIX_AF_INET6 &&
        SOCK_STREAM == FASTIX_SOCK_STREAM && SOCK_DGRAM == FASTIX_SOCK_DGRAM &&
        SOCK_SEQPACKET == FASTIX_SOCK_SEQPACKET && SOCK_NONBLOCK == FASTIX_SOCK_NONBLOCK &&
        SOCK_CLOEXEC == FASTIX_SOCK_CLOEXEC && SHUT_RD == FASTIX_SHUT_RD &&
        SHUT_WR == FASTIX_SHUT_WR && SHUT_RDWR == FASTIX_SHUT_RDWR && MSG_PEEK == FASTIX_MSG_PEEK &&
        MSG_CTRUNC == FASTIX_MSG_CTRUNC && MSG_TRUNC == FASTIX_MSG_TRUNC &&
        MSG_DONTWAIT == FASTIX_MSG_DONTWAIT && MSG_EOR == FASTIX_MSG_EOR &&
        MSG_WAITALL == FASTIX_MSG_WAITALL && MSG_NOSIGNAL == FASTIX_MSG_NOSIGNAL &&
        MSG_CMSG_CLOEXEC == FASTIX_MSG_CMSG_CLOEXEC && SOL_SOCKET == FASTIX_SOL_SOCKET &&
        SO_REUSEADDR == FASTIX_SO_REUSEADDR && SO_TYPE == FASTIX_SO_TYPE &&
        SO_ERROR == FASTIX_SO_ERROR && SO_SNDBUF == FASTIX_SO_SNDBUF &&
        SO_RCVBUF == FASTIX_SO_RCVBUF && SO_LINGER == FASTIX_SO_LINGER &&
        SO_PASSCRED == FASTIX_SO_PASSCRED && SO_PEERCRED == FASTIX_SO_PEERCRED &&
        SO_RCVTIMEO == FASTIX_SO_RCVTIMEO && SO_SNDTIMEO == FASTIX_SO_SNDTIMEO &&
        SO_ACCEPTCONN == FASTIX_SO_ACCEPTCONN && SCM_RIGHTS == FASTIX_SCM_RIGHTS &&
        SCM_CREDENTIALS == FASTIX_SCM_CREDENTIALS,
    "socket ABI");
_Static_assert(sizeof(struct pollfd) == sizeof(struct fastix_pollfd) &&
                   sizeof(struct epoll_event) == sizeof(struct fastix_epoll_event) &&
                   offsetof(struct epoll_event, data) ==
                       offsetof(struct fastix_epoll_event, data) &&
                   sizeof(struct signalfd_siginfo) == sizeof(struct fastix_signalfd_siginfo) &&
                   POLLIN == FASTIX_POLLIN && POLLPRI == FASTIX_POLLPRI &&
                   POLLOUT == FASTIX_POLLOUT && POLLERR == FASTIX_POLLERR &&
                   POLLHUP == FASTIX_POLLHUP && POLLNVAL == FASTIX_POLLNVAL &&
                   POLLRDHUP == FASTIX_POLLRDHUP && EPOLLIN == FASTIX_POLLIN &&
                   EPOLLOUT == FASTIX_POLLOUT && EPOLLERR == FASTIX_POLLERR &&
                   EPOLLHUP == FASTIX_POLLHUP && EPOLLRDHUP == FASTIX_POLLRDHUP &&
                   EPOLLET == FASTIX_EPOLLET && EPOLLONESHOT == FASTIX_EPOLLONESHOT &&
                   EPOLL_CTL_ADD == FASTIX_EPOLL_CTL_ADD && EPOLL_CTL_DEL == FASTIX_EPOLL_CTL_DEL &&
                   EPOLL_CTL_MOD == FASTIX_EPOLL_CTL_MOD && TFD_NONBLOCK == FASTIX_TFD_NONBLOCK &&
                   TFD_CLOEXEC == FASTIX_TFD_CLOEXEC &&
                   TFD_TIMER_ABSTIME == FASTIX_TFD_TIMER_ABSTIME &&
                   SFD_NONBLOCK == FASTIX_SFD_NONBLOCK && SFD_CLOEXEC == FASTIX_SFD_CLOEXEC,
               "poll/epoll/timerfd/signalfd ABI");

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
    [SYS_accept] = FASTIX_SYS_accept4 + 1,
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

static long fastix_sched_prio(long n, long policy)
{
    if (policy == FASTIX_SCHED_OTHER) {
        return 0;
    }
    if (policy == FASTIX_SCHED_FIFO || policy == FASTIX_SCHED_RR) {
        return n == SYS_sched_get_priority_max ? 99 : 1;
    }
    return -FASTIX_EINVAL;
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
    const uint64_t args[6] = { (uint64_t)a, (uint64_t)b,
                               (uint64_t)c, n == SYS_accept ? 0u : (uint64_t)d,
                               (uint64_t)e, (uint64_t)f };
    uint32_t fnr = 0;
    if (n == SYS_clone) {
        return fastix_clone(args);
    }
    if (n == SYS_sched_get_priority_max || n == SYS_sched_get_priority_min) {
        return fastix_sched_prio(n, a);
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
    if (n == SYS_accept) {
        uint64_t a4[6] = { a[0], a[1], a[2], 0, a[4], a[5] };
        return fastix_syscall_cp_prep(fnr, a4, plan, done_res);
    }
    return fastix_syscall_cp_prep(fnr, a, plan, done_res);
}

/* Tail-called from syscall_cp.s when a cached procd read/write hits -FASTIX_ESTALEFD. */
__attribute__((visibility("hidden"))) long __fastix_cp_stale_fd(uint32_t nr, int32_t fd, void *buf,
                                                                uint64_t len, uint32_t new_owner)
{
    return (long)fastix_cp_stale_fd(nr, fd, buf, len, new_owner);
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
