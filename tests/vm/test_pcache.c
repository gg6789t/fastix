/*
 * test_pcache.c - Phase 4E behavioral QEMU tests: unified page cache, file-backed mmap
 * (MAP_SHARED/MAP_PRIVATE coherency, COW, fork, SIGBUS past EOF & after ftruncate shrink,
 * unlinked-but-mapped lifetime, mprotect/munmap split, msync/fsync/fdatasync/sync),
 * virtio_blk direct page-cache DMA verified against raw sector reads, procd reading and
 * writing file-backed buffers it must page in first (pipe, eventfd, wait4, past EOF), and
 * tmpfs files larger than the old 16 MB cache.
 */
#include <stdbool.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix/cspace.h>
#include <fastix/dev_proto.h>
#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/mman.h>
#include <fastix/signal_abi.h>
#include <fastix/vfs_proto.h>
#include <fastix_sys/sys.h>
#include <libos/mem.h>
#include <sel4/sel4.h>

#include "vfsutil.h"
#include "vmtest.h"

#define PAGE         FASTIX_PAGE_SIZE
#define RW           (FASTIX_PROT_READ | FASTIX_PROT_WRITE)
#define SECTOR_SIZE  FASTIX_BLK_SECTOR_SIZE
#define SECTOR_WORDS (SECTOR_SIZE / sizeof(uint64_t))

static int64_t sys_mmap_file(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, int64_t fd,
                             uint64_t off)
{
    return fastix_sys6(FASTIX_SYS_mmap, addr, len, prot, flags, (uint64_t)fd, off);
}

static int64_t sys_munmap(uint64_t addr, uint64_t len)
{
    return fastix_sys2(FASTIX_SYS_munmap, addr, len);
}

static int64_t sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot)
{
    return fastix_sys3(FASTIX_SYS_mprotect, addr, len, prot);
}

static int64_t sys_msync(uint64_t addr, uint64_t len, uint64_t flags)
{
    return fastix_sys3(FASTIX_SYS_msync, addr, len, flags);
}

static int child_touch_killed_by(uint64_t addr, int want_sig, int want_code)
{
    int64_t pid = fastix_sys0(FASTIX_SYS_fork);
    if (pid == 0) {
        volatile uint8_t b = *(volatile const uint8_t *)(uintptr_t)addr;
        (void)b;
        vmtest_exit(0);
    }
    int st = 0;
    if (pid < 0 || vmtest_wait4(pid, &st, 0) != pid) {
        return 0;
    }
    uint64_t args[1] = { (uint64_t)pid }, more[FASTIX_CALL_MORE] = { 0 };
    if (st != FASTIX_W_SIGNALED(want_sig) ||
        fastix_call(FASTIX_TEST_LAST_KILL, 1, args, more) != 0) {
        return 0;
    }
    return (int)more[0] == want_sig && (int)more[1] == want_code;
}

static int raw_blk_read_sector(uint64_t sector, uint8_t buf[SECTOR_SIZE])
{
    seL4_CPtr ep = (seL4_CPtr)fastix_cptr_l1(FASTIX_CAP_DRV_FIRST + FASTIX_DRV_BLK);
    seL4_SetMR(0, sector);
    seL4_MessageInfo_t r = seL4_Call(ep, seL4_MessageInfo_new(BLK_OP_READ, 0, 0, 1));
    int64_t rc = (int64_t)seL4_GetMR(0);
    if (rc != 0 || seL4_MessageInfo_get_length(r) < 1u + SECTOR_WORDS) {
        return rc != 0 ? (int)rc : -FASTIX_EIO;
    }
    for (size_t i = 0; i < SECTOR_WORDS; i++) {
        uint64_t w = seL4_GetMR((int)(1u + i));
        memcpy(buf + i * sizeof(uint64_t), &w, sizeof(uint64_t));
    }
    return 0;
}

/* ---- 1. MAP_SHARED <-> read/write coherency + unlink-while-mapped zero leak ---- */

static int run_shared_coherency(void)
{
    static uint8_t pat[10000], rd[10000];
    for (size_t i = 0; i < sizeof(pat); i++) {
        pat[i] = (uint8_t)((i * 37u + 19u) & 0xFFu);
    }
    int64_t fd = v_open("/tmp/pc_shared", FASTIX_O_CREAT | FASTIX_O_RDWR | FASTIX_O_TRUNC, 0644);
    int ok = fd >= 0 && v_write(fd, pat, sizeof(pat)) == (int64_t)sizeof(pat);

    int64_t m0 = sys_mmap_file(0, 3 * PAGE, RW, FASTIX_MAP_SHARED, fd, 0);
    int64_t m1 = sys_mmap_file(0, PAGE, RW, FASTIX_MAP_SHARED, fd, PAGE);
    ok &= m0 > 0 && m1 > 0;
    volatile uint8_t *p0 = (volatile uint8_t *)(uintptr_t)m0;
    volatile uint8_t *p1 = (volatile uint8_t *)(uintptr_t)m1;

    /* mmap sees write() data and zero-filled partial tail past EOF. */
    for (size_t i = 0; ok && i < sizeof(pat); i++) {
        ok &= (p0[i] == pat[i]);
    }
    for (size_t i = sizeof(pat); ok && i < 3 * PAGE; i++) {
        ok &= (p0[i] == 0);
    }
    ok &= (p1[0] == pat[PAGE] && p1[123] == pat[PAGE + 123]);

    /* pwrite() is immediately visible through both MAP_SHARED mappings. */
    uint8_t patch[8] = { 'F', 'A', 'S', 'T', 'I', 'X', '4', 'E' };
    ok &= v_pwrite(fd, patch, sizeof(patch), PAGE + 10) == 8;
    for (size_t i = 0; ok && i < sizeof(patch); i++) {
        ok &= (p0[PAGE + 10 + i] == patch[i] && p1[10 + i] == patch[i]);
    }

    /* MAP_SHARED writes are immediately visible to pread() and across msync(). */
    p0[0] = 0xAA;
    p1[500] = 0x55;
    ok &= v_pread(fd, rd, sizeof(rd), 0) == (int64_t)sizeof(rd);
    ok &= (rd[0] == 0xAA && rd[PAGE + 500] == 0x55);
    ok &= sys_msync((uint64_t)m0, 3 * PAGE, FASTIX_MS_SYNC) == 0;
    p0[0] = 0xBB; /* re-dirty after msync write-protect */
    ok &= v_pread(fd, rd, 1, 0) == 1 && rd[0] == 0xBB;

    /* Closing fd and unlinking file keeps mapping alive until munmap. */
    ok &= v_close(fd) == 0 && v_unlink("/tmp/pc_shared") == 0;
    p0[42] = 0xCC;
    ok &= (p0[42] == 0xCC && p1[500] == 0x55);
    ok &= sys_munmap((uint64_t)m0, 3 * PAGE) == 0 && sys_munmap((uint64_t)m1, PAGE) == 0;
    return ok;
}

static void t_shared_coherency(void)
{
    int ok = run_shared_coherency(); /* warm up file_map slab once */
    struct vm_test_stats pb = vmtest_get_stats();
    struct vfs_counts vb = v_counts();
    ok &= run_shared_coherency();
    ok &= v_same_counts(vb, v_counts()) && vmtest_same_stats(pb, vmtest_get_stats());
    vmtest_report("pcache_mmap_shared_rw_coherency_zero_leak", ok);
}

/* ---- 2. MAP_PRIVATE COW + fork inheritance ---- */

static void t_private_cow_and_fork(void)
{
    static uint8_t buf[2 * PAGE];
    memset(buf, 0x11, PAGE);
    memset(buf + PAGE, 0x22, PAGE);
    struct vm_test_stats pb = vmtest_get_stats();
    struct vfs_counts vb = v_counts();

    int64_t fd = v_open("/tmp/pc_priv", FASTIX_O_CREAT | FASTIX_O_RDWR | FASTIX_O_TRUNC, 0644);
    int ok = fd >= 0 && v_write(fd, buf, sizeof(buf)) == (int64_t)sizeof(buf);
    int64_t ms = sys_mmap_file(0, 2 * PAGE, RW, FASTIX_MAP_SHARED, fd, 0);
    int64_t mp = sys_mmap_file(0, 2 * PAGE, RW, FASTIX_MAP_PRIVATE, fd, 0);
    ok &= ms > 0 && mp > 0;

    volatile uint8_t *ps = (volatile uint8_t *)(uintptr_t)ms;
    volatile uint8_t *pp = (volatile uint8_t *)(uintptr_t)mp;
    /* Read-then-write COW on page 0; direct write-before-read COW on page 1. */
    ok &= (pp[0] == 0x11 && ps[0] == 0x11);
    pp[0] = 0x99;
    pp[PAGE] = 0x88;
    ok &= (pp[0] == 0x99 && pp[PAGE] == 0x88 && ps[0] == 0x11 && ps[PAGE] == 0x22);

    /* Fork: child MAP_SHARED write reaches parent & pread; MAP_PRIVATE stays isolated. */
    int64_t pid = fastix_sys0(FASTIX_SYS_fork);
    if (pid == 0) {
        if (ps[0] != 0x11 || pp[0] != 0x99 || pp[PAGE] != 0x88) {
            vmtest_exit(1);
        }
        ps[100] = 0x77;
        pp[10] = 0x66;
        vmtest_exit(0);
    }
    int st = -1;
    uint8_t check = 0;
    ok &= pid > 0 && vmtest_wait4(pid, &st, 0) == pid && st == FASTIX_W_EXITED(0);
    ok &= (ps[100] == 0x77 && pp[10] == 0x11);
    ok &= v_pread(fd, &check, 1, 100) == 1 && check == 0x77;
    ok &= v_pread(fd, &check, 1, 0) == 1 && check == 0x11;

    ok &= sys_munmap((uint64_t)ms, 2 * PAGE) == 0 && sys_munmap((uint64_t)mp, 2 * PAGE) == 0;
    ok &= v_close(fd) == 0 && v_unlink("/tmp/pc_priv") == 0;
    ok &= v_same_counts(vb, v_counts()) && vmtest_same_stats(pb, vmtest_get_stats());
    vmtest_report("pcache_mmap_private_cow_and_fork_zero_leak", ok);
}

/* ---- 3. SIGBUS past EOF, ftruncate extend/shrink, empty file ---- */

static void t_sigbus_and_truncate(void)
{
    struct vm_test_stats pb = vmtest_get_stats();
    struct vfs_counts vb = v_counts();

    int64_t fd = v_open("/tmp/pc_bus", FASTIX_O_CREAT | FASTIX_O_RDWR | FASTIX_O_TRUNC, 0644);
    int ok = fd >= 0;
    /* Empty file: touching byte 0 delivers SIGBUS. */
    int64_t m0 = sys_mmap_file(0, 3 * PAGE, RW, FASTIX_MAP_SHARED, fd, 0);
    ok &= m0 > 0 && child_touch_killed_by((uint64_t)m0, FASTIX_SIGBUS, FASTIX_BUS_ADRERR);

    /* Grow to 1 page -> page 0 OK, page 1 SIGBUS. */
    uint8_t one = 0x3A;
    ok &= v_pwrite(fd, &one, 1, 0) == 1;
    volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)m0;
    ok &= (p[0] == 0x3A) &&
          child_touch_killed_by((uint64_t)m0 + PAGE, FASTIX_SIGBUS, FASTIX_BUS_ADRERR);

    /* Extend to 3 pages -> sparse hole page 2 reads 0 and accepts write. */
    ok &= v_ftruncate(fd, 3 * PAGE) == 0;
    ok &= (p[2 * PAGE] == 0);
    p[2 * PAGE + 7] = 0x5E;
    uint8_t chk = 0;
    ok &= v_pread(fd, &chk, 1, 2 * PAGE + 7) == 1 && chk == 0x5E;

    /* Shrink back to 1 page -> page 2 immediately unmapped -> SIGBUS again. */
    ok &= v_ftruncate(fd, PAGE) == 0;
    ok &= child_touch_killed_by((uint64_t)m0 + 2 * PAGE, FASTIX_SIGBUS, FASTIX_BUS_ADRERR);
    ok &= (p[0] == 0x3A);

    ok &=
        sys_munmap((uint64_t)m0, 3 * PAGE) == 0 && v_close(fd) == 0 && v_unlink("/tmp/pc_bus") == 0;
    ok &= v_same_counts(vb, v_counts()) && vmtest_same_stats(pb, vmtest_get_stats());
    vmtest_report("pcache_mmap_sigbus_eof_and_truncate_zero_leak", ok);
}

/* ---- 4. virtio_blk direct page-cache DMA + fsync + mmap + msync + sync ---- */

static int check_dma_access_control(void)
{
    seL4_CPtr ep = (seL4_CPtr)fastix_cptr_l1(FASTIX_CAP_DRV_FIRST + FASTIX_DRV_BLK);
    /* Non-vfsd caller (no BLK_BADGE_DMA, no CanGrant) must get -EPERM on DMA ops. */
    seL4_SetMR(0, 0);
    seL4_SetMR(1, 1);
    seL4_SetMR(2, 0);
    (void)seL4_Call(ep, seL4_MessageInfo_new(BLK_OP_DMA_READ, 0, 0, 3));
    int ok = (int64_t)seL4_GetMR(0) == -FASTIX_EPERM;
    seL4_SetCap(0, fastix_procd_ep());
    seL4_SetMR(0, 0);
    seL4_SetMR(1, 1);
    seL4_SetMR(2, 0);
    (void)seL4_Call(ep, seL4_MessageInfo_new(BLK_OP_DMA_WRITE, 0, 1, 3));
    ok &= (int64_t)seL4_GetMR(0) == -FASTIX_EPERM;
    return ok;
}

static int check_vda_mmap_and_sync(int64_t fd, const uint8_t *wbuf)
{
    static uint8_t raw[SECTOR_SIZE];
    int64_t mv = sys_mmap_file(0, 2 * PAGE, RW, FASTIX_MAP_SHARED, fd, 2 * PAGE);
    if (mv <= 0) {
        return 0;
    }
    volatile uint8_t *pv = (volatile uint8_t *)(uintptr_t)mv;
    int ok = (pv[0] == wbuf[0] && pv[PAGE + 512] == wbuf[PAGE + 512]);
    pv[17] = 0xD1;
    pv[PAGE + 512 + 3] = 0xE2;
    ok &= sys_msync((uint64_t)mv, 2 * PAGE, FASTIX_MS_SYNC) == 0;
    ok &= raw_blk_read_sector(16, raw) == 0 && raw[17] == 0xD1;
    ok &= raw_blk_read_sector(25, raw) == 0 && raw[3] == 0xE2;
    /* Second write after msync proves WRPROTECT re-armed dirty tracking; flush via sync(). */
    pv[17] = 0xF3;
    ok &= v_sync() == 0 && raw_blk_read_sector(16, raw) == 0 && raw[17] == 0xF3;
    ok &= v_fdatasync(fd) == 0 && v_syncfs(fd) == 0;
    uint64_t more[FASTIX_CALL_MORE] = { 0 };
    ok &= fastix_vfs(FASTIX_VFS_TEST_PCACHE_STATS, 0, NULL, more) == 0 && more[1] == 0;
    ok &= sys_munmap((uint64_t)mv, 2 * PAGE) == 0;
    return ok;
}

static void t_virtio_blk_dma_and_sync(void)
{
    struct vfs_counts vb = v_counts();
    int64_t fd = v_open("/dev/vda", FASTIX_O_RDWR, 0);
    int ok = fd >= 0 && check_dma_access_control();

    /* Write 6 KB across pages 2..3 (sectors 16..27) through pcache, fsync, verify raw disk. */
    static uint8_t wbuf[6144], raw[SECTOR_SIZE];
    for (size_t i = 0; i < sizeof(wbuf); i++) {
        wbuf[i] = (uint8_t)((i * 29u + 0x41u) & 0xFFu);
    }
    ok &= v_pwrite(fd, wbuf, sizeof(wbuf), 2 * PAGE) == (int64_t)sizeof(wbuf) && v_fsync(fd) == 0;
    for (uint64_t s = 0; ok && s < sizeof(wbuf) / SECTOR_SIZE; s++) {
        ok &= raw_blk_read_sector(16 + s, raw) == 0 &&
              memcmp(raw, wbuf + s * SECTOR_SIZE, SECTOR_SIZE) == 0;
    }
    ok &= check_vda_mmap_and_sync(fd, wbuf);
    ok &= v_close(fd) == 0 && v_same_counts(vb, v_counts());
    vmtest_report("pcache_virtio_blk_dma_fsync_and_mmap", ok);
}

/* ---- 5. Errors, mprotect EACCES on O_RDONLY, munmap split ---- */

static void t_errors_and_split(void)
{
    static uint8_t data[3 * PAGE];
    memset(data, 0x42, sizeof(data));
    struct vm_test_stats pb = vmtest_get_stats();
    struct vfs_counts vb = v_counts();
    int32_t pfd[2] = { -1, -1 };
    int ok = fastix_sys2(FASTIX_SYS_pipe2, (uint64_t)(uintptr_t)pfd, 0) == 0;
    int64_t dfd = v_open("/tmp", FASTIX_O_RDONLY | FASTIX_O_DIRECTORY, 0);
    int64_t wfd = v_open("/tmp/pc_err", FASTIX_O_CREAT | FASTIX_O_WRONLY | FASTIX_O_TRUNC, 0644);
    ok &= dfd >= 0 && wfd >= 0 && v_write(wfd, data, sizeof(data)) == (int64_t)sizeof(data);

    /* Rejected mmap / msync / fsync inputs. */
    ok &= sys_mmap_file(0, PAGE, FASTIX_PROT_READ, FASTIX_MAP_SHARED, 999, 0) == -FASTIX_EBADF;
    ok &= sys_mmap_file(0, PAGE, FASTIX_PROT_READ, FASTIX_MAP_SHARED, dfd, 0) == -FASTIX_ENODEV;
    ok &= sys_mmap_file(0, PAGE, FASTIX_PROT_READ, FASTIX_MAP_SHARED, pfd[0], 0) == -FASTIX_ENODEV;
    ok &= sys_mmap_file(0, PAGE, FASTIX_PROT_READ, FASTIX_MAP_SHARED, wfd, 0) == -FASTIX_EACCES;
    ok &= v_fsync(999) == -FASTIX_EBADF && v_fsync(pfd[0]) == -FASTIX_EINVAL;

    int64_t rfd = v_open("/tmp/pc_err", FASTIX_O_RDONLY, 0);
    ok &= rfd >= 0;
    ok &= sys_mmap_file(0, PAGE, RW, FASTIX_MAP_SHARED, rfd, 0) == -FASTIX_EACCES;
    ok &= sys_mmap_file(0, PAGE, FASTIX_PROT_READ, FASTIX_MAP_SHARED, rfd, 123) == -FASTIX_EINVAL;

    int64_t m = sys_mmap_file(0, 3 * PAGE, FASTIX_PROT_READ, FASTIX_MAP_SHARED, rfd, 0);
    ok &= m > 0 && sys_mprotect((uint64_t)m, PAGE, RW) == -FASTIX_EACCES;
    ok &= sys_msync((uint64_t)m + 1, PAGE, FASTIX_MS_SYNC) == -FASTIX_EINVAL;
    ok &= sys_msync((uint64_t)m, PAGE, FASTIX_MS_ASYNC | FASTIX_MS_SYNC) == -FASTIX_EINVAL;

    /* Split 3-page file VMA by unmapping the middle page; outer pages stay intact. */
    volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)m;
    ok &= (p[0] == 0x42 && p[2 * PAGE] == 0x42);
    ok &= sys_munmap((uint64_t)m + PAGE, PAGE) == 0;
    ok &= sys_msync((uint64_t)m, 3 * PAGE, FASTIX_MS_SYNC) == -FASTIX_ENOMEM;
    ok &= child_touch_killed_by((uint64_t)m + PAGE, FASTIX_SIGSEGV, FASTIX_SEGV_MAPERR);
    ok &= (p[0] == 0x42 && p[2 * PAGE] == 0x42);

    ok &= sys_munmap((uint64_t)m, 3 * PAGE) == 0;
    ok &= v_close(rfd) == 0 && v_close(wfd) == 0 && v_close(dfd) == 0 && v_close(pfd[0]) == 0 &&
          v_close(pfd[1]) == 0 && v_unlink("/tmp/pc_err") == 0;
    ok &= v_same_counts(vb, v_counts()) && vmtest_same_stats(pb, vmtest_get_stats());
    vmtest_report("pcache_mmap_errors_mprotect_and_split_zero_leak", ok);
}

/* ---- 6. procd touching file-backed buffers: page in through vfsd, then the call repeats ---- */

/* Straight to procd: no user-side copy that would touch the buffer first. */
static int64_t procd_rw(uint64_t nr, int64_t fd, uint64_t buf, uint64_t len)
{
    return fastix_sys3(nr, (uint64_t)fd, buf, len);
}

/* Pages of /tmp/pc_pagein: 0 pipe read target, 1 pipe write source, 2 eventfd target,
 * 3 wait4 status; the file is 4 pages, so page 4 of the mapping is past end of file. */
static int pagein_pipe_and_efd(uint64_t m, int64_t fd, const int32_t fds[2])
{
    uint8_t got[8] = { 0 };
    int ok = v_write(fds[1], "pagein!", 7) == 7;
    ok &= procd_rw(FASTIX_SYS_read, fds[0], m, 7) == 7;
    ok &= v_pread(fd, got, 7, 0) == 7 && memcmp(got, "pagein!", 7) == 0;
    ok &= v_pwrite(fd, "fromfile", 8, PAGE) == 8;
    ok &= procd_rw(FASTIX_SYS_write, fds[1], m + PAGE, 8) == 8;
    ok &= v_read(fds[0], got, 8) == 8 && memcmp(got, "fromfile", 8) == 0;
    /* Past end of file: -EFAULT (no SIGBUS) and the data stays in the pipe. */
    ok &= v_write(fds[1], "keep", 4) == 4;
    ok &= procd_rw(FASTIX_SYS_read, fds[0], m + 4 * PAGE, 4) == -FASTIX_EFAULT;
    ok &= v_read(fds[0], got, 4) == 4 && memcmp(got, "keep", 4) == 0;
    int64_t efd = fastix_sys2(FASTIX_SYS_eventfd2, 5, 0);
    uint64_t val = 0;
    ok &= efd >= 0 && procd_rw(FASTIX_SYS_read, efd, m + 2 * PAGE, 8) == 8;
    ok &= v_pread(fd, &val, 8, 2 * PAGE) == 8 && val == 5;
    ok &= efd >= 0 && v_close(efd) == 0;
    return ok;
}

static int run_pagein_tmpfs(void)
{
    int32_t fds[2] = { -1, -1 };
    int64_t fd = v_open("/tmp/pc_pagein", FASTIX_O_CREAT | FASTIX_O_RDWR | FASTIX_O_TRUNC, 0644);
    int ok = fd >= 0 && v_ftruncate(fd, 4 * PAGE) == 0;
    int64_t m = sys_mmap_file(0, 5 * PAGE, RW, FASTIX_MAP_SHARED, fd, 0);
    ok &= m > 0 && fastix_sys2(FASTIX_SYS_pipe2, (uint64_t)(uintptr_t)fds, 0) == 0;
    ok &= ok && pagein_pipe_and_efd((uint64_t)m, fd, fds);
    int64_t pid = fastix_sys0(FASTIX_SYS_fork);
    if (pid == 0) {
        vmtest_exit(7);
    }
    int32_t st = 0;
    ok &= pid > 0 && fastix_sys3(FASTIX_SYS_wait4, (uint64_t)pid, (uint64_t)m + 3 * PAGE, 0) == pid;
    ok &= v_pread(fd, &st, 4, 3 * PAGE) == 4 && st == FASTIX_W_EXITED(7);
    ok &= v_close(fds[0]) == 0 && v_close(fds[1]) == 0;
    ok &= sys_munmap((uint64_t)m, 5 * PAGE) == 0;
    ok &= v_close(fd) == 0 && v_unlink("/tmp/pc_pagein") == 0;
    return ok;
}

/* A clean, read-only-mapped /dev/vda page written by procd (pipe read) must reach the disk. */
static int run_pagein_vda(void)
{
    static uint8_t raw[SECTOR_SIZE];
    int32_t fds[2] = { -1, -1 };
    int64_t fd = v_open("/dev/vda", FASTIX_O_RDWR, 0);
    int64_t mv = fd >= 0 ? sys_mmap_file(0, PAGE, RW, FASTIX_MAP_SHARED, fd, 8 * PAGE) : -1;
    int ok = mv > 0 && fastix_sys2(FASTIX_SYS_pipe2, (uint64_t)(uintptr_t)fds, 0) == 0;
    volatile const uint8_t *pv = (volatile const uint8_t *)(uintptr_t)mv;
    uint8_t first = ok ? pv[0] : 0; /* map the page clean and read-only */
    (void)first;
    ok &= ok && sys_msync((uint64_t)mv, PAGE, FASTIX_MS_SYNC) == 0;
    ok &= ok && v_write(fds[1], "ZZZZ", 4) == 4;
    ok &= ok && procd_rw(FASTIX_SYS_read, fds[0], (uint64_t)mv, 4) == 4;
    ok &= ok && sys_msync((uint64_t)mv, PAGE, FASTIX_MS_SYNC) == 0;
    ok &= ok && raw_blk_read_sector(64, raw) == 0 && memcmp(raw, "ZZZZ", 4) == 0;
    ok &= v_close(fds[0]) == 0 && v_close(fds[1]) == 0;
    ok &= sys_munmap((uint64_t)mv, PAGE) == 0 && v_close(fd) == 0;
    return ok;
}

static void t_procd_pagein(void)
{
    /* Warm-up reaches the measured peak: the vda page stays cached while tmpfs pages live. */
    int ok = run_pagein_vda() & run_pagein_tmpfs();
    struct vm_test_stats pb = vmtest_get_stats();
    struct vfs_counts vb = v_counts();
    ok &= run_pagein_tmpfs() & run_pagein_vda();
    ok &= v_same_counts(vb, v_counts()) && vmtest_same_stats(pb, vmtest_get_stats());
    vmtest_report("pcache_procd_pagein_pipe_efd_wait4_and_vda_msync_zero_leak", ok);
}

/* ---- 7. tmpfs larger than the old 16 MB page cache; disk I/O still gets frames ---- */

#define BIG_FILE_BYTES (20u << 20)

static void t_tmpfs_beyond_old_cache(void)
{
    static uint8_t chunk[FASTIX_IOWIN_STRIDE], raw[SECTOR_SIZE];
    struct vfs_counts vb = v_counts();
    int64_t fd = v_open("/tmp/pc_big", FASTIX_O_CREAT | FASTIX_O_RDWR | FASTIX_O_TRUNC, 0644);
    int ok = fd >= 0;
    uint64_t done = 0;
    while (ok && done < BIG_FILE_BYTES) {
        chunk[0] = (uint8_t)(done >> 16);
        int64_t n = v_write(fd, chunk, sizeof(chunk));
        ok &= n > 0;
        done += n > 0 ? (uint64_t)n : 0;
    }
    uint8_t b = 0;
    ok &= v_pread(fd, &b, 1, BIG_FILE_BYTES - sizeof(chunk)) == 1 &&
          b == (uint8_t)((BIG_FILE_BYTES - sizeof(chunk)) >> 16);
    int64_t vfd = v_open("/dev/vda", FASTIX_O_RDWR, 0);
    uint8_t mark[4] = { 'B', 'I', 'G', '!' };
    ok &= vfd >= 0 && v_pwrite(vfd, mark, 4, 12 * PAGE) == 4 && v_fsync(vfd) == 0;
    ok &= raw_blk_read_sector(96, raw) == 0 && memcmp(raw, mark, 4) == 0;
    ok &= vfd >= 0 && v_close(vfd) == 0;
    ok &= fd >= 0 && v_close(fd) == 0 && v_unlink("/tmp/pc_big") == 0;
    ok &= v_same_counts(vb, v_counts());
    vmtest_report("pcache_tmpfs_20mb_file_and_disk_io_still_work", ok);
}

void run_pcache_tests(void)
{
    t_shared_coherency();
    t_private_cow_and_fork();
    t_sigbus_and_truncate();
    t_virtio_blk_dma_and_sync();
    t_errors_and_split();
    t_procd_pagein();
    t_tmpfs_beyond_old_cache();
}
