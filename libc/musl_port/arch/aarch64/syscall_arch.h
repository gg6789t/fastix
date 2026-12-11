/*
 * syscall_arch.h (Fastix) - replaces musl's arch/aarch64/syscall_arch.h. System calls go
 * to __fastix_syscall (src/fastix/syscall.c), never "svc 0". No VDSO symbol lookup:
 * libfastix_sys reads the clock page itself (docs/adr/0008-syscall-bridge.md).
 */
#define __SYSCALL_LL_E(x) (x)
#define __SYSCALL_LL_O(x) (x)

hidden long __fastix_syscall(long, long, long, long, long, long, long);

static inline long __syscall0(long n)
{
    return __fastix_syscall(n, 0, 0, 0, 0, 0, 0);
}

static inline long __syscall1(long n, long a)
{
    return __fastix_syscall(n, a, 0, 0, 0, 0, 0);
}

static inline long __syscall2(long n, long a, long b)
{
    return __fastix_syscall(n, a, b, 0, 0, 0, 0);
}

static inline long __syscall3(long n, long a, long b, long c)
{
    return __fastix_syscall(n, a, b, c, 0, 0, 0);
}

static inline long __syscall4(long n, long a, long b, long c, long d)
{
    return __fastix_syscall(n, a, b, c, d, 0, 0);
}

static inline long __syscall5(long n, long a, long b, long c, long d, long e)
{
    return __fastix_syscall(n, a, b, c, d, e, 0);
}

static inline long __syscall6(long n, long a, long b, long c, long d, long e, long f)
{
    return __fastix_syscall(n, a, b, c, d, e, f);
}

#define IPC_64 0
