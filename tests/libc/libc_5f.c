/*
 * libc_5f.c - Phase 5F musl regression test: POSIX fcntl record locks (F_GETLK/F_SETLK/F_SETLKW),
 * writable /dev/shm (shm_open + sem_open), tmpfs statvfs f_files, RLIMIT_{NOFILE,NPROC,DATA},
 * and fork() inside a signal handler running on a worker pthread.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks;
static int failures;

static void check(const char *name, int cond)
{
    checks++;
    if (!cond) {
        failures++;
        fprintf(stderr, "FAIL: %s (errno=%d)\n", name, errno);
    }
}

static int run_child_status(int (*fn)(void))
{
    pid_t pid = fork();
    if (pid == 0) {
        _exit(fn());
    }
    int st = -1;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int g_lock_fd = -1;
static pid_t g_parent_pid;

static int child_check_lock_conflict(void)
{
    struct flock fl = { .l_type = F_RDLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0 };
    if (fcntl(g_lock_fd, F_SETLK, &fl) == 0 || (errno != EAGAIN && errno != EACCES)) {
        return 1;
    }
    fl.l_type = F_WRLCK;
    if (fcntl(g_lock_fd, F_GETLK, &fl) != 0 || fl.l_type != F_WRLCK || fl.l_pid != g_parent_pid) {
        return 2;
    }
    return 0;
}

static int child_check_split_lock(void)
{
    struct flock a = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 20 };
    struct flock b = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 20, .l_len = 40 };
    struct flock c = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 60, .l_len = 40 };
    if (fcntl(g_lock_fd, F_GETLK, &a) != 0 || a.l_type != F_WRLCK || a.l_start != 0 ||
        a.l_len != 20) {
        return 1;
    }
    if (fcntl(g_lock_fd, F_GETLK, &b) != 0 || b.l_type != F_UNLCK) {
        return 2;
    }
    if (fcntl(g_lock_fd, F_GETLK, &c) != 0 || c.l_type != F_WRLCK || c.l_start != 60 ||
        c.l_len != 40) {
        return 3;
    }
    return 0;
}

static int child_check_unlocked(void)
{
    struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0 };
    return (fcntl(g_lock_fd, F_GETLK, &fl) == 0 && fl.l_type == F_UNLCK) ? 0 : 1;
}

static void test_fcntl_locks(void)
{
    const char *path = "/tmp/libc_5f_lock.dat";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    check("flock_open", fd >= 0 && write(fd, "0123456789", 10) == 10);
    g_lock_fd = fd;
    g_parent_pid = getpid();

    struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 100 };
    check("flock_set_wrlck", fcntl(fd, F_SETLK, &fl) == 0);
    check("flock_child_conflict", run_child_status(child_check_lock_conflict) == 0);

    struct flock hole = { .l_type = F_UNLCK, .l_whence = SEEK_SET, .l_start = 20, .l_len = 40 };
    check("flock_split_hole", fcntl(fd, F_SETLK, &hole) == 0);
    check("flock_child_split", run_child_status(child_check_split_lock) == 0);

    /* POSIX: closing ANY FD to the file drops all of this PID's record locks on it. */
    int fd2 = open(path, O_RDONLY);
    check("flock_rdonly_ebadf", fd2 >= 0 && fcntl(fd2, F_SETLK, &fl) == -1 && errno == EBADF);
    close(fd2);
    check("flock_close_releases", run_child_status(child_check_unlocked) == 0);

    close(fd);
    check("flock_unlink", unlink(path) == 0);
}

static void test_dev_shm(void)
{
    int fd = shm_open("/fastix_5f_shm", O_RDWR | O_CREAT | O_EXCL, 0600);
    check("shm_open_creat", fd >= 0 && ftruncate(fd, 4096) == 0);
    char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    check("shm_mmap", p != MAP_FAILED);
    if (p != MAP_FAILED) {
        memcpy(p, "shm-ok", 7);
        check("shm_rw", strcmp(p, "shm-ok") == 0);
        munmap(p, 4096);
    }
    close(fd);
    check("shm_unlink", shm_unlink("/fastix_5f_shm") == 0);

    sem_t *s = sem_open("/fastix_5f_sem", O_CREAT | O_EXCL, 0600, 1);
    check("sem_open_creat", s != SEM_FAILED);
    sem_t *dup = sem_open("/fastix_5f_sem", O_CREAT | O_EXCL, 0600, 1);
    check("sem_open_eexist", dup == SEM_FAILED && errno == EEXIST);
    if (s != SEM_FAILED) {
        check("sem_wait_post", sem_wait(s) == 0 && sem_post(s) == 0);
        check("sem_close", sem_close(s) == 0);
    }
    check("sem_unlink", sem_unlink("/fastix_5f_sem") == 0);
}

static void test_statvfs_files(void)
{
    struct statvfs sv;
    memset(&sv, 0, sizeof(sv));
    check("statvfs_root", statvfs("/", &sv) == 0 && sv.f_files > 0 && sv.f_ffree > 0);
    memset(&sv, 0, sizeof(sv));
    check("statvfs_dev_shm", statvfs("/dev/shm", &sv) == 0 && sv.f_files > 0);
}

static int child_rlimit_nofile(void)
{
    struct rlimit rl = { 8, 8 };
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        return 1;
    }
    int fds[16], n = 0;
    while (n < 16) {
        int fd = open("/dev/null", O_RDONLY);
        if (fd < 0) {
            break;
        }
        fds[n++] = fd;
    }
    int ok = (errno == EMFILE && n > 0 && n <= 8);
    if (dup2(fds[0], 8) != -1 || errno != EBADF) {
        ok = 0;
    }
    if (fcntl(fds[0], F_DUPFD, 8) != -1 || errno != EINVAL) {
        ok = 0;
    }
    for (int i = 0; i < n; i++) {
        close(fds[i]);
    }
    return ok ? 0 : 2;
}

static int child_rlimit_nproc(void)
{
    struct rlimit rl = { 0, 0 };
    if (setrlimit(RLIMIT_NPROC, &rl) != 0) {
        return 1;
    }
    errno = 0;
    pid_t p = fork();
    if (p == 0) {
        _exit(99);
    }
    return (p == -1 && errno == EAGAIN) ? 0 : 2;
}

static int child_rlimit_data(void)
{
    struct rlimit rl = { 0, 0 };
    if (setrlimit(RLIMIT_DATA, &rl) != 0) {
        return 1;
    }
    uintptr_t cur = (uintptr_t)syscall(SYS_brk, 0);
    uintptr_t after = (uintptr_t)syscall(SYS_brk, cur + 8192u);
    return after == cur ? 0 : 2;
}

static void test_rlimits(void)
{
    check("rlimit_nofile", run_child_status(child_rlimit_nofile) == 0);
    check("rlimit_nproc", run_child_status(child_rlimit_nproc) == 0);
    check("rlimit_data", run_child_status(child_rlimit_data) == 0);
}

static volatile sig_atomic_t g_is_child;
static volatile sig_atomic_t g_forked_pid;

static void sigusr1_fork_handler(int sig)
{
    (void)sig;
    pid_t p = fork();
    if (p == 0) {
        g_is_child = 1;
    } else if (p > 0) {
        g_forked_pid = p;
    }
}

static void *worker_sig_fork(void *arg)
{
    (void)arg;
    raise(SIGUSR1);
    if (g_is_child) {
        _exit(42);
    }
    return NULL;
}

static void test_worker_sig_fork(void)
{
    struct sigaction sa = { 0 };
    sa.sa_handler = sigusr1_fork_handler;
    check("worker_sigaction", sigaction(SIGUSR1, &sa, NULL) == 0);
    g_is_child = 0;
    g_forked_pid = 0;
    pthread_t th;
    check("worker_pthread_create", pthread_create(&th, NULL, worker_sig_fork, NULL) == 0);
    check("worker_pthread_join", pthread_join(th, NULL) == 0);
    int st = 0;
    pid_t wp = g_forked_pid > 0 ? waitpid((pid_t)g_forked_pid, &st, 0) : -1;
    check("worker_sig_fork_child_rc42",
          wp == (pid_t)g_forked_pid && WIFEXITED(st) && WEXITSTATUS(st) == 42);
}

int main(void)
{
    test_fcntl_locks();
    test_dev_shm();
    test_statvfs_files();
    test_rlimits();
    test_worker_sig_fork();
    printf("libc_5f: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
