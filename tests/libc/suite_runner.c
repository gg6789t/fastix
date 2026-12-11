/*
 * suite_runner.c - Phase 5F in-guest test runner (/mnt/fastix-run on the proof ext2 disk).
 * Reads /mnt/manifest.txt (`CD <dir>` and `RUN <name> <timeout_s> <cmd> [args...]`), runs
 * each binary with a per-test timeout, captures failure output, and prints structured lines.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LINE_MAX_SZ 1024
#define MAX_ARGS    32
#define CAP_MAX     1024

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void drain_pipe(int fd, char *buf, size_t *used, size_t cap)
{
    for (;;) {
        char tmp[256];
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n <= 0) {
            break;
        }
        if (*used < cap) {
            size_t take = (size_t)n;
            if (*used + take > cap) {
                take = cap - *used;
            }
            memcpy(buf + *used, tmp, take);
            *used += take;
        }
    }
}

static void print_one_line(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        putchar((c == '\n' || c == '\r') ? ' ' : c);
    }
}

static int wait_child(pid_t pid, int pfd, int timeout_s, int stream, char *cap, size_t *used,
                      size_t cap_sz, int *status)
{
    uint64_t deadline = mono_ms() + (uint64_t)timeout_s * 1000u;
    for (;;) {
        if (!stream) {
            drain_pipe(pfd, cap, used, cap_sz);
        }
        if (waitpid(pid, status, WNOHANG) == pid) {
            return 0;
        }
        if (mono_ms() >= deadline) {
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            (void)waitpid(pid, status, 0);
            return 1;
        }
        struct timespec nap = { 0, 5000000 };
        nanosleep(&nap, NULL);
    }
}

static int run_one(const char *name, int timeout_s, char **argv, int stream)
{
    int p[2] = { -1, -1 };
    if (!stream && (pipe(p) != 0 || fcntl(p[0], F_SETFL, O_NONBLOCK) != 0)) {
        printf("[SUITE FAIL] %s pipe-err=%d\n", name, errno);
        return 0;
    }
    pid_t pid = fork();
    if (pid == 0) {
        (void)setpgid(0, 0);
        if (!stream) {
            dup2(p[1], 1);
            dup2(p[1], 2);
            close(p[0]);
            close(p[1]);
        }
        execv(argv[0], argv);
        printf("execv(%s) failed: errno=%d\n", argv[0], errno);
        _exit(127);
    }
    if (!stream) {
        close(p[1]);
    }
    char cap[CAP_MAX];
    size_t used = 0;
    int status = 0;
    int timed_out = wait_child(pid, p[0], timeout_s, stream, cap, &used, sizeof(cap), &status);
    if (!stream) {
        drain_pipe(p[0], cap, &used, sizeof(cap));
        close(p[0]);
    }
    int ok = !timed_out && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (ok) {
        printf("[SUITE PASS] %s\n", name);
    } else {
        printf("[SUITE FAIL] %s %s=%d out=", name,
               timed_out ? "timeout_s" : (WIFSIGNALED(status) ? "sig" : "rc"),
               timed_out ? timeout_s
                         : (WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status)));
        print_one_line(cap, used);
        putchar('\n');
    }
    fflush(stdout);
    return ok;
}

static int split_tokens(char *line, char *tok[MAX_ARGS])
{
    int n = 0;
    for (char *p = line; *p != '\0' && n < MAX_ARGS - 1;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        tok[n++] = p;
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
            p++;
        }
        if (*p != '\0') {
            *p++ = '\0';
        }
    }
    tok[n] = NULL;
    return n;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    FILE *f = fopen("/mnt/manifest.txt", "r");
    if (f == NULL) {
        printf("suite_runner: cannot open /mnt/manifest.txt (errno=%d)\n", errno);
        return 1;
    }
    char line[LINE_MAX_SZ];
    int passed = 0, failed = 0;
    while (fgets(line, sizeof(line), f) != NULL) {
        if (line[0] == '#' || line[0] == '\n') {
            continue;
        }
        char *tok[MAX_ARGS];
        int n = split_tokens(line, tok);
        if (n >= 2 && strcmp(tok[0], "CD") == 0) {
            if (chdir(tok[1]) != 0) {
                printf("suite_runner: chdir(%s) failed: %d\n", tok[1], errno);
            }
            continue;
        }
        if (n >= 4 && (strcmp(tok[0], "RUN") == 0 || strcmp(tok[0], "RUNS") == 0)) {
            int ok = run_one(tok[1], atoi(tok[2]), &tok[3], strcmp(tok[0], "RUNS") == 0);
            if (ok) {
                passed++;
            } else {
                failed++;
            }
        }
    }
    fclose(f);
    printf("[SUITE SUMMARY] passed=%d failed=%d total=%d\n", passed, failed, passed + failed);
    fflush(stdout);
    return 0;
}
