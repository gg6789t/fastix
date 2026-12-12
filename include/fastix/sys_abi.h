/*
 * fastix/sys_abi.h - user-visible system/resource/scheduling ABI: utsname, rlimit, tms,
 * rusage, getrandom flags, and sched policies. Values and layouts match Linux/musl AArch64.
 */
#ifndef FASTIX_SYS_ABI_H
#define FASTIX_SYS_ABI_H

#include <stdint.h>

#include <fastix/time_abi.h>

/* getrandom() flags */
#define FASTIX_GRND_NONBLOCK 1u
#define FASTIX_GRND_RANDOM   2u

/* Scheduling policies (match musl <sched.h>) */
#define FASTIX_SCHED_OTHER 0
#define FASTIX_SCHED_FIFO  1
#define FASTIX_SCHED_RR    2

/* Resource limits (match musl <sys/resource.h>) */
#define FASTIX_RLIM_INFINITY     (~0ULL)
#define FASTIX_RLIMIT_CPU        0
#define FASTIX_RLIMIT_FSIZE      1
#define FASTIX_RLIMIT_DATA       2
#define FASTIX_RLIMIT_STACK      3
#define FASTIX_RLIMIT_CORE       4
#define FASTIX_RLIMIT_RSS        5
#define FASTIX_RLIMIT_NPROC      6
#define FASTIX_RLIMIT_NOFILE     7
#define FASTIX_RLIMIT_MEMLOCK    8
#define FASTIX_RLIMIT_AS         9
#define FASTIX_RLIMIT_LOCKS      10
#define FASTIX_RLIMIT_SIGPENDING 11
#define FASTIX_RLIMIT_MSGQUEUE   12
#define FASTIX_RLIMIT_NICE       13
#define FASTIX_RLIMIT_RTPRIO     14
#define FASTIX_RLIMIT_RTTIME     15
#define FASTIX_RLIM_NLIMITS      16

/* getrusage() who values */
#define FASTIX_RUSAGE_SELF     0
#define FASTIX_RUSAGE_CHILDREN (-1)
#define FASTIX_RUSAGE_THREAD   1

#define FASTIX_UTS_LEN 65u

struct fastix_utsname {
    char sysname[FASTIX_UTS_LEN];
    char nodename[FASTIX_UTS_LEN];
    char release[FASTIX_UTS_LEN];
    char version[FASTIX_UTS_LEN];
    char machine[FASTIX_UTS_LEN];
    char domainname[FASTIX_UTS_LEN];
};
_Static_assert(sizeof(struct fastix_utsname) == 390, "struct utsname size mismatch");

struct fastix_rlimit {
    uint64_t rlim_cur;
    uint64_t rlim_max;
};
_Static_assert(sizeof(struct fastix_rlimit) == 16, "struct rlimit size mismatch");

struct fastix_tms {
    int64_t tms_utime;
    int64_t tms_stime;
    int64_t tms_cutime;
    int64_t tms_cstime;
};
_Static_assert(sizeof(struct fastix_tms) == 32, "struct tms size mismatch");

/* Kernel rusage layout (144 bytes); musl appends 16 reserved longs after ru_nivcsw. */
struct fastix_rusage {
    struct fastix_timeval ru_utime;
    struct fastix_timeval ru_stime;
    int64_t ru_maxrss;
    int64_t ru_ixrss;
    int64_t ru_idrss;
    int64_t ru_isrss;
    int64_t ru_minflt;
    int64_t ru_majflt;
    int64_t ru_nswap;
    int64_t ru_inblock;
    int64_t ru_oublock;
    int64_t ru_msgsnd;
    int64_t ru_msgrcv;
    int64_t ru_nsignals;
    int64_t ru_nvcsw;
    int64_t ru_nivcsw;
};
_Static_assert(sizeof(struct fastix_rusage) == 144, "struct rusage kernel size mismatch");

/* reboot(2) magic and commands (match Linux/musl <sys/reboot.h>) */
#define FASTIX_REBOOT_MAGIC1  0xfee1deadU
#define FASTIX_REBOOT_MAGIC2  672274793U
#define FASTIX_RB_AUTOBOOT    0x01234567U
#define FASTIX_RB_HALT_SYSTEM 0xcdef0123U
#define FASTIX_RB_POWER_OFF   0x4321fedcU

/* Kernel sysinfo layout (112 bytes; musl appends 256 reserved bytes after mem_unit). */
struct fastix_sysinfo {
    uint64_t uptime;
    uint64_t loads[3];
    uint64_t totalram;
    uint64_t freeram;
    uint64_t sharedram;
    uint64_t bufferram;
    uint64_t totalswap;
    uint64_t freeswap;
    uint16_t procs;
    uint16_t pad;
    uint32_t _pad2;
    uint64_t totalhigh;
    uint64_t freehigh;
    uint32_t mem_unit;
    uint32_t _pad3;
};
_Static_assert(sizeof(struct fastix_sysinfo) == 112, "struct sysinfo kernel size mismatch");

#endif /* FASTIX_SYS_ABI_H */
