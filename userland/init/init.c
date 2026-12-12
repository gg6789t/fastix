/*
 * init.c - Fastix PID 1 supervisor (AGENTS.md Section 8.2).
 * Sets environment, attaches /dev/console, runs /etc/rc, spawns interactive /bin/sh
 * with a controlling terminal, reaps orphans, and handles clean poweroff/reboot.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fastix/console.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t shutdown_sig;

static char *const init_env[] = {
    "PATH=/bin:/sbin:/usr/bin:/usr/sbin",
    "HOME=/root",
    "TERM=vt100",
    "USER=root",
    "SHELL=/bin/sh",
    NULL,
};

static void say(const char *s)
{
    size_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    (void)write(1, s, n);
}

static void on_shutdown_sig(int sig)
{
    if (shutdown_sig == 0) {
        shutdown_sig = sig;
    }
}

static void open_console(void)
{
    int fd = open("/dev/console", O_RDWR | O_NOCTTY);
    if (fd < 0) {
        return;
    }
    if (fd != 0) {
        (void)dup2(fd, 0);
    }
    (void)dup2(fd, 1);
    (void)dup2(fd, 2);
    if (fd > 2) {
        (void)close(fd);
    }
}

static void mount_base_fs(void)
{
    (void)mkdir("/proc", 0555);
    (void)mount("proc", "/proc", "procfs", 0, NULL);
    (void)mkdir("/dev", 0755);
    (void)mount("dev", "/dev", "devfs", 0, NULL);
    (void)mkdir("/tmp", 01777);
    (void)mkdir("/root", 0700);
}

static pid_t spawn_shell(char *const argv[], const char *tty)
{
    pid_t pid = _Fork();
    if (pid != 0) {
        return pid;
    }
    if (tty != NULL) {
        if (setsid() < 0) {
            _exit(126);
        }
        int cfd = open(tty, O_RDWR);
        if (cfd < 0 || ioctl(cfd, TIOCSCTTY, 1) < 0) {
            _exit(126);
        }
        for (int i = 0; i < 3; i++) {
            if (cfd != i && dup2(cfd, i) < 0) {
                _exit(126);
            }
        }
        if (cfd > 2) {
            (void)close(cfd);
        }
        say(tty);
        say("\n");
    }
    (void)chdir("/root");
    (void)execve("/bin/sh", argv, init_env);
    say("init: exec /bin/sh failed\n");
    _exit(127);
}

static void run_rc(void)
{
    struct stat st;
    if (stat("/etc/rc", &st) != 0) {
        return;
    }
    char *const argv[] = { "/bin/sh", "/etc/rc", NULL };
    pid_t pid = spawn_shell(argv, NULL);
    if (pid < 0) {
        return;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
}

static void do_shutdown(int sig)
{
    say("init: shutting down\n");
    (void)kill(-1, SIGTERM);
    struct timespec step = { 0, 50000000 }; /* 50 ms */
    for (int i = 0; i < 20; i++) {
        int st = 0;
        while (waitpid(-1, &st, WNOHANG) > 0) {
        }
        if (errno == ECHILD) {
            break;
        }
        (void)nanosleep(&step, NULL);
    }
    (void)kill(-1, SIGKILL);
    int st = 0;
    while (waitpid(-1, &st, WNOHANG) > 0) {
    }
    sync();
    int cmd = (sig == SIGUSR2 || sig == SIGINT) ? RB_AUTOBOOT : RB_POWER_OFF;
    (void)reboot(cmd);
    for (;;) {
        (void)pause();
    }
}

static void install_signals(void)
{
    struct sigaction sa;
    sa.sa_handler = on_shutdown_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGUSR1, &sa, NULL);
    (void)sigaction(SIGUSR2, &sa, NULL);
}

static pid_t start_terminal(unsigned vt)
{
    char *const argv[] = { "-sh", NULL };
    if (vt == 0) {
        return spawn_shell(argv, "/dev/console");
    }
    _Static_assert(FASTIX_VT_COUNT <= 9, "single-digit terminal names");
    char path[] = "/dev/tty1";
    path[sizeof(path) - 2] = (char)('1' + vt);
    int fd = open(path, O_RDWR | O_NOCTTY);
    if (fd < 0) {
        return -1;
    }
    (void)close(fd);
    return spawn_shell(argv, path);
}

int main(void)
{
    open_console();
    mount_base_fs();
    install_signals();
    run_rc();

    pid_t shells[FASTIX_VT_COUNT];
    for (unsigned vt = 0; vt < FASTIX_VT_COUNT; vt++) {
        shells[vt] = start_terminal(vt);
    }
    for (;;) {
        if (shutdown_sig != 0) {
            do_shutdown(shutdown_sig);
        }
        int status = 0;
        pid_t dead = waitpid(-1, &status, 0);
        if (dead < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == ECHILD && shutdown_sig == 0) {
                shells[0] = start_terminal(0);
            }
            continue;
        }
        for (unsigned vt = 0; vt < FASTIX_VT_COUNT && !shutdown_sig; vt++) {
            if (dead == shells[vt]) {
                shells[vt] = start_terminal(vt);
                break;
            }
        }
    }
}
