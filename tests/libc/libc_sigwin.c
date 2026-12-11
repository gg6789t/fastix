/*
 * libc_sigwin.c - musl test program: signal handlers that make file calls must never overwrite
 * a file call they interrupted (docs/adr/0008-syscall-bridge.md). A 1 ms timer's handler
 * writes 20 KB and runs stat() while the main code moves 40 KB blocks with pwrite/pread,
 * writev/readv and stat(), checking every byte. Then one-shot timers check that a signal held
 * back during a file call runs as soon as that call ends. Prints "libc_sigwin: ok" or what failed.
 */
#define _POSIX_C_SOURCE 200809L

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define MAIN_BYTES  40000 /* spans most of the 64 KB I/O window */
#define HREC        20000 /* handler write: covers the window's first path slots and data */
#define MIN_HITS    100   /* handler runs needed for the test to mean something */
#define MAX_ROUNDS  20000
#define SHOTS       30 /* one-shot timers */
#define LATE_MS     50 /* a held signal must have run this long after it fired */
#define MAIN_FILE   "/tmp/sigwin_main"
#define HANDLER_LOG "/tmp/sigwin_handler"

static unsigned char hrec[HREC];
static unsigned char out[MAIN_BYTES], back[MAIN_BYTES];
static int hfd = -1;
static volatile sig_atomic_t hits, handler_errors;

static void on_alarm(int sig)
{
    (void)sig;
    struct stat st;
    if (write(hfd, hrec, HREC) != HREC || stat(HANDLER_LOG, &st) != 0 ||
        st.st_size != (off_t)(hits + 1) * HREC) {
        handler_errors++;
    }
    hits++;
}

static void fill(unsigned round)
{
    for (unsigned i = 0; i < MAIN_BYTES; i++) {
        out[i] = (unsigned char)(round * 131u + i * 7u + (i >> 9));
    }
}

/* One round of main-side file calls; returns a failure name or NULL. */
static const char *round_trip(int fd, unsigned round)
{
    struct stat st;
    fill(round);
    memset(back, 0, sizeof(back));
    if (pwrite(fd, out, MAIN_BYTES, 0) != MAIN_BYTES ||
        pread(fd, back, MAIN_BYTES, 0) != MAIN_BYTES || memcmp(out, back, MAIN_BYTES) != 0) {
        return "pwrite/pread data";
    }
    if (stat(MAIN_FILE, &st) != 0 || st.st_size != MAIN_BYTES) {
        return "stat main file";
    }
    fill(round + 1);
    struct iovec w[2] = { { out, 1000 }, { out + 1000, MAIN_BYTES - 1000 } };
    struct iovec r[2] = { { back, 3 }, { back + 3, MAIN_BYTES - 3 } };
    memset(back, 0, sizeof(back));
    if (lseek(fd, 0, SEEK_SET) != 0 || writev(fd, w, 2) != MAIN_BYTES ||
        lseek(fd, 0, SEEK_SET) != 0 || readv(fd, r, 2) != MAIN_BYTES ||
        memcmp(out, back, MAIN_BYTES) != 0) {
        return "writev/readv data";
    }
    return NULL;
}

static long ms_since(const struct timespec *t0)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - t0->tv_sec) * 1000L + (t.tv_nsec - t0->tv_nsec) / 1000000L;
}

/* Each one-shot signal must have run once the file call it arrived in returns. */
static const char *one_shots(int fd)
{
    struct itimerval once = { { 0, 0 }, { 0, 1000 } };
    for (int k = 0; k < SHOTS; k++) {
        sig_atomic_t want = hits + 1;
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        if (setitimer(ITIMER_REAL, &once, NULL) != 0) {
            return "setitimer one-shot";
        }
        while (hits < want) {
            if (pwrite(fd, out, MAIN_BYTES, 0) != MAIN_BYTES) {
                return "pwrite during one-shot";
            }
            if (ms_since(&t0) > LATE_MS) {
                return "held signal did not run when the call ended";
            }
        }
    }
    return NULL;
}

static const char *check_log(void)
{
    int fd = open(HANDLER_LOG, O_RDONLY);
    if (fd < 0) {
        return "open handler log";
    }
    const char *err = NULL;
    for (long i = 0; i < (long)hits && err == NULL; i++) {
        memset(back, 0, HREC);
        if (read(fd, back, HREC) != HREC || memcmp(back, hrec, HREC) != 0) {
            err = "handler log data";
        }
    }
    if (err == NULL && read(fd, back, 1) != 0) {
        err = "handler log too long";
    }
    close(fd);
    return err;
}

int main(void)
{
    memset(hrec, 0x5a, sizeof(hrec));
    int fd = open(MAIN_FILE, O_RDWR | O_CREAT | O_TRUNC, 0644);
    hfd = open(HANDLER_LOG, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
    struct sigaction sa = { .sa_handler = on_alarm, .sa_flags = SA_RESTART };
    struct itimerval tick = { { 0, 1000 }, { 0, 1000 } }, stop = { { 0, 0 }, { 0, 0 } };
    if (fd < 0 || hfd < 0 || sigaction(SIGALRM, &sa, NULL) != 0 ||
        setitimer(ITIMER_REAL, &tick, NULL) != 0) {
        printf("libc_sigwin: FAIL setup\n");
        return 1;
    }
    const char *err = NULL;
    unsigned round = 0;
    while (err == NULL && round < MAX_ROUNDS && (round < 2 * MIN_HITS || hits < MIN_HITS)) {
        err = round_trip(fd, round++);
    }
    setitimer(ITIMER_REAL, &stop, NULL);
    if (err == NULL) {
        err = one_shots(fd);
    }
    if (err == NULL && handler_errors != 0) {
        err = "handler write/stat";
    }
    if (err == NULL && hits < MIN_HITS) {
        err = "too few handler runs";
    }
    if (err == NULL) {
        err = check_log();
    }
    close(fd);
    close(hfd);
    unlink(MAIN_FILE);
    unlink(HANDLER_LOG);
    if (err != NULL) {
        printf("libc_sigwin: FAIL %s (round %u, %d handler runs)\n", err, round, (int)hits);
        return 1;
    }
    printf("libc_sigwin: ok\n");
    return 0;
}
