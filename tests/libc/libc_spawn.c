/*
 * libc_spawn.c - Phase 5C musl test: vfork (stack integrity, execve, _exit, MT fallback),
 * posix_spawn (file_actions, spawnattr, error pipe, MT caller), SA_SIGINFO siginfo_t +
 * ucontext_t + sigaltstack + sigqueue + SIGSEGV siglongjmp + waitid.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

extern char **environ;

static int failed, checks;
static void check(const char *name, int cond)
{
    checks++;
    if (!cond) {
        printf("FAIL: %s\n", name);
        failed++;
    }
}

/* Clobbers stack space below vfork()'s frame to prove vfork uses zero parent stack. */
__attribute__((noinline)) static void clobber_child_stack(volatile int *flag)
{
    volatile unsigned char junk[512];
    for (size_t i = 0; i < sizeof(junk); i++) {
        junk[i] = (unsigned char)(i ^ 0xA5u);
    }
    *flag = (int)junk[17] + 1;
}

static void test_vfork_exit_and_exec(void)
{
    volatile uint64_t canary_a = 0x1122334455667788ULL;
    volatile uint64_t canary_b = 0xCAFEBABEDEADBEEFULL;
    volatile int shared_flag = 0;

    pid_t pid = vfork();
    if (pid == 0) {
        clobber_child_stack(&shared_flag);
        _exit(42);
    }
    int st = 0;
    check("vfork_exit",
          pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 42);
    check("vfork_shared_and_stack", shared_flag != 0 && canary_a == 0x1122334455667788ULL &&
                                        canary_b == 0xCAFEBABEDEADBEEFULL);

    int p[2];
    check("vfork_pipe", pipe(p) == 0);
    pid = vfork();
    if (pid == 0) {
        dup2(p[1], 1);
        close(p[0]);
        close(p[1]);
        char *argv[] = { "/bin/libc_hello", NULL };
        execve("/bin/libc_hello", argv, environ);
        _exit(127);
    }
    close(p[1]);
    char buf[128];
    ssize_t n = read(p[0], buf, sizeof(buf) - 1);
    close(p[0]);
    if (n > 0) {
        buf[n] = '\0';
    }
    check("vfork_exec_output", pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
                                   WEXITSTATUS(st) == 0 && n > 0 &&
                                   strstr(buf, "hello from musl:") != NULL);
    check("vfork_exec_canaries",
          canary_a == 0x1122334455667788ULL && canary_b == 0xCAFEBABEDEADBEEFULL);
}

static int run_spawn_hello(void)
{
    int p[2];
    if (pipe(p) != 0) {
        return 0;
    }
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addclose(&fa, p[0]);
    posix_spawn_file_actions_adddup2(&fa, p[1], 1);
    posix_spawn_file_actions_addclose(&fa, p[1]);
    posix_spawnattr_init(&attr);
    sigset_t empty;
    sigemptyset(&empty);
    posix_spawnattr_setsigmask(&attr, &empty);
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP);

    pid_t pid = 0;
    char *argv[] = { "/bin/libc_hello", NULL };
    int rc = posix_spawn(&pid, "/bin/libc_hello", &fa, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    close(p[1]);

    char buf[128];
    ssize_t n = read(p[0], buf, sizeof(buf) - 1);
    close(p[0]);
    if (n > 0) {
        buf[n] = '\0';
    }
    int st = 0;
    return rc == 0 && pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
           WEXITSTATUS(st) == 0 && n > 0 && strstr(buf, "hello from musl:") != NULL;
}

static void *mt_spawn_worker(void *arg)
{
    (void)arg;
    int ok = run_spawn_hello();
    pid_t pid = vfork();
    if (pid == 0) {
        _exit(61);
    }
    int st = 0;
    ok &= (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 61);
    return (void *)(intptr_t)ok;
}

static volatile sig_atomic_t parent_usr1_hits;

static void on_parent_usr1(int sig)
{
    if (sig == SIGUSR1) {
        parent_usr1_hits++;
    }
}

static void test_posix_spawn(void)
{
    /* Parent's signal handler must survive posix_spawn's vfork child resetting its own. */
    struct sigaction sa = { .sa_handler = on_parent_usr1 };
    check("parent_sigaction", sigaction(SIGUSR1, &sa, NULL) == 0);
    check("posix_spawn_hello", run_spawn_hello());
    check("parent_handler_preserved", raise(SIGUSR1) == 0 && parent_usr1_hits == 1);

    /* Error path: nonexistent binary must return ENOENT directly and leave no zombie. */
    pid_t bad_pid = 99999;
    char *argv[] = { "/bin/no_such_binary", NULL };
    int rc = posix_spawn(&bad_pid, "/bin/no_such_binary", NULL, NULL, argv, environ);
    check("posix_spawn_enoent", rc == ENOENT && bad_pid == 99999);

    /* Multithreaded caller: both posix_spawn and vfork from a worker thread. */
    pthread_t t;
    void *res = NULL;
    check("mt_spawn_and_vfork", pthread_create(&t, NULL, mt_spawn_worker, NULL) == 0 &&
                                    pthread_join(t, &res) == 0 && res == (void *)1);
}

/* ---- SA_SIGINFO, ucontext_t, sigaltstack, sigqueue, SIGSEGV siglongjmp, waitid ---- */

static unsigned char alt_mem[16384] __attribute__((aligned(16)));
static volatile sig_atomic_t rt_ok, segv_ok;
static void *expected_fault_addr;
static sigjmp_buf segv_jmp;

static void on_rt(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = ctx;
    volatile unsigned char sp_probe = 0;
    uintptr_t lo = (uintptr_t)alt_mem;
    uintptr_t hi = lo + sizeof(alt_mem);
    int on_alt = ((uintptr_t)&sp_probe >= lo && (uintptr_t)&sp_probe < hi);
    int ok = (sig == SIGRTMIN && si != NULL && uc != NULL);
    ok &= (si->si_signo == SIGRTMIN && si->si_code == SI_QUEUE);
    ok &= (si->si_pid == getpid() && si->si_value.sival_int == 0x12345);
    ok &= (uc->uc_mcontext.pc != 0 && uc->uc_mcontext.sp != 0 && on_alt);
    rt_ok = ok;
}

static void on_segv(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = ctx;
    int ok = (sig == SIGSEGV && si != NULL && uc != NULL);
    ok &= (si->si_signo == SIGSEGV && si->si_addr == expected_fault_addr);
    ok &= (uc->uc_mcontext.fault_address == (uintptr_t)expected_fault_addr);
    segv_ok = ok;
    siglongjmp(segv_jmp, 1);
}

static void test_siginfo_ucontext_waitid(void)
{
    /* Limit check: below MINSIGSTKSZ fails with ENOMEM; at MINSIGSTKSZ succeeds. */
    stack_t tiny = { .ss_sp = alt_mem, .ss_flags = 0, .ss_size = MINSIGSTKSZ - 1 };
    errno = 0;
    check("sigaltstack_too_small", sigaltstack(&tiny, NULL) == -1 && errno == ENOMEM);
    stack_t exact = { .ss_sp = alt_mem, .ss_flags = 0, .ss_size = MINSIGSTKSZ };
    check("sigaltstack_min", sigaltstack(&exact, NULL) == 0);

    stack_t ss = { .ss_sp = alt_mem, .ss_flags = 0, .ss_size = sizeof(alt_mem) };
    check("sigaltstack_set", sigaltstack(&ss, NULL) == 0);

    struct sigaction sa = { .sa_sigaction = on_rt, .sa_flags = SA_SIGINFO | SA_ONSTACK };
    check("sigaction_rt", sigaction(SIGRTMIN, &sa, NULL) == 0);
    union sigval sv = { .sival_int = 0x12345 };
    check("sigqueue_rt", sigqueue(getpid(), SIGRTMIN, sv) == 0 && rt_ok == 1);

    /* Fault signal: check si_addr + uc_mcontext.fault_address + siglongjmp recovery. */
    void *guard = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check("mmap_prot_none", guard != MAP_FAILED);
    expected_fault_addr = (char *)guard + 128;
    struct sigaction ssegv = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO };
    check("sigaction_segv", sigaction(SIGSEGV, &ssegv, NULL) == 0);
    int jumped = 0;
    if (sigsetjmp(segv_jmp, 1) == 0) {
        volatile char c = *(volatile char *)expected_fault_addr;
        (void)c;
    } else {
        jumped = 1;
    }
    check("segv_siginfo_and_siglongjmp", jumped == 1 && segv_ok == 1);
    munmap(guard, 4096);

    stack_t dis = { .ss_flags = SS_DISABLE };
    check("sigaltstack_disable", sigaltstack(&dis, NULL) == 0);

    /* waitid() fills musl's siginfo_t directly. */
    pid_t pid = fork();
    if (pid == 0) {
        _exit(73);
    }
    siginfo_t wi;
    memset(&wi, 0, sizeof(wi));
    check("waitid_siginfo", pid > 0 && waitid(P_PID, (id_t)pid, &wi, WEXITED) == 0 &&
                                wi.si_signo == SIGCHLD && wi.si_code == CLD_EXITED &&
                                wi.si_pid == pid && wi.si_status == 73);
}

int main(void)
{
    test_vfork_exit_and_exec();
    test_posix_spawn();
    test_siginfo_ucontext_waitid();
    printf("libc_spawn: %d checks, %d failed\n", checks, failed);
    return failed == 0 ? 0 : 1;
}
