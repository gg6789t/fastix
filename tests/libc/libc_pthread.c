/*
 * libc_pthread.c - Phase 5C musl test: pthreads, TLS, keys, pthread_once, mutex/cond/rwlock/
 * barrier/sem, detached __unmapself, deferred & async pthread_cancel (incl. blocking pipe read,
 * nanosleep, cond_wait), pthread_kill, sigwait, __synccall, and fork from a worker thread.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NWORKERS   8
#define NDETACHED  12
#define LOCK_ITERS 2000

static int failed, checks;
static void check(const char *name, int cond)
{
    checks++;
    if (!cond) {
        printf("FAIL: %s\n", name);
        failed++;
    }
}

/* ---- 1. create/join, _Thread_local, pthread_key dtor, pthread_once, per-thread file I/O ---- */

static _Thread_local int tls_val = 7;
static pthread_key_t tls_key;
static pthread_once_t once_ctrl = PTHREAD_ONCE_INIT;
static pthread_mutex_t peak_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t arrived_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t release_cv = PTHREAD_COND_INITIALIZER;
static int peak_arrived, peak_go;
static atomic_int once_runs, dtor_runs;

static void once_fn(void)
{
    atomic_fetch_add(&once_runs, 1);
}

static void key_dtor(void *p)
{
    if ((uintptr_t)p >= 100 && (uintptr_t)p < 100 + NWORKERS) {
        atomic_fetch_add(&dtor_runs, 1);
    }
}

static void *tls_worker(void *arg)
{
    int id = (int)(intptr_t)arg;
    /* All NWORKERS park in cond_wait while main sleeps -> deterministic peak of 9 reply_objs. */
    pthread_mutex_lock(&peak_mtx);
    peak_arrived++;
    pthread_cond_signal(&arrived_cv);
    while (!peak_go) {
        pthread_cond_wait(&release_cv, &peak_mtx);
    }
    pthread_mutex_unlock(&peak_mtx);

    int ok = (tls_val == 7);
    tls_val = 1000 + id;
    pthread_once(&once_ctrl, once_fn);
    ok &= (pthread_setspecific(tls_key, (void *)(uintptr_t)(100 + id)) == 0);
    ok &= ((uintptr_t)pthread_getspecific(tls_key) == (uintptr_t)(100 + id));

    char path[48], msg[32], back[32];
    snprintf(path, sizeof(path), "/tmp/pt_%d", id);
    int n = snprintf(msg, sizeof(msg), "worker-%d", id);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok &= (fd >= 0 && write(fd, msg, (size_t)n) == n && pread(fd, back, sizeof(back), 0) == n);
    ok &= (memcmp(msg, back, (size_t)n) == 0 && close(fd) == 0 && unlink(path) == 0);
    ok &= (tls_val == 1000 + id);
    return (void *)(intptr_t)(ok ? id + 1 : -1);
}

/* Queue each worker before starting the next. An arrival must never wake an older worker. */
static void start_workers(pthread_t th[NWORKERS])
{
    pthread_mutex_lock(&peak_mtx);
    for (int i = 0; i < NWORKERS; i++) {
        int rc = pthread_create(&th[i], NULL, tls_worker, (void *)(intptr_t)i);
        check("pthread_create_tls", rc == 0);
        struct timespec deadline;
        if (rc != 0 || clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
            exit(1);
        }
        deadline.tv_sec += 2;
        while (peak_arrived <= i) {
            if (pthread_cond_timedwait(&arrived_cv, &peak_mtx, &deadline) != 0) {
                printf("FAIL: worker %d arrival\n", i);
                exit(1);
            }
        }
    }
    /* All NWORKERS are now parked in procd; sleep briefly so main also holds a reply_obj. */
    struct timespec tick = { 0, 2000000L };
    nanosleep(&tick, NULL);
    peak_go = 1;
    pthread_cond_broadcast(&release_cv);
    pthread_mutex_unlock(&peak_mtx);
}

static void test_tls_and_io(void)
{
    pthread_t th[NWORKERS];
    check("key_create", pthread_key_create(&tls_key, key_dtor) == 0);
    start_workers(th);
    int all_ok = 1;
    for (int i = 0; i < NWORKERS; i++) {
        void *res = NULL;
        all_ok &= (pthread_join(th[i], &res) == 0 && (intptr_t)res == i + 1);
    }
    check("tls_io_workers_joined", all_ok);
    check("pthread_once_exactly_one", atomic_load(&once_runs) == 1);
    check("pthread_key_dtors", atomic_load(&dtor_runs) == NWORKERS);
    check("main_tls_untouched", tls_val == 7);
    pthread_key_delete(tls_key);
}

/* ---- 2. mutex (normal + recursive), condvar (+ timedwait), rwlock, semaphore ---- */

static pthread_mutex_t cnt_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cnt_cv = PTHREAD_COND_INITIALIZER;
static pthread_rwlock_t rw_lock = PTHREAD_RWLOCK_INITIALIZER;
static pthread_barrier_t sync_bar;
static sem_t sync_sem;
static int shared_cnt, cond_ready;

static void *sync_worker(void *arg)
{
    (void)arg;
    pthread_barrier_wait(&sync_bar);
    for (int i = 0; i < LOCK_ITERS; i++) {
        pthread_mutex_lock(&cnt_mtx);
        shared_cnt++;
        pthread_mutex_unlock(&cnt_mtx);
    }
    pthread_rwlock_rdlock(&rw_lock);
    pthread_mutex_lock(&cnt_mtx);
    int v = shared_cnt;
    pthread_mutex_unlock(&cnt_mtx);
    pthread_rwlock_unlock(&rw_lock);
    sem_post(&sync_sem);
    pthread_mutex_lock(&cnt_mtx);
    while (!cond_ready) {
        pthread_cond_wait(&cnt_cv, &cnt_mtx);
    }
    pthread_mutex_unlock(&cnt_mtx);
    return (void *)(intptr_t)(v > 0);
}

static void test_sync(void)
{
    pthread_mutexattr_t ma;
    pthread_mutex_t rmtx;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&rmtx, &ma);
    check("recursive_mtx", pthread_mutex_lock(&rmtx) == 0 && pthread_mutex_lock(&rmtx) == 0 &&
                               pthread_mutex_unlock(&rmtx) == 0 &&
                               pthread_mutex_unlock(&rmtx) == 0);
    pthread_mutex_destroy(&rmtx);
    pthread_mutexattr_destroy(&ma);

    sem_init(&sync_sem, 0, 0);
    pthread_barrier_init(&sync_bar, NULL, 4);
    pthread_t th[4];
    for (int i = 0; i < 4; i++) {
        pthread_create(&th[i], NULL, sync_worker, NULL);
    }
    for (int i = 0; i < 4; i++) {
        while (sem_wait(&sync_sem) != 0 && errno == EINTR) {
        }
    }
    pthread_rwlock_wrlock(&rw_lock);
    check("mutex_count_exact", shared_cnt == 4 * LOCK_ITERS);
    pthread_rwlock_unlock(&rw_lock);

    /* Condvar timedwait timeout before broadcast. */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 5000000L; /* 5 ms */
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&cnt_mtx);
    check("cond_timedwait_timeout", pthread_cond_timedwait(&cnt_cv, &cnt_mtx, &ts) == ETIMEDOUT);
    cond_ready = 1;
    pthread_cond_broadcast(&cnt_cv);
    pthread_mutex_unlock(&cnt_mtx);

    int ok = 1;
    for (int i = 0; i < 4; i++) {
        void *res = NULL;
        ok &= (pthread_join(th[i], &res) == 0 && res == (void *)1);
    }
    check("sync_workers_done", ok);
    pthread_barrier_destroy(&sync_bar);
    sem_destroy(&sync_sem);
}

/* ---- 3. Detached threads (__unmapself stack teardown) ---- */

static atomic_int detached_done;
static sem_t detach_sem;

static void *detached_worker(void *arg)
{
    int do_self_detach = (int)(intptr_t)arg;
    if (do_self_detach) {
        pthread_detach(pthread_self());
    }
    atomic_fetch_add(&detached_done, 1);
    sem_post(&detach_sem);
    return NULL;
}

static void test_detached(void)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    sem_init(&detach_sem, 0, 0);
    int ok = 1;
    for (int i = 0; i < NDETACHED; i++) {
        pthread_t t;
        int self_det = (i & 1);
        ok &= (pthread_create(&t, self_det ? NULL : &attr, detached_worker,
                              (void *)(intptr_t)self_det) == 0);
        while (sem_wait(&detach_sem) != 0 && errno == EINTR) {
        }
    }
    /* Brief yield so the last detached thread finishes __unmapself -> SYS_exit. */
    struct timespec nap = { 0, 10000000L };
    nanosleep(&nap, NULL);
    check("detached_unmapself", ok && atomic_load(&detached_done) == NDETACHED);
    pthread_attr_destroy(&attr);
    sem_destroy(&detach_sem);
}

/* ---- 4. Cancellation (nanosleep, blocking pipe read, cond_wait, disabled, async) ---- */

static atomic_int cleanup_hits, cancel_gate;
static pthread_mutex_t cancel_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cancel_cv = PTHREAD_COND_INITIALIZER;

static void count_cleanup(void *arg)
{
    pthread_mutex_t *m = arg;
    atomic_fetch_add(&cleanup_hits, 1);
    if (m != NULL) {
        pthread_mutex_unlock(m);
    }
}

static void *cancel_sleep_fn(void *arg)
{
    sem_t *ready = arg;
    pthread_cleanup_push(count_cleanup, NULL);
    sem_post(ready);
    struct timespec long_nap = { 10, 0 };
    nanosleep(&long_nap, NULL);
    pthread_cleanup_pop(0);
    return (void *)1;
}

static void *cancel_pipe_fn(void *arg)
{
    int *p = arg;
    char ch = 0;
    pthread_cleanup_push(count_cleanup, NULL);
    atomic_store(&cancel_gate, 1);
    (void)read(p[0], &ch, 1);
    pthread_cleanup_pop(0);
    return (void *)1;
}

static void *cancel_cond_fn(void *arg)
{
    sem_t *ready = arg;
    pthread_mutex_lock(&cancel_mtx);
    pthread_cleanup_push(count_cleanup, &cancel_mtx);
    sem_post(ready);
    pthread_cond_wait(&cancel_cv, &cancel_mtx);
    pthread_cleanup_pop(1);
    return (void *)1;
}

static void *cancel_async_fn(void *arg)
{
    sem_t *ready = arg;
    pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL);
    pthread_cleanup_push(count_cleanup, NULL);
    sem_post(ready);
    for (;;) {
        atomic_fetch_add(&cancel_gate, 1);
    }
    pthread_cleanup_pop(0);
    return (void *)1;
}

static void *cancel_disable_fn(void *arg)
{
    sem_t *ready = arg;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    sem_post(ready);
    while (atomic_load(&cancel_gate) == 0) {
        sched_yield();
    }
    struct timespec tiny = { 0, 2000000L };
    nanosleep(&tiny, NULL); /* must NOT cancel while disabled */
    atomic_store(&cancel_gate, 2);
    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
    pthread_testcancel();
    return (void *)1;
}

static void test_cancel_blocking(sem_t *ready)
{
    struct timespec brief = { 0, 5000000L };
    void *res = NULL;
    pthread_t t;

    /* 4a. Cancel in nanosleep. */
    pthread_create(&t, NULL, cancel_sleep_fn, ready);
    sem_wait(ready);
    nanosleep(&brief, NULL);
    check("cancel_sleep",
          pthread_cancel(t) == 0 && pthread_join(t, &res) == 0 && res == PTHREAD_CANCELED);

    /* 4b. Cancel in blocking pipe read (SA_RESTART syscall -> proves __cp_begin..__cp_end). */
    int p[2];
    check("cancel_pipe_open", pipe(p) == 0);
    atomic_store(&cancel_gate, 0);
    pthread_create(&t, NULL, cancel_pipe_fn, p);
    while (atomic_load(&cancel_gate) == 0) {
        sched_yield();
    }
    nanosleep(&brief, NULL);
    check("cancel_pipe_read",
          pthread_cancel(t) == 0 && pthread_join(t, &res) == 0 && res == PTHREAD_CANCELED);
    close(p[0]);
    close(p[1]);

    /* 4c. Cancel in pthread_cond_wait (PTHREAD_CANCEL_MASKED + mutex reacquire). */
    pthread_create(&t, NULL, cancel_cond_fn, ready);
    sem_wait(ready);
    pthread_mutex_lock(&cancel_mtx);
    pthread_mutex_unlock(&cancel_mtx);
    check("cancel_cond_wait",
          pthread_cancel(t) == 0 && pthread_join(t, &res) == 0 && res == PTHREAD_CANCELED);
    check("cancel_cond_unlocked",
          pthread_mutex_trylock(&cancel_mtx) == 0 && pthread_mutex_unlock(&cancel_mtx) == 0);
}

static void test_cancel(void)
{
    sem_t ready;
    sem_init(&ready, 0, 0);
    test_cancel_blocking(&ready);

    struct timespec brief = { 0, 5000000L };
    void *res = NULL;
    pthread_t t;

    /* 4d. Async cancellation while spinning. */
    pthread_create(&t, NULL, cancel_async_fn, &ready);
    sem_wait(&ready);
    nanosleep(&brief, NULL);
    check("cancel_async",
          pthread_cancel(t) == 0 && pthread_join(t, &res) == 0 && res == PTHREAD_CANCELED);

    /* 4e. Cancel disabled -> stays alive -> enabled -> cancels. */
    atomic_store(&cancel_gate, 0);
    pthread_create(&t, NULL, cancel_disable_fn, &ready);
    sem_wait(&ready);
    check("cancel_disabled", pthread_cancel(t) == 0);
    atomic_store(&cancel_gate, 1);
    check("cancel_reenabled",
          pthread_join(t, &res) == 0 && res == PTHREAD_CANCELED && atomic_load(&cancel_gate) == 2);

    check("cancel_cleanups_ran", atomic_load(&cleanup_hits) == 4);
    sem_destroy(&ready);
}

/* ---- 5. pthread_kill, sigwait, __synccall (setgid), and MT fork + pthread_atfork ---- */

static volatile sig_atomic_t sigusr1_tid_match;
static pthread_t sig_target;
static atomic_int atfork_prep, atfork_parent, atfork_child;

static void on_usr1(int sig)
{
    if (sig == SIGUSR1 && pthread_equal(pthread_self(), sig_target)) {
        sigusr1_tid_match = 1;
    }
}

static void af_prep(void)
{
    atomic_fetch_add(&atfork_prep, 1);
}
static void af_parent(void)
{
    atomic_fetch_add(&atfork_parent, 1);
}
static void af_child(void)
{
    atomic_fetch_add(&atfork_child, 1);
}

static void *sig_and_fork_worker(void *arg)
{
    sem_t *ready = arg;
    sigset_t unblk, waitset;
    sigemptyset(&unblk);
    sigaddset(&unblk, SIGUSR1);
    pthread_sigmask(SIG_UNBLOCK, &unblk, NULL);

    sigemptyset(&waitset);
    sigaddset(&waitset, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &waitset, NULL);
    sem_post(ready);

    int got = 0;
    int sw = sigwait(&waitset, &got);

    /* Fork from a worker thread (tid_slot != 0) while main thread is alive. */
    pid_t pid = fork();
    if (pid == 0) {
        int ok = (atomic_load(&atfork_child) == 1 && getpid() > 1);
        int fd = open("/tmp/pt_mtfork", O_RDWR | O_CREAT | O_TRUNC, 0644);
        ok &=
            (fd >= 0 && write(fd, "ok", 2) == 2 && close(fd) == 0 && unlink("/tmp/pt_mtfork") == 0);
        _exit(ok ? 57 : 1);
    }
    int st = 0;
    int wr = (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 57);
    return (void *)(intptr_t)(sw == 0 && got == SIGUSR2 && wr);
}

static void test_signals_synccall_and_mtfork(void)
{
    sigset_t blk, old;
    sigemptyset(&blk);
    sigaddset(&blk, SIGUSR1);
    sigaddset(&blk, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &blk, &old);

    struct sigaction sa = { .sa_handler = on_usr1, .sa_flags = SA_RESTART };
    check("sigaction_usr1", sigaction(SIGUSR1, &sa, NULL) == 0);
    check("pthread_atfork", pthread_atfork(af_prep, af_parent, af_child) == 0);

    sem_t ready;
    sem_init(&ready, 0, 0);
    pthread_create(&sig_target, NULL, sig_and_fork_worker, &ready);
    sem_wait(&ready);

    check("pthread_kill_usr1", pthread_kill(sig_target, SIGUSR1) == 0);
    /* setgid() runs musl __synccall (SIGSYNCCALL = 34) across all threads. */
    check("synccall_setgid", setgid(getgid()) == 0);
    check("pthread_kill_usr2", pthread_kill(sig_target, SIGUSR2) == 0);

    void *res = NULL;
    check("sig_mtfork_worker", pthread_join(sig_target, &res) == 0 && res == (void *)1);
    check("sigusr1_on_worker", sigusr1_tid_match == 1);
    check("atfork_hooks", atomic_load(&atfork_prep) == 1 && atomic_load(&atfork_parent) == 1 &&
                              atomic_load(&atfork_child) == 0);
    sem_destroy(&ready);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}

/* Interaction path: pipe read via __syscall_cp_asm into an unloaded MAP_SHARED file page. */
static void test_cp_pagein_pipe_into_mmap(void)
{
    int fd = open("/tmp/pt_cp_pagein", O_RDWR | O_CREAT | O_TRUNC, 0644);
    int p[2];
    check("cp_pagein_setup", fd >= 0 && ftruncate(fd, 4096) == 0 && pipe(p) == 0);
    char *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    check("cp_pagein_mmap", map != MAP_FAILED);

    const char msg[] = "cp-pagein-payload-5c";
    char back[sizeof(msg)] = { 0 };
    check("cp_pagein_rw", write(p[1], msg, sizeof(msg)) == (ssize_t)sizeof(msg) &&
                              read(p[0], map, sizeof(msg)) == (ssize_t)sizeof(msg) &&
                              pread(fd, back, sizeof(back), 0) == (ssize_t)sizeof(back) &&
                              memcmp(back, msg, sizeof(msg)) == 0);
    munmap(map, 4096);
    close(p[0]);
    close(p[1]);
    close(fd);
    unlink("/tmp/pt_cp_pagein");
}

int main(void)
{
    test_tls_and_io();
    test_sync();
    test_detached();
    test_cancel();
    test_signals_synccall_and_mtfork();
    test_cp_pagein_pipe_into_mmap();
    printf("libc_pthread: %d checks, %d failed\n", checks, failed);
    return failed == 0 ? 0 : 1;
}
