/*
 * libc_basic.c - Phase 5B: ordinary musl calls work on Fastix (files, directories, stat,
 * malloc, writev, pipes, errno, ids, clocks). Prints "FAIL <check>" for each failed check and
 * "libc_basic: <n> checks, <f> failed"; the exit status is the number of failures.
 */
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static int checks, failures;

static void check(int ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL %s (errno %d)\n", what, errno);
    }
}

static void test_stdio_files(void)
{
    FILE *f = fopen("/tmp/lb_file", "w");
    check(f != NULL, "fopen w");
    if (f == NULL) {
        return;
    }
    for (int i = 0; i < 1000; i++) {
        fprintf(f, "line %d\n", i); /* 8.9 KB: more than one stdio buffer */
    }
    check(fclose(f) == 0, "fclose w");
    f = fopen("/tmp/lb_file", "r");
    check(f != NULL, "fopen r");
    if (f == NULL) {
        return;
    }
    char line[32];
    int n = 0, in_order = 1;
    while (fgets(line, sizeof(line), f) != NULL) {
        char want[32];
        snprintf(want, sizeof(want), "line %d\n", n++);
        in_order &= strcmp(line, want) == 0;
    }
    check(n == 1000 && in_order, "fgets reads back every line");
    check(fseek(f, 5, SEEK_SET) == 0 && fgetc(f) == '0', "fseek + fgetc");
    check(fclose(f) == 0, "fclose r");
}

static void test_stat_dirs(void)
{
    struct stat st;
    check(stat("/tmp/lb_file", &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 8890, "stat size");
    check(mkdir("/tmp/lb_dir", 0755) == 0, "mkdir");
    check(rename("/tmp/lb_file", "/tmp/lb_dir/moved") == 0, "rename");
    DIR *d = opendir("/tmp/lb_dir");
    int seen = 0;
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL;) {
        seen |= strcmp(e->d_name, "moved") == 0;
    }
    check(d != NULL && seen && closedir(d) == 0, "readdir finds the file");
    char cwd[64];
    check(chdir("/tmp/lb_dir") == 0 && getcwd(cwd, sizeof(cwd)) != NULL &&
              strcmp(cwd, "/tmp/lb_dir") == 0,
          "chdir + getcwd");
    check(access("moved", R_OK) == 0 && chdir("/") == 0, "relative access");
    check(unlink("/tmp/lb_dir/moved") == 0 && rmdir("/tmp/lb_dir") == 0, "unlink + rmdir");
    check(open("/tmp/lb_none", O_RDONLY) == -1 && errno == ENOENT, "ENOENT");
    check(stat("/tmp/lb_dir", &st) == -1 && errno == ENOENT, "gone after rmdir");
}

static void test_malloc(void)
{
    char *big = malloc(4 << 20); /* mmap-backed */
    check(big != NULL, "malloc 4 MB");
    if (big != NULL) {
        memset(big, 0x5a, 4 << 20);
        check(big[0] == 0x5a && big[(4 << 20) - 1] == 0x5a, "4 MB usable");
        free(big);
    }
    void *small[500];
    int ok = 1;
    for (int i = 0; i < 500; i++) {
        small[i] = malloc((size_t)(i % 97) + 1);
        ok &= small[i] != NULL;
    }
    for (int i = 0; i < 500; i++) {
        free(small[i]);
    }
    char *r = malloc(16);
    ok &= r != NULL;
    if (r != NULL) {
        strcpy(r, "grow");
        r = realloc(r, 100000);
        ok &= r != NULL && strcmp(r, "grow") == 0;
        free(r);
    }
    check(ok, "small mallocs + realloc");
}

static void test_pipe_writev(void)
{
    int p[2];
    check(pipe(p) == 0, "pipe");
    struct iovec iov[3] = { { "ab", 2 }, { "", 0 }, { "cdef", 4 } };
    check(writev(p[1], iov, 3) == 6, "writev to a pipe");
    char buf[8] = { 0 };
    struct iovec rv[2] = { { buf, 3 }, { buf + 3, 5 } };
    check(readv(p[0], rv, 2) == 6 && memcmp(buf, "abcdef", 6) == 0, "readv from a pipe");
    check(close(p[1]) == 0 && read(p[0], buf, 1) == 0 && close(p[0]) == 0, "EOF + close");
}

/* Over PIPE_BUF bytes: writev goes one iovec at a time, readv fills its first iovecs. */
static void test_pipe_big_vec(void)
{
    static char out[10000], in[10000];
    for (size_t i = 0; i < sizeof(out); i++) {
        out[i] = (char)(i * 13u + (i >> 8));
    }
    int p[2];
    int ok = pipe(p) == 0;
    struct iovec w[3] = { { out, 3000 }, { out, 0 }, { out + 3000, 7000 } };
    ok = ok && writev(p[1], w, 3) == (ssize_t)sizeof(out);
    size_t got = 0;
    while (ok && got < sizeof(in)) {
        size_t rest = sizeof(in) - got, half = rest / 2;
        struct iovec r[2] = { { in + got, half }, { in + got + half, rest - half } };
        ssize_t n = readv(p[0], r, 2);
        ok = n > 0;
        got += ok ? (size_t)n : 0;
    }
    ok = ok && memcmp(in, out, sizeof(in)) == 0;
    check(ok && close(p[0]) == 0 && close(p[1]) == 0, "writev/readv over PIPE_BUF on a pipe");
}

static void test_ids_time(void)
{
    check(getpid() > 1 && getppid() >= 1 && getuid() == geteuid(), "ids");
    struct timespec a, b;
    check(clock_gettime(CLOCK_MONOTONIC, &a) == 0 && clock_gettime(CLOCK_MONOTONIC, &b) == 0 &&
              (b.tv_sec > a.tv_sec || (b.tv_sec == a.tv_sec && b.tv_nsec >= a.tv_nsec)),
          "monotonic clock");
    check(clock_gettime(CLOCK_REALTIME, &a) == 0 && a.tv_nsec < 1000000000L, "realtime clock");
}

int main(void)
{
    test_stdio_files();
    test_stat_dirs();
    test_malloc();
    test_pipe_writev();
    test_pipe_big_vec();
    test_ids_time();
    printf("libc_basic: %d checks, %d failed\n", checks, failures);
    return failures;
}
