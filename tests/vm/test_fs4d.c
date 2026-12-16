/*
 * test_fs4d.c - Phase 4D behavioral QEMU tests: cpiofs initramfs, file-backed execve
 * (dynamic scripts, permissions, relative paths, symlinks, setuid), devfs (char devices,
 * virtio_rng, console, /dev/vda unaligned block I/O), and procfs (system files, /proc/self,
 * /proc/<pid>/{stat,status,cmdline,exe,cwd,maps,fd/}). Every test verifies zero leaks.
 */
#include <stdbool.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/mman.h>
#include <fastix/signal_abi.h>
#include <fastix_sys/sys.h>
#include <libos/mem.h>

#include "vfsutil.h"
#include "vmtest.h"

static size_t slen(const char *s)
{
    size_t n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static bool str_contains(const char *hay, size_t hlen, const char *needle)
{
    size_t nlen = slen(needle);
    if (nlen == 0 || nlen > hlen) {
        return false;
    }
    for (size_t i = 0; i + nlen <= hlen; i++) {
        if (memcmp(hay + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static int64_t read_all(const char *path, char *buf, size_t cap)
{
    int64_t fd = v_open(path, FASTIX_O_RDONLY, 0);
    if (fd < 0) {
        return fd;
    }
    size_t total = 0;
    while (total + 1 < cap) {
        int64_t n = v_read(fd, buf + total, cap - 1 - total);
        if (n < 0) {
            (void)v_close(fd);
            return n;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    buf[total] = '\0';
    (void)v_close(fd);
    return (int64_t)total;
}

static bool dir_has(const char *path, const char *want)
{
    int64_t fd = v_open(path, FASTIX_O_RDONLY | FASTIX_O_DIRECTORY, 0);
    if (fd < 0) {
        return false;
    }
    uint8_t buf[2048];
    bool found = false;
    size_t wlen = slen(want);
    for (;;) {
        int64_t n = v_getdents(fd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        size_t off = 0;
        while (off < (size_t)n) {
            const struct fastix_dirent64 *d =
                (const struct fastix_dirent64 *)(const void *)(buf + off);
            if (slen(d->d_name) == wlen && memcmp(d->d_name, want, wlen) == 0) {
                found = true;
            }
            off += d->d_reclen;
        }
    }
    (void)v_close(fd);
    return found;
}

static void u2dec(char *out, uint64_t v)
{
    char tmp[24];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v != 0);
    for (int i = 0; i < n; i++) {
        out[i] = tmp[n - 1 - i];
    }
    out[n] = '\0';
}

static void u2hex12(char out[13], uint64_t v)
{
    static const char hex[] = "0123456789abcdef";
    for (int i = 11; i >= 0; i--) {
        out[i] = hex[v & 0xFu];
        v >>= 4;
    }
    out[12] = '\0';
}

static void join_path(char *dst, const char *a, const char *b, const char *c)
{
    size_t pos = 0;
    const char *parts[3] = { a, b, c };
    for (int i = 0; i < 3; i++) {
        if (parts[i] == NULL) {
            continue;
        }
        size_t n = slen(parts[i]);
        memcpy(dst + pos, parts[i], n);
        pos += n;
    }
    dst[pos] = '\0';
}

/* ---- 1. cpiofs initramfs ---- */

static void t_cpiofs_initramfs(void)
{
    struct vfs_counts before = v_counts();
    char buf[64];
    struct fastix_stat st;

    int ok = read_all("/etc/hostname", buf, sizeof(buf)) == 7 && str_same(buf, "fastix\n");
    ok &= v_stat("/etc/hostname", &st, 0) == 0 && (st.st_mode & 0777u) == 0644u;

    /* Programs and isolated driver ELFs were unpacked from initramfs.cpio. */
    static const char *const elfs[] = {
        "/bin/vmtest",      "/bin/hello_static",       "/bin/hello_pie",
        "/bin/exec_helper", "/lib/drivers/uart_pl011", "/lib/drivers/virtio_blk",
    };
    for (size_t i = 0; i < sizeof(elfs) / sizeof(elfs[0]) && ok; i++) {
        int64_t fd = v_open(elfs[i], FASTIX_O_RDONLY, 0);
        uint8_t magic[4] = { 0 };
        ok &= fd >= 0 && v_fstat(fd, &st) == 0 && (st.st_mode & 0777u) == 0755u &&
              v_read(fd, magic, 4) == 4 &&
              memcmp(magic,
                     "\x7f"
                     "ELF",
                     4) == 0 &&
              v_close(fd) == 0;
    }

    /* Symlink /bin/hello_link -> hello_static unpacked cleanly. */
    int64_t rl = v_readlink("/bin/hello_link", buf, sizeof(buf) - 1);
    ok &= rl == 12 && memcmp(buf, "hello_static", 12) == 0;
    struct fastix_stat st1, st2;
    ok &= v_stat("/bin/hello_link", &st1, 0) == 0 && v_stat("/bin/hello_static", &st2, 0) == 0 &&
          st1.st_ino == st2.st_ino;

    ok &= v_same_counts(before, v_counts());
    vmtest_report("cpiofs_initramfs_and_symlink", ok);
}

/* ---- 2. file-backed execve (dynamic script, perms, relative path, symlink, setuid) ---- */

static int64_t sys_execve(const char *path, const char *const *argv, const char *const *envp)
{
    return fastix_sys3(FASTIX_SYS_execve, (uint64_t)(uintptr_t)path, (uint64_t)(uintptr_t)argv,
                       (uint64_t)(uintptr_t)envp);
}

static void t_execve_vfs(void)
{
    struct vm_test_stats pbefore = vmtest_get_stats();
    struct vfs_counts vbefore = v_counts();
    int ok = 1, st = 0;

    /* Create a new #! script at runtime with mode 0644 (not executable). */
    const char *script = "#!/bin/exec_helper check_dyn\n";
    int64_t fd = v_open("/tmp/dyn_sh", FASTIX_O_CREAT | FASTIX_O_WRONLY | FASTIX_O_TRUNC, 0644);
    ok &= fd >= 0 && v_write(fd, script, slen(script)) == (int64_t)slen(script) && v_close(fd) == 0;

    const char *argv_dyn[] = { "ignored", "ok", NULL };
    const char *envp_empty[] = { NULL };
    /* Must reject non-executable file and directory with EACCES. */
    ok &= sys_execve("/tmp/dyn_sh", argv_dyn, envp_empty) == -FASTIX_EACCES;
    ok &= sys_execve("/tmp", argv_dyn, envp_empty) == -FASTIX_EACCES;

    /* chmod 0755 -> relative execve("./dyn_sh") after chdir("/tmp") succeeds! */
    ok &= v_chmod("/tmp/dyn_sh", 0755) == 0;
    int64_t pid = fastix_sys0(FASTIX_SYS_fork);
    if (pid == 0) {
        if (v_chdir("/tmp") != 0) {
            vmtest_exit(1);
        }
        (void)sys_execve("./dyn_sh", argv_dyn, envp_empty);
        vmtest_exit(2);
    }
    ok &= pid > 0 && vmtest_wait4(pid, &st, 0) == pid && st == FASTIX_W_EXITED(95);

    /* execve through a symlink to an ELF binary (/bin/hello_link -> hello_static). */
    pid = fastix_sys0(FASTIX_SYS_fork);
    if (pid == 0) {
        const char *argv_hi[] = { "hello_static", NULL };
        const char *envp_hi[] = { "FASTIX=1", NULL };
        (void)sys_execve("/bin/hello_link", argv_hi, envp_hi);
        vmtest_exit(3);
    }
    ok &= pid > 0 && vmtest_wait4(pid, &st, 0) == pid && st == FASTIX_W_EXITED(42);

    /* setuid bit: copy /bin/exec_helper to /tmp/suid_bin, chmod 04755, exec as uid 1000. */
    int64_t sfd = v_open("/bin/exec_helper", FASTIX_O_RDONLY, 0);
    int64_t dfd = v_open("/tmp/suid_bin", FASTIX_O_CREAT | FASTIX_O_WRONLY | FASTIX_O_TRUNC, 0755);
    ok &= sfd >= 0 && dfd >= 0;
    uint8_t cpbuf[4096];
    for (;;) {
        int64_t n = v_read(sfd, cpbuf, sizeof(cpbuf));
        if (n <= 0) {
            ok &= (n == 0);
            break;
        }
        ok &= v_write(dfd, cpbuf, (uint64_t)n) == n;
    }
    ok &= v_close(sfd) == 0 && v_close(dfd) == 0 && v_chmod("/tmp/suid_bin", 04755) == 0;

    pid = fastix_sys0(FASTIX_SYS_fork);
    if (pid == 0) {
        if (fastix_sys3(FASTIX_SYS_setresuid, 1000, 1000, 1000) != 0) {
            vmtest_exit(4);
        }
        const char *argv_suid[] = { "/tmp/suid_bin", "check_suid", NULL };
        (void)sys_execve("/tmp/suid_bin", argv_suid, envp_empty);
        vmtest_exit(5);
    }
    ok &= pid > 0 && vmtest_wait4(pid, &st, 0) == pid && st == FASTIX_W_EXITED(96);

    ok &= v_unlink("/tmp/dyn_sh") == 0 && v_unlink("/tmp/suid_bin") == 0;
    ok &= v_same_counts(vbefore, v_counts()) && vmtest_same_stats(pbefore, vmtest_get_stats());
    vmtest_report("execve_vfs_dynamic_script_perms_symlink_suid", ok);
}

/* ---- 3. devfs character devices + RNG + console ---- */

static bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0) {
            return false;
        }
    }
    return true;
}

static void t_devfs_chars(void)
{
    struct vfs_counts before = v_counts();
    struct fastix_stat st;
    uint8_t buf[256], buf2[64];

    /* Directory listing of /dev. */
    int ok = dir_has("/dev", "null") && dir_has("/dev", "zero") && dir_has("/dev", "full") &&
             dir_has("/dev", "random") && dir_has("/dev", "urandom") &&
             dir_has("/dev", "console") && dir_has("/dev", "vda") && dir_has("/dev", "pts") &&
             dir_has("/dev", "shm");

    /* /dev/null */
    int64_t fd = v_open("/dev/null", FASTIX_O_RDWR | FASTIX_O_TRUNC, 0);
    ok &= fd >= 0 && v_fstat(fd, &st) == 0 && (st.st_mode & FASTIX_S_IFMT) == FASTIX_S_IFCHR &&
          st.st_rdev == fastix_makedev(1, 3);
    ok &= v_write(fd, "discard", 7) == 7 && v_read(fd, buf, 16) == 0 &&
          v_lseek(fd, 123, FASTIX_SEEK_SET) == 0 && v_close(fd) == 0;

    /* /dev/zero */
    fd = v_open("/dev/zero", FASTIX_O_RDWR, 0);
    memset(buf, 0xAA, 64);
    ok &= fd >= 0 && v_read(fd, buf, 64) == 64 && all_zero(buf, 64) && v_write(fd, "abc", 3) == 3 &&
          v_close(fd) == 0;

    /* /dev/full */
    fd = v_open("/dev/full", FASTIX_O_RDWR, 0);
    memset(buf, 0x55, 32);
    ok &= fd >= 0 && v_read(fd, buf, 32) == 32 && all_zero(buf, 32) &&
          v_write(fd, "x", 1) == -FASTIX_ENOSPC && v_close(fd) == 0;

    /* /dev/random (hardware virtio_rng) and /dev/urandom (ChaCha20 seeded from virtio_rng) */
    fd = v_open("/dev/random", FASTIX_O_RDWR, 0);
    ok &= fd >= 0 && v_read(fd, buf, 64) == 64 && v_read(fd, buf2, 64) == 64 &&
          !all_zero(buf, 64) && !all_zero(buf2, 64) && memcmp(buf, buf2, 64) != 0 &&
          v_close(fd) == 0;

    fd = v_open("/dev/urandom", FASTIX_O_RDWR, 0);
    ok &= fd >= 0 && v_read(fd, buf, 256) == 256 && !all_zero(buf, 256) &&
          v_write(fd, "seed", 4) == 4 && v_close(fd) == 0;

    /* /dev/console */
    fd = v_open("/dev/console", FASTIX_O_WRONLY, 0);
    ok &= fd >= 0 && v_write(fd, "  devfs console: ok\n", 20) == 20 && v_close(fd) == 0;

    /* /dev is read-only for create/unlink; second mount + umount leaks nothing. */
    ok &= v_open("/dev/nope", FASTIX_O_CREAT | FASTIX_O_RDWR, 0644) == -FASTIX_EROFS;
    ok &= v_unlink("/dev/null") == -FASTIX_EROFS;
    ok &= v_mkdir("/tmp/mdev", 0755) == 0 && v_mount("/tmp/mdev", "devfs") == 0 &&
          v_stat("/tmp/mdev/null", &st, 0) == 0 && v_umount("/tmp/mdev") == 0 &&
          v_rmdir("/tmp/mdev") == 0;

    ok &= v_same_counts(before, v_counts());
    vmtest_report("devfs_char_rng_console_and_mount", ok);
}

/* ---- 4. devfs /dev/vda block device ---- */

static void t_devfs_vda(void)
{
    struct vfs_counts before = v_counts();
    struct fastix_stat st;

    int64_t fd = v_open("/dev/vda", FASTIX_O_RDWR, 0);
    int ok = fd >= 0 && v_fstat(fd, &st) == 0 && (st.st_mode & FASTIX_S_IFMT) == FASTIX_S_IFBLK &&
             st.st_rdev == fastix_makedev(254, 0) && st.st_size >= 64 * 512;
    ok &= v_lseek(fd, 0, FASTIX_SEEK_END) == st.st_size;

    /* Write a known base pattern across sectors 4..6 (offsets 2048..3583). */
    uint8_t base[1536], verify[1536];
    for (size_t i = 0; i < sizeof(base); i++) {
        base[i] = (uint8_t)((i * 5u + 0x11u) & 0xFFu);
    }
    ok &= v_pwrite(fd, base, sizeof(base), 2048) == (int64_t)sizeof(base);

    /* Unaligned write across sector boundaries: offset 2048 + 500, length 700. */
    uint8_t patch[700];
    for (size_t i = 0; i < sizeof(patch); i++) {
        patch[i] = (uint8_t)((i * 11u + 0x7Eu) & 0xFFu);
    }
    ok &= v_pwrite(fd, patch, sizeof(patch), 2048 + 500) == (int64_t)sizeof(patch);
    memcpy(base + 500, patch, sizeof(patch));

    /* Verify via pread AND via lseek + read. */
    memset(verify, 0, sizeof(verify));
    ok &= v_pread(fd, verify, sizeof(verify), 2048) == (int64_t)sizeof(verify) &&
          memcmp(verify, base, sizeof(base)) == 0;
    memset(verify, 0, sizeof(verify));
    ok &= v_lseek(fd, 2048, FASTIX_SEEK_SET) == 2048 &&
          v_read(fd, verify, sizeof(verify)) == (int64_t)sizeof(verify) &&
          memcmp(verify, base, sizeof(base)) == 0;

    /* EOF checks. */
    ok &= v_pread(fd, verify, 16, (uint64_t)st.st_size) == 0;
    ok &= v_pwrite(fd, verify, 16, (uint64_t)st.st_size) == -FASTIX_ENOSPC;
    ok &= v_close(fd) == 0;

    ok &= v_same_counts(before, v_counts());
    vmtest_report("devfs_vda_block_unaligned_rw", ok);
}

/* ---- 5. procfs ---- */

static int run_procfs_once(void)
{
    static char buf[4096];
    char linkbuf[256];

    /* Top-level virtual files. */
    int64_t n = read_all("/proc/version", buf, sizeof(buf));
    int ok = n > 0 && str_contains(buf, (size_t)n, "Fastix");
    n = read_all("/proc/uptime", buf, sizeof(buf));
    ok &= n > 4 && str_contains(buf, (size_t)n, ".");
    n = read_all("/proc/mounts", buf, sizeof(buf));
    ok &= n > 0 && str_contains(buf, (size_t)n, "tmpfs / tmpfs") &&
          str_contains(buf, (size_t)n, "tmpfs /bin tmpfs ro ") &&
          str_contains(buf, (size_t)n, "tmpfs /sbin tmpfs ro ") &&
          str_contains(buf, (size_t)n, "devfs /dev devfs") &&
          str_contains(buf, (size_t)n, "procfs /proc procfs");
    ok &= v_mount_tmpfs("/bin") == -FASTIX_EROFS && v_umount("/bin") == -FASTIX_EBUSY;
    ok &= v_mount_tmpfs("/sbin") == -FASTIX_EROFS && v_umount("/sbin") == -FASTIX_EBUSY;
    n = read_all("/proc/meminfo", buf, sizeof(buf));
    ok &= n > 0 && str_contains(buf, (size_t)n, "MemTotal:") &&
          str_contains(buf, (size_t)n, "MemFree:");
    n = read_all("/proc/cpuinfo", buf, sizeof(buf));
    ok &= n > 0 && str_contains(buf, (size_t)n, "processor");
    n = read_all("/proc/loadavg", buf, sizeof(buf));
    ok &= n > 0 && str_contains(buf, (size_t)n, "0.00");
    n = read_all("/proc/stat", buf, sizeof(buf));
    ok &= n > 0 && str_contains(buf, (size_t)n, "processes ");

    /* /proc/self resolves to PID 1. */
    n = v_readlink("/proc/self", linkbuf, sizeof(linkbuf) - 1);
    ok &= n == 1 && linkbuf[0] == '1';
    n = read_all("/proc/self/status", buf, sizeof(buf));
    ok &= n > 0 && str_contains(buf, (size_t)n, "Name:\tvmtest") &&
          str_contains(buf, (size_t)n, "Pid:\t1\n") && str_contains(buf, (size_t)n, "PPid:\t0\n");
    n = read_all("/proc/self/stat", buf, sizeof(buf));
    ok &= n > 0 && str_contains(buf, (size_t)n, "1 (vmtest)");
    n = v_readlink("/proc/self/exe", linkbuf, sizeof(linkbuf) - 1);
    ok &= n == 11 && memcmp(linkbuf, "/bin/vmtest", 11) == 0;

    /* /proc/self/cwd tracks chdir. */
    ok &= v_chdir("/tmp") == 0;
    n = v_readlink("/proc/self/cwd", linkbuf, sizeof(linkbuf) - 1);
    ok &= n == 4 && memcmp(linkbuf, "/tmp", 4) == 0 && v_chdir("/") == 0;

    /* /proc/self/maps reflects live mmap / munmap. */
    int64_t mapped =
        fastix_sys6(FASTIX_SYS_mmap, 0, FASTIX_PAGE_SIZE, FASTIX_PROT_READ | FASTIX_PROT_WRITE,
                    FASTIX_MAP_PRIVATE | FASTIX_MAP_ANONYMOUS, (uint64_t)-1, 0);
    char hex_addr[13];
    u2hex12(hex_addr, (uint64_t)mapped);
    n = read_all("/proc/self/maps", buf, sizeof(buf));
    ok &= mapped > 0 && n > 0 && str_contains(buf, (size_t)n, hex_addr);
    ok &= fastix_sys2(FASTIX_SYS_munmap, (uint64_t)mapped, FASTIX_PAGE_SIZE) == 0;
    n = read_all("/proc/self/maps", buf, sizeof(buf));
    ok &= n > 0 && !str_contains(buf, (size_t)n, hex_addr);

    /* /proc/self/fd reflects open/close. */
    int64_t tfd = v_open("/etc/hostname", FASTIX_O_RDONLY, 0);
    char fd_s[16], fd_path[64];
    u2dec(fd_s, (uint64_t)tfd);
    join_path(fd_path, "/proc/self/fd/", fd_s, NULL);
    ok &= tfd >= 0 && dir_has("/proc/self/fd", fd_s) &&
          v_readlink(fd_path, linkbuf, sizeof(linkbuf) - 1) > 0;
    ok &= v_close(tfd) == 0 && v_readlink(fd_path, linkbuf, sizeof(linkbuf) - 1) == -FASTIX_ENOENT;

    /* /proc directory lists PID 1, PID 2 (vfsd), and a live child that vanishes after wait. */
    int32_t syncp[2] = { -1, -1 };
    ok &= fastix_sys2(FASTIX_SYS_pipe2, (uint64_t)(uintptr_t)syncp, 0) == 0;
    int64_t cpid = fastix_sys0(FASTIX_SYS_fork);
    if (cpid == 0) {
        char ch;
        (void)v_close(syncp[1]);
        (void)v_read(syncp[0], &ch, 1); /* wait until parent inspects /proc/<child> */
        (void)v_close(syncp[0]);
        vmtest_exit(0);
    }
    char cpid_s[16], cstat_path[64], want_pid[32];
    u2dec(cpid_s, (uint64_t)cpid);
    join_path(cstat_path, "/proc/", cpid_s, "/status");
    join_path(want_pid, "Pid:\t", cpid_s, "\n");
    ok &= cpid > 0 && dir_has("/proc", "self") && dir_has("/proc", "1") && dir_has("/proc", "2") &&
          dir_has("/proc", cpid_s);
    n = read_all(cstat_path, buf, sizeof(buf));
    ok &= n > 0 && str_contains(buf, (size_t)n, want_pid) &&
          str_contains(buf, (size_t)n, "PPid:\t1\n");
    ok &= v_close(syncp[0]) == 0 && v_write(syncp[1], "g", 1) == 1 && v_close(syncp[1]) == 0;
    int st = -1;
    ok &= vmtest_wait4(cpid, &st, 0) == cpid && st == 0;
    ok &= read_all(cstat_path, buf, sizeof(buf)) == -FASTIX_ENOENT;

    /* Second mount + umount of procfs leaks nothing. */
    struct fastix_stat fst;
    ok &= v_mkdir("/tmp/mproc", 0755) == 0 && v_mount("/tmp/mproc", "procfs") == 0 &&
          v_stat("/tmp/mproc/version", &fst, 0) == 0 && v_umount("/tmp/mproc") == 0 &&
          v_rmdir("/tmp/mproc") == 0;
    return ok;
}

static void t_procfs(void)
{
    /* Warm up vfsd's demand-paged procfs .bss buffers, then verify exact zero leaks. */
    int ok = run_procfs_once();
    struct vm_test_stats pbefore = vmtest_get_stats();
    struct vfs_counts before = v_counts();
    ok &= run_procfs_once();
    ok &= v_same_counts(before, v_counts()) && vmtest_same_stats(pbefore, vmtest_get_stats());
    vmtest_report("procfs_sys_self_maps_fd_and_child", ok);
}

void run_fs4d_tests(void)
{
    t_cpiofs_initramfs();
    t_execve_vfs();
    t_devfs_chars();
    t_devfs_vda();
    t_procfs();
}
