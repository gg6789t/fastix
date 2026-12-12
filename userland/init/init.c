/*
 * init.c - Fastix PID 1 supervisor (AGENTS.md Section 8.2).
 * Sets environment, attaches /dev/console, runs /etc/rc, spawns interactive /bin/sh
 * with a controlling terminal, reaps orphans, and handles clean poweroff/reboot.
 */
#define _GNU_SOURCE
#include <errno.h>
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

static pid_t spawn_shell(char *const argv[], bool interactive)
{
    pid_t pid = _Fork();
    if (pid != 0) {
        return pid;
    }
    if (interactive) {
        (void)setsid();
        int cfd = open("/dev/console", O_RDWR);
        if (cfd >= 0) {
            (void)ioctl(cfd, TIOCSCTTY, 1);
            if (cfd != 0) {
                (void)dup2(cfd, 0);
            }
            (void)dup2(cfd, 1);
            (void)dup2(cfd, 2);
            if (cfd > 2) {
                (void)close(cfd);
            }
        }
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
    pid_t pid = spawn_shell(argv, false);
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

int main(void)
{
    open_console();
    mount_base_fs();
    install_signals();
    run_rc();

    char *const sh_argv[] = { "-sh", NULL };
    pid_t shell_pid = spawn_shell(sh_argv, true);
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
                shell_pid = spawn_shell(sh_argv, true);
            }
            continue;
        }
        if (dead == shell_pid && shutdown_sig == 0) {
            shell_pid = spawn_shell(sh_argv, true);
        }
    }
}
