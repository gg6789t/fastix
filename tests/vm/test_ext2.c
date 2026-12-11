/*
 * test_ext2.c - Phase 4F QEMU tests: the ext2 driver on a real virtio disk across two boots.
 * tests/run_qemu_tests.py makes the image with tools/ext2img.py --populate and boots twice.
 * Boot 1 reads the host's files, writes files (big, sparse up to triple-indirect blocks,
 * MAP_SHARED into holes and seen by read()/write() at once, a pipe read by procd into a
 * mapped hole, a child exiting with unsaved data, unlinked-while-open), directories and links, fills the disk to
 * ENOSPC, syncs and unmounts. Boot 2 checks every byte and changes a little more. After each
 * boot the runner checks the image on the host (consistent, cleanly unmounted, contents).
 */
#include <stdbool.h>
#include <stdint.h>

#include <fastix/config.h>
#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/mman.h>
#include <fastix_sys/sys.h>
#include <libos/kprint.h>
#include <libos/mem.h>

#include "vfsutil.h"
#include "vmtest.h"

#define PAGE        FASTIX_PAGE_SIZE
#define RW          (FASTIX_PROT_READ | FASTIX_PROT_WRITE)
#define MNT         "/mnt"
#define MAGIC_OFF   1080u /* superblock (1024) + s_magic (56) */
#define EXT2_MAGIC0 0x53u
#define EXT2_MAGIC1 0xEFu
#define BIG_SIZE    (3u * 1024u * 1024u + 123u)
#define BIG_SEED    41u
#define POP_SIZE    (300u * 1024u)
#define POP_SEED    31u
#define CHUNK       (64u * 1024u)
#define MM_PAGES    3u
#define TMP_SIZE    (1024u * 1024u)
#define FILL_STEP   (256u * 1024u)
#define SPARSE_FAR  (5ull << 30) /* 5 GB: triple-indirect blocks with 1 KB and 4 KB blocks */
#define PIPED       "through a pipe into a mapped hole\n"
#define PIPED_LEN   34
#define PIPED_AT    1000u

static uint8_t buf[CHUNK];

static uint8_t pat(uint64_t i, unsigned seed)
{
    return (uint8_t)((i * seed + 7u) & 0xFFu); /* same as tools/ext2img.py pattern() */
}

bool ext2_disk_attached(void)
{
    uint8_t m[2] = { 0, 0 };
    int64_t fd = v_open("/dev/vda", FASTIX_O_RDONLY, 0);
    bool yes =
        fd >= 0 && v_pread(fd, m, 2, MAGIC_OFF) == 2 && m[0] == EXT2_MAGIC0 && m[1] == EXT2_MAGIC1;
    if (fd >= 0) {
        (void)v_close(fd);
    }
    return yes;
}

/* Writes `size` pattern bytes in odd-sized pieces. */
static bool write_pattern(const char *path, uint64_t size, unsigned seed)
{
    int64_t fd = v_open(path, FASTIX_O_CREAT | FASTIX_O_WRONLY | FASTIX_O_TRUNC, 0644);
    bool ok = fd >= 0;
    for (uint64_t off = 0, n = 0; ok && off < size; off += n) {
        n = size - off < CHUNK - 1000u ? size - off : CHUNK - 1000u - off % 7u;
        for (uint64_t i = 0; i < n; i++) {
            buf[i] = pat(off + i, seed);
        }
        ok = v_write(fd, buf, n) == (int64_t)n;
    }
    return ok && v_fsync(fd) == 0 && v_close(fd) == 0;
}

static bool check_pattern(const char *path, uint64_t size, unsigned seed)
{
    struct fastix_stat st;
    int64_t fd = v_open(path, FASTIX_O_RDONLY, 0);
    bool ok = fd >= 0 && v_fstat(fd, &st) == 0 && (uint64_t)st.st_size == size;
    for (uint64_t off = 0; ok && off < size; off += CHUNK) {
        uint64_t n = size - off < CHUNK ? size - off : CHUNK;
        ok = v_read(fd, buf, n) == (int64_t)n;
        for (uint64_t i = 0; ok && i < n; i++) {
            ok = buf[i] == pat(off + i, seed);
        }
    }
    if (fd >= 0) {
        ok &= v_close(fd) == 0;
    }
    return ok;
}

/* Creates `path` holding exactly `len` bytes of `s`. */
static bool put_exact(const char *path, const char *s, uint64_t len)
{
    int64_t fd = v_open(path, FASTIX_O_CREAT | FASTIX_O_WRONLY | FASTIX_O_TRUNC, 0644);
    bool ok = fd >= 0 && v_write(fd, s, len) == (int64_t)len;
    return fd >= 0 && v_close(fd) == 0 && ok;
}

static bool file_is(const char *path, const char *want, uint64_t len)
{
    char got[64];
    int64_t fd = v_open(path, FASTIX_O_RDONLY, 0);
    bool ok = fd >= 0 && len <= sizeof(got) && v_read(fd, got, sizeof(got)) == (int64_t)len &&
              memcmp(got, want, len) == 0;
    if (fd >= 0) {
        ok &= v_close(fd) == 0;
    }
    return ok;
}

static bool link_is(const char *path, const char *want)
{
    char got[128];
    uint64_t n = 0;
    while (want[n] != '\0') {
        n++;
    }
    return v_readlink(path, got, sizeof(got)) == (int64_t)n && memcmp(got, want, n) == 0;
}

/* ---- boot 1 ---- */

/* tools/ext2img.py POPULATE: "/data/" + 90 x "x" + "/../indirect.bin" (text only). */
static bool slow_link_ok(void)
{
    char want[128];
    memcpy(want, "/data/", 6);
    memset(want + 6, 'x', 90);
    memcpy(want + 96, "/../indirect.bin", 17);
    return link_is(MNT "/data/slow-link", want);
}

static void t_read_host_files(void)
{
    bool ok = file_is(MNT "/hello.txt", "hello from the host\n", 20) &&
              check_pattern(MNT "/data/indirect.bin", POP_SIZE, POP_SEED) &&
              link_is(MNT "/data/fast-link", "indirect.bin") &&
              check_pattern(MNT "/data/fast-link", POP_SIZE, POP_SEED) && slow_link_ok();
    vmtest_report("ext2_reads_host_made_image_files_and_symlinks", ok);
}

static bool write_sparse(void)
{
    int64_t fd = v_open(MNT "/w/sparse", FASTIX_O_CREAT | FASTIX_O_RDWR, 0644);
    bool ok = fd >= 0 && v_pwrite(fd, "head", 4, 0) == 4 &&
              v_pwrite(fd, "middle", 6, 70ull << 20) == 6 &&
              v_pwrite(fd, "far", 3, SPARSE_FAR) == 3 && v_fsync(fd) == 0;
    return fd >= 0 && v_close(fd) == 0 && ok;
}

/* MAP_SHARED writes into holes: vfsd allocates the blocks at the write fault. */
static bool write_mmap(void)
{
    int64_t fd = v_open(MNT "/w/mm", FASTIX_O_CREAT | FASTIX_O_RDWR | FASTIX_O_TRUNC, 0644);
    bool ok = fd >= 0 && v_ftruncate(fd, MM_PAGES * PAGE) == 0;
    int64_t m = ok ? fastix_sys6(FASTIX_SYS_mmap, 0, MM_PAGES * PAGE, RW, FASTIX_MAP_SHARED,
                                 (uint64_t)fd, 0)
                   : -1;
    ok &= m > 0;
    volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)m;
    for (uint64_t i = 0; ok && i < MM_PAGES * PAGE; i++) {
        p[i] = pat(i, 13u);
    }
    uint8_t b = 0, w = (uint8_t)(pat(PAGE + 5u, 13u) ^ 0xFFu);
    ok &= v_pread(fd, &b, 1, 2u * PAGE + 9u) == 1 && b == pat(2u * PAGE + 9u, 13u); /* map->read */
    ok &= v_pwrite(fd, &w, 1, PAGE + 5u) == 1 && p[PAGE + 5u] == w;                 /* write->map */
    if (ok) {
        p[PAGE + 5u] = pat(PAGE + 5u, 13u);
    }
    if (m > 0) {
        ok &= fastix_sys3(FASTIX_SYS_msync, (uint64_t)m, MM_PAGES * PAGE, FASTIX_MS_SYNC) == 0;
        ok &= fastix_sys2(FASTIX_SYS_munmap, (uint64_t)m, MM_PAGES * PAGE) == 0;
    }
    return fd >= 0 && v_close(fd) == 0 && ok;
}

/* procd writes pipe data straight into a MAP_SHARED hole of an ext2 file: it must page the
 * block in through vfsd as a write, so ext2 allocates it (checked on the host and in boot 2). */
static bool pipe_into_mapping(void)
{
    int32_t pfd[2] = { -1, -1 };
    int64_t fd = v_open(MNT "/w/piped", FASTIX_O_CREAT | FASTIX_O_RDWR | FASTIX_O_TRUNC, 0644);
    bool ok = fd >= 0 && v_ftruncate(fd, PAGE) == 0 &&
              fastix_sys2(FASTIX_SYS_pipe2, (uint64_t)(uintptr_t)pfd, 0) == 0;
    int64_t m =
        ok ? fastix_sys6(FASTIX_SYS_mmap, 0, PAGE, RW, FASTIX_MAP_SHARED, (uint64_t)fd, 0) : -1;
    ok &= m > 0 && v_write(pfd[1], PIPED, PIPED_LEN) == PIPED_LEN;
    ok &= ok && fastix_sys3(FASTIX_SYS_read, (uint64_t)pfd[0], (uint64_t)m + PIPED_AT, PIPED_LEN) ==
                    PIPED_LEN; /* straight to procd, like musl will */
    if (m > 0) {
        ok &= fastix_sys3(FASTIX_SYS_msync, (uint64_t)m, PAGE, FASTIX_MS_SYNC) == 0;
        ok &= fastix_sys2(FASTIX_SYS_munmap, (uint64_t)m, PAGE) == 0;
    }
    for (int i = 0; i < 2; i++) {
        ok &= pfd[i] >= 0 && v_close(pfd[i]) == 0;
    }
    return fd >= 0 && v_close(fd) == 0 && ok;
}

/* A child that exits without closing leaves its dirty pages for vfsd's exit cleanup. */
static bool child_exit_writes(void)
{
    int64_t pid = fastix_sys0(FASTIX_SYS_fork);
    if (pid == 0) {
        int64_t fd = v_open(MNT "/w/child", FASTIX_O_CREAT | FASTIX_O_WRONLY, 0644);
        bool ok = fd >= 0 && v_write(fd, "from the child\n", 15) == 15;
        vmtest_exit(ok ? 0 : 1); /* no close, no sync */
    }
    int st = -1;
    return pid > 0 && vmtest_wait4(pid, &st, 0) == pid && st == 0 &&
           file_is(MNT "/w/child", "from the child\n", 15);
}

/* An unlinked file stays usable while open; its blocks return at close (host check). */
static bool unlinked_open(void)
{
    int64_t fd = v_open(MNT "/w/tmp", FASTIX_O_CREAT | FASTIX_O_RDWR, 0644);
    bool ok = fd >= 0 && v_unlink(MNT "/w/tmp") == 0;
    memset(buf, 0x77, CHUNK);
    for (uint64_t off = 0; ok && off < TMP_SIZE; off += CHUNK) {
        ok = v_write(fd, buf, CHUNK) == (int64_t)CHUNK;
    }
    uint8_t b = 0;
    ok &= v_pread(fd, &b, 1, TMP_SIZE - 1u) == 1 && b == 0x77;
    ok &= v_open(MNT "/w/tmp", FASTIX_O_RDONLY, 0) == -FASTIX_ENOENT;
    return fd >= 0 && v_close(fd) == 0 && ok;
}

static void t_write_files(void)
{
    struct vfs_counts vb = v_counts();
    bool ok = v_mkdir(MNT "/w", 0755) == 0 && put_exact(MNT "/w/small", "boot one\n", 9);
    ok &= write_pattern(MNT "/w/big", BIG_SIZE, BIG_SEED) && write_sparse() && write_mmap();
    ok &= unlinked_open() && pipe_into_mapping() && child_exit_writes();
    ok &= v_mkdir(MNT "/w/d1", 0755) == 0 && v_mkdir(MNT "/w/d1/d2", 0700) == 0;
    ok &= v_rename(MNT "/w/d1/d2", MNT "/w/d3", 0) == 0;
    ok &= v_symlink("small", MNT "/w/fast") == 0;
    ok &= v_symlink("/mnt/w/./././././././././././././././././././././././././././././small",
                    MNT "/w/slow") == 0; /* 72 bytes: stored in a block, not the inode */
    ok &= v_link(MNT "/w/big", MNT "/w/big-link") == 0;
    ok &= v_same_counts(vb, v_counts());
    vmtest_report("ext2_writes_files_sparse_mmap_unlinked_dirs_links_zero_leak", ok);
}

/* Fills the disk: a short write, then ENOSPC; deleting gives the space back. */
static void t_enospc(void)
{
    int64_t fd = v_open(MNT "/fill", FASTIX_O_CREAT | FASTIX_O_WRONLY, 0644);
    bool ok = fd >= 0;
    int64_t n = 0;
    uint64_t total = 0;
    memset(buf, 0x3C, CHUNK);
    while (ok && (n = v_write(fd, buf, CHUNK)) == (int64_t)CHUNK) {
        total += CHUNK;
    }
    ok &= n == -FASTIX_ENOSPC || (n >= 0 && v_write(fd, buf, CHUNK) == -FASTIX_ENOSPC);
    ok &= total > FILL_STEP && v_mkdir(MNT "/nospace", 0755) == -FASTIX_ENOSPC;
    ok &= fd >= 0 && v_close(fd) == 0 && v_unlink(MNT "/fill") == 0;
    ok &= v_mkdir(MNT "/space-again", 0755) == 0 && v_rmdir(MNT "/space-again") == 0;
    vmtest_report("ext2_full_disk_enospc_then_space_returns", ok);
}

static void boot_one(void)
{
    t_read_host_files();
    t_write_files();
    t_enospc();
    bool ok = v_put_file(MNT "/fastix-phase1", "done\n", 0644) == 0 && v_sync() == 0;
    vmtest_report("ext2_sync", ok);
}

/* ---- boot 2 ---- */

static bool check_sparse(void)
{
    char b[8];
    struct fastix_stat st;
    int64_t fd = v_open(MNT "/w/sparse", FASTIX_O_RDONLY, 0);
    bool ok = fd >= 0 && v_fstat(fd, &st) == 0 && (uint64_t)st.st_size == SPARSE_FAR + 3u;
    ok &= v_pread(fd, b, 6, 0) == 6 && memcmp(b, "head\0\0", 6) == 0;
    ok &= v_pread(fd, b, 8, (70ull << 20) - 1u) == 8 && memcmp(b, "\0middle\0", 8) == 0;
    ok &= v_pread(fd, b, 8, SPARSE_FAR - 1u) == 4 && memcmp(b, "\0far", 4) == 0;
    return fd >= 0 && v_close(fd) == 0 && ok;
}

static bool check_piped(void)
{
    char b[PIPED_LEN + 2];
    int64_t fd = v_open(MNT "/w/piped", FASTIX_O_RDONLY, 0);
    bool ok = fd >= 0 && v_pread(fd, b, sizeof(b), PIPED_AT - 1u) == (int64_t)sizeof(b);
    ok &= b[0] == 0 && memcmp(b + 1, PIPED, PIPED_LEN) == 0 && b[PIPED_LEN + 1] == 0;
    return fd >= 0 && v_close(fd) == 0 && ok;
}

static void t_verify_boot_one(void)
{
    struct fastix_stat st;
    bool ok =
        file_is(MNT "/w/small", "boot one\n", 9) && check_pattern(MNT "/w/big", BIG_SIZE, BIG_SEED);
    ok &= check_pattern(MNT "/w/mm", MM_PAGES * PAGE, 13u) && check_sparse();
    ok &= file_is(MNT "/w/child", "from the child\n", 15) && check_piped();
    ok &= v_stat(MNT "/w/big", &st, 0) == 0 && st.st_nlink == 2;
    ok &= v_stat(MNT "/w/d3", &st, 0) == 0 && (st.st_mode & 0777u) == 0700u;
    ok &= v_stat(MNT "/w/d1", &st, 0) == 0 && st.st_nlink == 2;
    ok &= link_is(MNT "/w/fast", "small") && file_is(MNT "/w/slow", "boot one\n", 9);
    ok &= v_stat(MNT "/w/tmp", &st, 0) == -FASTIX_ENOENT;
    ok &= v_stat(MNT "/fill", &st, 0) == -FASTIX_ENOENT;
    vmtest_report("ext2_second_boot_sees_every_byte_and_name", ok);
}

static void t_change_more(void)
{
    int64_t fd = v_open(MNT "/w/small", FASTIX_O_WRONLY | FASTIX_O_APPEND, 0);
    bool ok = fd >= 0 && v_write(fd, "boot two\n", 9) == 9 && v_close(fd) == 0;
    ok &= v_unlink(MNT "/w/big") == 0 && v_unlink(MNT "/w/big-link") == 0;
    ok &= v_rmdir(MNT "/w/d3") == 0 && v_rmdir(MNT "/w/d1") == 0;
    ok &= v_chdir(MNT "/w") == 0;
    char cwd[32];
    ok &= v_getcwd(cwd, sizeof(cwd)) > 0 && str_same(cwd, "/mnt/w") && v_chdir("/") == 0;
    vmtest_report("ext2_second_boot_append_unlink_rmdir_getcwd", ok);
}

static void boot_two(void)
{
    t_verify_boot_one();
    t_change_more();
}

static void run_disk_suite(void)
{
    int64_t pid = fastix_sys0(FASTIX_SYS_fork);
    if (pid == 0) {
        int64_t cfd = v_open("/dev/console", FASTIX_O_RDWR, 0);
        if (cfd >= 0) {
            for (int32_t fd = 0; fd < 3; fd++) {
                if (cfd != fd) {
                    (void)v_dup3(cfd, fd, 0);
                }
            }
            if (cfd >= 3) {
                (void)v_close(cfd);
            }
        }
        const char *argv[] = { MNT "/fastix-run", NULL };
        const char *envp[] = { "PATH=/bin:/mnt/bin", "HOME=/tmp", "TMPDIR=/tmp", NULL };
        (void)fastix_sys3(FASTIX_SYS_execve, (uint64_t)(uintptr_t)argv[0],
                          (uint64_t)(uintptr_t)argv, (uint64_t)(uintptr_t)envp);
        vmtest_exit(127);
    }
    int status = -1;
    bool ok = pid > 0 && vmtest_wait4(pid, &status, 0) == pid && status == FASTIX_W_EXITED(0);
    vmtest_report("ext2_suite_run", ok);
}

void run_ext2_tests(void)
{
    bool ok = v_mkdir(MNT, 0755) == 0;
    struct vfs_counts vb = v_counts();
    ok &= v_mount_dev("/dev/vda", MNT, "ext2") == 0;
    vmtest_report("ext2_mount_dev_vda", ok);
    if (!ok) {
        return;
    }
    struct fastix_stat st;
    if (v_stat(MNT "/fastix-run", &st, 0) == 0) {
        kprint_str("vmtest: ext2 disk, running /mnt/fastix-run\n");
        run_disk_suite();
        ok = v_umount(MNT) == 0;
        vmtest_report("ext2_umount_clean_zero_leak", ok);
        return;
    }
    if (v_stat(MNT "/fastix-phase1", &st, 0) == 0) {
        kprint_str("vmtest: ext2 disk, second boot\n");
        boot_two();
    } else {
        kprint_str("vmtest: ext2 disk, first boot\n");
        boot_one();
    }
    ok = v_umount(MNT) == 0 && v_same_counts(vb, v_counts());
    vmtest_report("ext2_umount_clean_zero_leak", ok);
}
