/*
 * libc_groups.c - read-only boot mounts, supplementary groups and set-ID bits:
 * setgroups/getgroups limits, group access/chown/chmod through a supplementary group, and
 * S_ISUID/S_ISGID dropped by every call that lets a non-root process change a file's data.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define DIR_PATH "/tmp/groups"
#define OTHER    DIR_PATH "/other"   /* root:300 0640 */
#define SHARED   DIR_PATH "/shared"  /* root:200 0640 */
#define OWNED    DIR_PATH "/owned"   /* 1000:100 */
#define FOREIGN  DIR_PATH "/foreign" /* 1000:300 */
#define SETID    DIR_PATH "/setid"   /* root:root, set-ID */
#define USER     1000
#define GROUP    100
#define EXTRA    200
#define OUTSIDE  300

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

/* Runs fn as USER:GROUP with supplementary group EXTRA; returns its exit code. */
static int as_user(int (*fn)(void))
{
    pid_t pid = fork();
    if (pid == 0) {
        gid_t extra = EXTRA;
        if (setgroups(1, &extra) != 0 || setgid(GROUP) != 0 || setuid(USER) != 0) {
            _exit(99);
        }
        _exit(fn());
    }
    int st = -1;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int make_file(const char *path, uid_t uid, gid_t gid, mode_t mode)
{
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (fd < 0) {
        return -1;
    }
    int ok = write(fd, "data", 4) == 4 && fchown(fd, uid, gid) == 0 && fchmod(fd, mode) == 0;
    return close(fd) == 0 && ok ? 0 : -1;
}

static int mode_of(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (int)(st.st_mode & 07777) : -1;
}

/* ---- setgroups / getgroups ---- */

static int user_cannot_setgroups(void)
{
    gid_t g = OUTSIDE;
    return setgroups(1, &g) == -1 && errno == EPERM ? 0 : 1;
}

static int user_groups_survive_fork(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        gid_t g = 0;
        _exit(getgroups(1, &g) == 1 && g == EXTRA ? 0 : 1);
    }
    int st = -1;
    return waitpid(pid, &st, 0) == pid && st == 0 ? 0 : 1;
}

static void test_limits(void)
{
    gid_t set[NGROUPS_MAX + 1], got[NGROUPS_MAX + 1];
    for (int i = 0; i <= NGROUPS_MAX; i++) {
        set[i] = (gid_t)(5000 + i);
        got[i] = 0;
    }
    check("setgroups(NGROUPS_MAX)", setgroups(NGROUPS_MAX, set) == 0);
    check("getgroups(0) counts", getgroups(0, NULL) == NGROUPS_MAX);
    check("getgroups returns all", getgroups(NGROUPS_MAX, got) == NGROUPS_MAX && got[0] == set[0] &&
                                       got[NGROUPS_MAX - 1] == set[NGROUPS_MAX - 1]);
    errno = 0;
    check("getgroups short buffer", getgroups(1, got) == -1 && errno == EINVAL);
    errno = 0;
    check("setgroups past limit", setgroups(NGROUPS_MAX + 1, set) == -1 && errno == EINVAL);
    check("failed setgroups keeps list", getgroups(0, NULL) == NGROUPS_MAX);
    check("setgroups(0)", setgroups(0, NULL) == 0 && getgroups(0, NULL) == 0);
    check("setgroups needs root", as_user(user_cannot_setgroups) == 0);
    check("groups survive fork", as_user(user_groups_survive_fork) == 0);
}

/* ---- access, chown and chmod through a supplementary group ---- */

static int user_reads_shared(void)
{
    return open(SHARED, O_RDONLY) >= 0 ? 0 : 1;
}

static int user_cannot_read_other(void)
{
    return open(OTHER, O_RDONLY) == -1 && errno == EACCES ? 0 : 1;
}

static int user_chown_to_extra(void)
{
    return chown(OWNED, (uid_t)-1, EXTRA) == 0 ? 0 : 1;
}

static int user_cannot_chown_outside(void)
{
    return chown(OWNED, (uid_t)-1, OUTSIDE) == -1 && errno == EPERM ? 0 : 1;
}

static int user_sets_sgid(void)
{
    return chmod(OWNED, 02755) == 0 && chmod(FOREIGN, 02755) == 0 ? 0 : 1;
}

static void test_group_rights(void)
{
    struct stat st;
    check("make files", make_file(SHARED, 0, EXTRA, 0640) == 0 &&
                            make_file(OTHER, 0, OUTSIDE, 0640) == 0 &&
                            make_file(OWNED, USER, GROUP, 0644) == 0 &&
                            make_file(FOREIGN, USER, OUTSIDE, 0644) == 0);
    check("read through extra group", as_user(user_reads_shared) == 0);
    check("no read outside groups", as_user(user_cannot_read_other) == 0);
    check("chown to extra group", as_user(user_chown_to_extra) == 0);
    check("chown changed the group", stat(OWNED, &st) == 0 && st.st_gid == EXTRA);
    check("no chown outside groups", as_user(user_cannot_chown_outside) == 0);
    check("chmod g+s", as_user(user_sets_sgid) == 0);
    check("S_ISGID kept for extra group", mode_of(OWNED) == 02755);
    check("S_ISGID dropped outside groups", mode_of(FOREIGN) == 0755);
}

/* ---- set-ID bits are dropped when the data changes ---- */

static int user_write(void)
{
    int fd = open(SETID, O_WRONLY);
    return write(fd, "x", 1) == 1 ? 0 : 1;
}

static int user_pwrite(void)
{
    int fd = open(SETID, O_WRONLY);
    return pwrite(fd, "x", 1, 2) == 1 ? 0 : 1;
}

static int user_writev(void)
{
    int fd = open(SETID, O_WRONLY);
    char b[2] = { 'x', 'y' };
    struct iovec v[2] = { { &b[0], 1 }, { &b[1], 1 } };
    return writev(fd, v, 2) == 2 ? 0 : 1;
}

static int user_ftruncate(void)
{
    int fd = open(SETID, O_WRONLY);
    return ftruncate(fd, 1) == 0 ? 0 : 1;
}

static int user_truncate(void)
{
    return truncate(SETID, 1) == 0 ? 0 : 1;
}

static int user_open_trunc(void)
{
    return open(SETID, O_WRONLY | O_TRUNC) >= 0 ? 0 : 1;
}

static int user_only_reads(void)
{
    char b;
    int fd = open(SETID, O_RDONLY);
    return read(fd, &b, 1) == 1 && write(fd, "x", 1) == -1 && errno == EBADF ? 0 : 1;
}

/* Mode of a fresh `mode` file after a user ran fn on it, or -1. */
static int mode_after(int (*fn)(void), mode_t mode)
{
    return make_file(SETID, 0, 0, mode) == 0 && as_user(fn) == 0 ? mode_of(SETID) : -1;
}

static void test_setid_bits(void)
{
    check("write drops set-ID", mode_after(user_write, 06777) == 0777);
    check("pwrite drops set-ID", mode_after(user_pwrite, 06777) == 0777);
    check("writev drops set-ID", mode_after(user_writev, 06777) == 0777);
    check("ftruncate drops set-ID", mode_after(user_ftruncate, 06777) == 0777);
    check("truncate drops set-ID", mode_after(user_truncate, 06777) == 0777);
    check("O_TRUNC drops set-ID", mode_after(user_open_trunc, 06777) == 0777);
    check("reading keeps set-ID", mode_after(user_only_reads, 06777) == 06777);
    check("S_ISGID without g+x stays", mode_after(user_write, 06767) == 02767);
    check("root write keeps set-ID",
          make_file(SETID, 0, 0, 06777) == 0 && user_write() == 0 && mode_of(SETID) == 06777);
}

static void test_boot_dirs(void)
{
    struct statvfs st;
    check("root", geteuid() == 0);
    check("bin read-only", statvfs("/bin", &st) == 0 && (st.f_flag & ST_RDONLY));
    check("sbin read-only", statvfs("/sbin", &st) == 0 && (st.f_flag & ST_RDONLY));
    check("tmp writable", statvfs("/tmp", &st) == 0 && !(st.f_flag & ST_RDONLY));
    check("access", access("/bin/hello_link", W_OK) == -1 && errno == EROFS);
    check("create", open("/bin/new", O_CREAT | O_WRONLY, 0600) == -1 && errno == EROFS);
    int dir = open("/sbin", O_DIRECTORY | O_RDONLY);
    check("relative create", dir >= 0 && openat(dir, "new", O_CREAT | O_RDWR, 0600) == -1 &&
                                 errno == EROFS && close(dir) == 0);
    check("mkdir", mkdir("/sbin/newdir", 0700) == -1 && errno == EROFS);
    check("symlink", symlink("/tmp", "/bin/tmp") == -1 && errno == EROFS);
    check("link", link("/bin/hello_static", "/bin/newlink") == -1 && errno == EROFS);
    check("link out", link("/bin/hello_static", "/tmp/newlink") == -1 && errno == EXDEV);
    check("rename", rename("/bin/hello_link", "/bin/newname") == -1 && errno == EROFS);
    check("unlink", unlink("/bin/hello_link") == -1 && errno == EROFS);
    check("rename mount", rename("/bin", "/oldbin") == -1 && errno == EBUSY);
    check("rmdir mount", rmdir("/sbin") == -1 && errno == EBUSY);
}

static void test_boot_file(void)
{
    const char *path = "/bin/hello_link";
    check("open through link", open(path, O_RDWR) == -1 && errno == EROFS);
    check("read plus truncate", open(path, O_RDONLY | O_TRUNC) == -1 && errno == EROFS);
    check("truncate", truncate(path, 0) == -1 && errno == EROFS);
    check("chmod", chmod(path, 0777) == -1 && errno == EROFS);
    check("chown", chown(path, USER, GROUP) == -1 && errno == EROFS);
    check("timestamps", utimensat(AT_FDCWD, path, NULL, 0) == -1 && errno == EROFS);
    int fd = open(path, O_RDONLY);
    check("fchmod", fd >= 0 && fchmod(fd, 0777) == -1 && errno == EROFS);
    check("write", write(fd, "x", 1) == -1 && errno == EBADF);
    check("shared write", mmap(NULL, 1, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED &&
                              errno == EACCES);
    char *shared = mmap(NULL, 1, PROT_READ, MAP_SHARED, fd, 0);
    check("no shared upgrade", shared != MAP_FAILED &&
                                   mprotect(shared, 1, PROT_READ | PROT_WRITE) == -1 &&
                                   errno == EACCES && munmap(shared, 1) == 0);
    char *copy = mmap(NULL, 1, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    char byte = 0;
    if (copy != MAP_FAILED) {
        *copy = 'x';
    }
    check("private write leaves ELF intact", copy != MAP_FAILED && *copy == 'x' &&
                                                 munmap(copy, 1) == 0 && read(fd, &byte, 1) == 1 &&
                                                 byte == 0x7f && close(fd) == 0);
}

int main(void)
{
    test_boot_dirs();
    test_boot_file();
    check("mkdir", mkdir(DIR_PATH, 0755) == 0);
    test_limits();
    test_group_rights();
    test_setid_bits();
    check("cleanup", unlink(SHARED) == 0 && unlink(OTHER) == 0 && unlink(OWNED) == 0 &&
                         unlink(FOREIGN) == 0 && unlink(SETID) == 0 && rmdir(DIR_PATH) == 0);
    printf("libc_groups: %d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
