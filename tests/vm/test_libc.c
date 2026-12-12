/*
 * test_libc.c - Phase 5B QEMU tests: programs built with fastix-cc against musl run on Fastix.
 * Each program runs with stdout and stderr on a pipe; the test checks its exact output, its
 * exit status, and that a second run leaves procd's and vfsd's counters unchanged.
 */
#include <stdbool.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/errno.h>
#include <fastix_sys/sys.h>
#include <libos/kprint.h>
#include <libos/mem.h>

#include "vfsutil.h"
#include "vmtest.h"

#define OUT_MAX 4096

struct run {
    char out[OUT_MAX];
    int64_t len;
    int status;
};

/* Makes `fd` a copy of `wr` (vmtest has no stdio, so the pipe itself may already be 1 or 2). */
static bool dup_to(int32_t wr, int32_t fd)
{
    return wr == fd || v_dup3(wr, fd, 0) == fd;
}

static _Noreturn void child_exec(const char *path, int32_t wr)
{
    if (!dup_to(wr, 1) || !dup_to(wr, 2)) {
        vmtest_exit(126);
    }
    if (wr > 2) {
        (void)v_close(wr);
    }
    const char *argv[] = { path, NULL };
    const char *envp[] = { "FASTIX=1", NULL };
    (void)fastix_sys3(FASTIX_SYS_execve, (uint64_t)(uintptr_t)path, (uint64_t)(uintptr_t)argv,
                      (uint64_t)(uintptr_t)envp);
    vmtest_exit(127);
}

/* Runs `path` with its stdout and stderr on a pipe and collects both. */
static bool run_capture(const char *path, struct run *r)
{
    int32_t fds[2];
    r->len = 0;
    r->status = -1;
    if (fastix_sys2(FASTIX_SYS_pipe2, (uint64_t)(uintptr_t)fds, 0) != 0) {
        return false;
    }
    int64_t pid = fastix_sys0(FASTIX_SYS_fork);
    if (pid == 0) {
        (void)v_close(fds[0]);
        child_exec(path, fds[1]);
    }
    (void)v_close(fds[1]);
    for (;;) {
        int64_t n = v_read(fds[0], r->out + r->len, (uint64_t)(OUT_MAX - 1 - r->len));
        if (n <= 0) {
            break;
        }
        r->len += n;
    }
    r->out[r->len] = '\0';
    (void)v_close(fds[0]);
    return pid > 0 && vmtest_wait4(pid, &r->status, 0) == pid;
}

/* On a mismatch, show what the program printed (the test log is the only place to see it). */
static bool expect(const struct run *r, const char *want, int want_status)
{
    bool ok = str_same(r->out, want) && r->status == FASTIX_W_EXITED(want_status);
    if (!ok) {
        kprint_str("libc test output: [");
        kprint_str(r->out);
        kprint_str("] status=");
        kprint_u64((uint64_t)(uint32_t)r->status);
        kprint_str("\n");
    }
    return ok;
}

/* Runs a program twice; the second run must leave no objects behind. */
static void t_program(const char *name, const char *path, const char *want)
{
    static struct run r;
    bool ok = run_capture(path, &r) && expect(&r, want, 0);
    struct vm_test_stats pbefore = vmtest_get_stats();
    struct vfs_counts vbefore = v_counts();
    ok &= run_capture(path, &r) && expect(&r, want, 0);
    ok &= v_same_counts(vbefore, v_counts()) && vmtest_same_stats(pbefore, vmtest_get_stats());
    vmtest_report(name, ok);
}

/* Runs libc_fdcache and also verifies vfsd saw almost zero -ESTALEFD detours (>3300 pipe calls). */
static void t_fdcache(void)
{
    static struct run r;
    const char *want = "libc_fdcache: 22 checks, 0 failed\n";
    bool ok = run_capture("/bin/libc_fdcache", &r) && expect(&r, want, 0);
    struct vm_test_stats pbefore = vmtest_get_stats();
    struct vfs_counts vbefore = v_counts();
    uint64_t stale_before = v_stale_count();
    ok &= run_capture("/bin/libc_fdcache", &r) && expect(&r, want, 0);
    uint64_t stale_delta = v_stale_count() - stale_before;
    kprint_str("  libc_fdcache vfsd stale detours=");
    kprint_u64(stale_delta);
    kprint_str("\n");
    if (stale_delta > 64u) {
        ok = false;
    }
    ok &= v_same_counts(vbefore, v_counts()) && vmtest_same_stats(pbefore, vmtest_get_stats());
    vmtest_report("musl_fdcache_direct_pipe_eventfd_vfork_self_heal_zero_leak", ok);
}

/* Runs libc_tty twice and checks procd, vfsd, and ttyd (active_ptys==0, waiters==0) leaks. */
static void t_tty(void)
{
    static struct run r;
    const char *want = "libc_tty: 60 checks, 0 failed\n";
    bool ok = run_capture("/bin/libc_tty", &r) && expect(&r, want, 0);
    struct vm_test_stats pbefore = vmtest_get_stats();
    struct vfs_counts vbefore = v_counts();
    ok &= run_capture("/bin/libc_tty", &r) && expect(&r, want, 0);
    uint64_t more[FASTIX_CALL_MORE] = { 0 };
    int64_t trc = fastix_tty(FASTIX_TTY_TEST_STATS, 0, NULL, more);
    ok &= trc == 0 && more[0] == 0 && more[1] == 0;
    ok &= v_same_counts(vbefore, v_counts()) && vmtest_same_stats(pbefore, vmtest_get_stats());
    vmtest_report("musl_tty_pty_termios_vmin_vtime_jobctl_zero_leak", ok);
}

/* Runs libc_unix twice and checks procd, vfsd, and netd (0 socks/waiters/pins, gc_broken>=1). */
static void t_unix(void)
{
    static struct run r;
    const char *want = "libc_unix: 42 checks, 0 failed\n";
    bool ok = run_capture("/bin/libc_unix", &r) && expect(&r, want, 0);
    struct vm_test_stats pbefore = vmtest_get_stats();
    struct vfs_counts vbefore = v_counts();
    ok &= run_capture("/bin/libc_unix", &r) && expect(&r, want, 0);
    uint64_t more[FASTIX_CALL_MORE] = { 0 };
    int64_t nrc = fastix_net(FASTIX_NET_TEST_STATS, 0, NULL, more);
    ok &= nrc == 0 && more[0] == 0 && more[1] == 0 && more[2] == 0 && more[3] >= 1u;
    ok &= v_same_counts(vbefore, v_counts()) && vmtest_same_stats(pbefore, vmtest_get_stats());
    vmtest_report("musl_unix_sockets_scm_rights_peercred_cycle_gc_zero_leak", ok);
}

/* Runs libc_poll twice and verifies 0 leaks across procd, vfsd, ttyd, and netd. */
static void t_poll(void)
{
    static struct run r;
    const char *want = "libc_poll: 68 checks, 0 failed\n";
    bool ok = run_capture("/bin/libc_poll", &r) && expect(&r, want, 0);
    struct vm_test_stats pbefore = vmtest_get_stats();
    struct vfs_counts vbefore = v_counts();
    ok &= run_capture("/bin/libc_poll", &r) && expect(&r, want, 0);
    uint64_t more[FASTIX_CALL_MORE] = { 0 };
    int64_t nrc = fastix_net(FASTIX_NET_TEST_STATS, 0, NULL, more);
    ok &= nrc == 0 && more[0] == 0 && more[1] == 0 && more[2] == 0;
    int64_t trc = fastix_tty(FASTIX_TTY_TEST_STATS, 0, NULL, more);
    ok &= trc == 0 && more[0] == 0 && more[1] == 0;
    ok &= v_same_counts(vbefore, v_counts()) && vmtest_same_stats(pbefore, vmtest_get_stats());
    vmtest_report("musl_poll_select_epoll_timerfd_signalfd_338fd_stress_zero_leak", ok);
}

void run_libc_tests(void)
{
    t_program("musl_hello_printf_long_double_zero_leak", "/bin/libc_hello",
              "hello from musl: /bin/libc_hello argc=1 third=0.333333 back=1\n");
    t_program("musl_basic_files_dirs_malloc_pipes_clock_zero_leak", "/bin/libc_basic",
              "libc_basic: 26 checks, 0 failed\n");
    t_program("musl_signal_handler_file_calls_never_clobber_window_zero_leak", "/bin/libc_sigwin",
              "libc_sigwin: ok\n");
    t_program("musl_pthreads_sync_detached_cancel_synccall_mtfork_zero_leak", "/bin/libc_pthread",
              "libc_pthread: 38 checks, 0 failed\n");
    t_program("musl_vfork_posix_spawn_siginfo_ucontext_waitid_zero_leak", "/bin/libc_spawn",
              "libc_spawn: 20 checks, 0 failed\n");
    t_program("musl_sys5d_ioctl_uname_random_rlimit_rusage_statfs_utime_chown_mremap_zero_leak",
              "/bin/libc_sys5d", "libc_sys5d: 82 checks, 0 failed\n");
    t_program("musl_5f_flock_devshm_statvfs_rlimits_sigfork_zero_leak", "/bin/libc_5f",
              "libc_5f: 26 checks, 0 failed\n");
    t_program("musl_groups_access_chown_setid_bits_zero_leak", "/bin/libc_groups",
              "libc_groups: 29 checks, 0 failed\n");
    t_fdcache();
    t_tty();
    t_unix();
    t_poll();
}
