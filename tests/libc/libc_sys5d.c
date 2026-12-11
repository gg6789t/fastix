/*
 * libc_sys5d.c - Phase 5D musl test: ioctl/isatty, uname/sethostname, getrandom,
 * getrlimit/setrlimit/prlimit, times/getrusage/clock/clock_getres, statfs/fstatfs/statvfs,
 * utimensat/futimens, fchown/fchownat, madvise/mremap (incl. COW, file MAP_SHARED, realloc),
 * sched_getaffinity/sched_setaffinity/sched_get_priority_{max,min}.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/times.h>
#include <sys/utsname.h>
#include <sys/wait.h>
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

static int any_nonzero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0) {
            return 1;
        }
    }
    return 0;
}

static void test_ioctl(void)
{
    int fd = open("/tmp/s5d_io", O_CREAT | O_RDWR | O_TRUNC, 0644);
    int p[2] = { -1, -1 };
    check(fd >= 0 && write(fd, "0123456789", 10) == 10 && pipe(p) == 0, "ioctl setup");
    if (fd < 0 || p[0] < 0) {
        return;
    }
    errno = 0;
    check(isatty(fd) == 0 && errno == ENOTTY, "isatty reg ENOTTY");
    errno = 0;
    check(isatty(p[0]) == 0 && errno == ENOTTY, "isatty pipe ENOTTY");
    errno = 0;
    check(isatty(-1) == 0 && errno == EBADF, "isatty -1 EBADF");
    check(ioctl(fd, FIOCLEX) == 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0, "FIOCLEX");
    check(ioctl(fd, FIONCLEX) == 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) == 0, "FIONCLEX");
    int one = 1, zero = 0, avail = -1;
    char ch = 0;
    check(ioctl(p[0], FIONBIO, &one) == 0 && (fcntl(p[0], F_GETFL) & O_NONBLOCK) != 0,
          "FIONBIO set");
    errno = 0;
    check(read(p[0], &ch, 1) == -1 && errno == EAGAIN, "FIONBIO pipe EAGAIN");
    check(ioctl(p[0], FIONBIO, &zero) == 0 && (fcntl(p[0], F_GETFL) & O_NONBLOCK) == 0,
          "FIONBIO clear");
    check(lseek(fd, 3, SEEK_SET) == 3 && ioctl(fd, FIONREAD, &avail) == 0 && avail == 7,
          "FIONREAD reg");
    errno = 0;
    check(ioctl(fd, 0x9999) == -1 && errno == ENOTTY, "ioctl unknown ENOTTY");
    close(fd);
    close(p[0]);
    close(p[1]);
    unlink("/tmp/s5d_io");
}

static void test_uname(void)
{
    struct utsname u;
    memset(&u, 0, sizeof(u));
    check(uname(&u) == 0 && strcmp(u.sysname, "Fastix") == 0 && strcmp(u.machine, "aarch64") == 0 &&
              u.release[0] != '\0' && u.version[0] != '\0',
          "uname fields");
    char orig_host[65];
    snprintf(orig_host, sizeof(orig_host), "%s", u.nodename);
    check(sethostname("fastix-box", 10) == 0 && uname(&u) == 0 &&
              strcmp(u.nodename, "fastix-box") == 0,
          "sethostname");
    check(sethostname(orig_host, strlen(orig_host)) == 0, "restore hostname");
    errno = 0;
    check(sethostname("x", 65) == -1 && errno == EINVAL, "sethostname len>64 EINVAL");
    check(setdomainname("lab", 3) == 0 && uname(&u) == 0 && strcmp(u.domainname, "lab") == 0 &&
              setdomainname("(none)", 6) == 0,
          "setdomainname");
}

static void test_getrandom(void)
{
    uint8_t a[32] = { 0 }, b[32] = { 0 };
    check(getrandom(a, sizeof(a), 0) == (ssize_t)sizeof(a) &&
              getrandom(b, sizeof(b), GRND_NONBLOCK) == (ssize_t)sizeof(b) &&
              any_nonzero(a, sizeof(a)) && any_nonzero(b, sizeof(b)) &&
              memcmp(a, b, sizeof(a)) != 0,
          "getrandom 32B");
    size_t big_sz = 100u * 1024u;
    uint8_t *big = malloc(big_sz);
    check(big != NULL, "getrandom malloc");
    if (big != NULL) {
        memset(big, 0, big_sz);
        ssize_t got = getrandom(big, big_sz, 0);
        check(got == (ssize_t)big_sz && any_nonzero(big, 32) &&
                  any_nonzero(big + big_sz - 32, 32) && memcmp(big, big + big_sz - 32, 32) != 0,
              "getrandom 100KB multi-window");
        free(big);
    }
    check(getrandom(a, 0, 0) == 0, "getrandom len 0");
    errno = 0;
    check(getrandom(a, 16, 0x80u) == -1 && errno == EINVAL, "getrandom bad flags EINVAL");
}

static void test_rlimit(void)
{
    struct rlimit rl = { 0, 0 }, old = { 0, 0 };
    check(getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur == 1024 && rl.rlim_max == 1024,
          "getrlimit NOFILE");
    check(getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur > 0 && rl.rlim_max >= rl.rlim_cur,
          "getrlimit STACK");
    struct rlimit low = { 512, 1024 }, orig_nofile = { 1024, 1024 };
    check(setrlimit(RLIMIT_NOFILE, &low) == 0 && getrlimit(RLIMIT_NOFILE, &rl) == 0 &&
              rl.rlim_cur == 512 && setrlimit(RLIMIT_NOFILE, &orig_nofile) == 0,
          "setrlimit lower+raise");
    struct rlimit bad = { 2048, 1024 };
    errno = 0;
    check(setrlimit(RLIMIT_NOFILE, &bad) == -1 && errno == EINVAL, "setrlimit cur>max EINVAL");
    errno = 0;
    check(getrlimit(99, &rl) == -1 && errno == EINVAL, "getrlimit bad res EINVAL");
    struct rlimit core_new = { 4096, 8192 };
    check(prlimit(0, RLIMIT_CORE, &core_new, &old) == 0, "prlimit CORE");
    pid_t pid = fork();
    if (pid == 0) {
        struct rlimit cl = { 0, 0 };
        int ok = getrlimit(RLIMIT_CORE, &cl) == 0 && cl.rlim_cur == 4096 && cl.rlim_max == 8192;
        _exit(ok ? 0 : 1);
    }
    int st = 0;
    check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "rlimit inherited across fork");
    check(prlimit(0, RLIMIT_CORE, &old, NULL) == 0, "prlimit restore");
    errno = 0;
    check(prlimit(999999, RLIMIT_NOFILE, NULL, &rl) == -1 && errno == ESRCH, "prlimit ESRCH");
}

static void test_time_rusage(void)
{
    struct timespec res = { 99, 0 }, c1 = { 0, 0 }, c2 = { 0, 0 };
    check(clock_getres(CLOCK_MONOTONIC, &res) == 0 && res.tv_sec == 0 && res.tv_nsec > 0 &&
              res.tv_nsec <= 1000000,
          "clock_getres MONOTONIC");
    check(clock_getres(CLOCK_REALTIME, NULL) == 0, "clock_getres NULL");
    errno = 0;
    check(clock_getres(99, &res) == -1 && errno == EINVAL, "clock_getres bad EINVAL");
    clock_t ck1 = clock();
    check(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c1) == 0 &&
              clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c2) == 0,
          "clock_gettime CPUTIME");
    struct timespec nap = { 0, 2000000 };
    nanosleep(&nap, NULL);
    clock_t ck2 = clock();
    check(ck1 != (clock_t)-1 && ck2 != (clock_t)-1 && ck2 >= ck1, "clock() advances");
    struct tms tm;
    check(times(&tm) != (clock_t)-1 && tm.tms_utime >= 0, "times()");
    struct rusage ru;
    check(getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss > 0, "getrusage SELF");
    check(getrusage(RUSAGE_THREAD, &ru) == 0, "getrusage THREAD");
    errno = 0;
    check(getrusage(99, &ru) == -1 && errno == EINVAL, "getrusage bad EINVAL");
    pid_t pid = fork();
    if (pid == 0) {
        volatile uint64_t s = 0;
        for (int i = 0; i < 10000; i++) {
            s += (uint64_t)i;
        }
        _exit(s == 0 ? 1 : 0);
    }
    int st = 0;
    check(pid > 0 && waitpid(pid, &st, 0) == pid && getrusage(RUSAGE_CHILDREN, &ru) == 0 &&
              ru.ru_maxrss > 0,
          "getrusage CHILDREN");
}

static void test_statfs(void)
{
    struct statfs sf;
    struct statvfs sv;
    check(statfs("/tmp", &sf) == 0 && sf.f_type == 0x01021994L && sf.f_bsize == 4096 &&
              sf.f_blocks > 0 && sf.f_bfree <= sf.f_blocks && sf.f_namelen == 255,
          "statfs /tmp");
    check(statvfs("/tmp", &sv) == 0 && sv.f_bsize == 4096 && sv.f_frsize == 4096 &&
              sv.f_blocks > 0 && sv.f_namemax == 255,
          "statvfs /tmp");
    check(statfs("/dev", &sf) == 0 && sf.f_type == 0x1373L, "statfs /dev");
    check(statfs("/proc", &sf) == 0 && sf.f_type == 0x9FA0L, "statfs /proc");
    int p[2] = { -1, -1 };
    check(pipe(p) == 0 && fstatfs(p[0], &sf) == 0 && sf.f_type == 0x50495045L, "fstatfs pipe");
    if (p[0] >= 0) {
        close(p[0]);
        close(p[1]);
    }
    errno = 0;
    check(fstatfs(-1, &sf) == -1 && errno == EBADF, "fstatfs -1 EBADF");
    errno = 0;
    check(statfs("/no/such/path", &sf) == -1 && errno == ENOENT, "statfs ENOENT");
}

static void test_utimensat_chown(void)
{
    const char *p = "/tmp/s5d_attr", *lnk = "/tmp/s5d_lnk";
    int fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0755);
    check(fd >= 0 && fchmod(fd, 04755) == 0 && symlink(p, lnk) == 0, "attr setup");
    if (fd < 0) {
        return;
    }
    struct timespec ts[2] = { { 1000000, 123456 }, { 2000000, 654321 } };
    struct stat st, lst;
    check(utimensat(AT_FDCWD, p, ts, 0) == 0 && stat(p, &st) == 0 && st.st_atim.tv_sec == 1000000 &&
              st.st_atim.tv_nsec == 123456 && st.st_mtim.tv_sec == 2000000 &&
              st.st_mtim.tv_nsec == 654321,
          "utimensat explicit");
    struct timespec ts2[2] = { { 0, UTIME_OMIT }, { 0, UTIME_NOW } };
    check(futimens(fd, ts2) == 0 && fstat(fd, &st) == 0 && st.st_atim.tv_sec == 1000000 &&
              st.st_mtim.tv_sec != 2000000,
          "futimens OMIT+NOW");
    struct timespec bad[2] = { { 0, 1000000000L }, { 0, 0 } };
    errno = 0;
    check(futimens(fd, bad) == -1 && errno == EINVAL, "futimens bad nsec EINVAL");
    struct timespec lts[2] = { { 3000000, 7 }, { 4000000, 9 } };
    check(utimensat(AT_FDCWD, lnk, lts, AT_SYMLINK_NOFOLLOW) == 0 && lstat(lnk, &lst) == 0 &&
              lst.st_mtim.tv_sec == 4000000 && stat(p, &st) == 0 && st.st_atim.tv_sec == 1000000,
          "utimensat NOFOLLOW");
    check(fchown(fd, 1234, 5678) == 0 && fstat(fd, &st) == 0 && st.st_uid == 1234 &&
              st.st_gid == 5678 && (st.st_mode & S_ISUID) == 0,
          "fchown + clear SUID");
    check(fchownat(AT_FDCWD, p, (uid_t)-1, 4321, 0) == 0 && stat(p, &st) == 0 &&
              st.st_uid == 1234 && st.st_gid == 4321,
          "fchownat -1 keeps uid");
    check(fchownat(fd, "", 0, 0, AT_EMPTY_PATH) == 0 && fstat(fd, &st) == 0 && st.st_uid == 0 &&
              st.st_gid == 0,
          "fchownat AT_EMPTY_PATH");
    check(fchownat(AT_FDCWD, lnk, 777, 888, AT_SYMLINK_NOFOLLOW) == 0 && lstat(lnk, &lst) == 0 &&
              lst.st_uid == 777 && stat(p, &st) == 0 && st.st_uid == 0,
          "fchownat NOFOLLOW");
    errno = 0;
    check(fchown(-1, 0, 0) == -1 && errno == EBADF, "fchown -1 EBADF");
    close(fd);
    unlink(lnk);
    unlink(p);
}

static void test_madvise(void)
{
    uint8_t *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *s = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED && s != MAP_FAILED, "madvise mmap");
    if (p == MAP_FAILED || s == MAP_FAILED) {
        return;
    }
    memset(p, 0xAA, 8192);
    memset(s, 0xBB, 4096);
    check(madvise(p, 4096, MADV_DONTNEED) == 0 && p[0] == 0 && p[4095] == 0 && p[4096] == 0xAA,
          "MADV_DONTNEED private zeroes page 0 only");
    check(madvise(s, 4096, MADV_DONTNEED) == 0 && s[0] == 0xBB, "MADV_DONTNEED shared preserves");
    errno = 0;
    check(madvise(s, 4096, MADV_FREE) == -1 && errno == EINVAL, "MADV_FREE shared EINVAL");
    errno = 0;
    check(madvise(p, 4096, 999) == -1 && errno == EINVAL, "madvise invalid EINVAL");
    munmap(p + 4096, 4096);
    errno = 0;
    check(madvise(p, 8192, MADV_WILLNEED) == -1 && errno == ENOMEM, "madvise gap ENOMEM");
    munmap(p, 4096);
    munmap(s, 4096);
}

static void test_mremap_anon(void)
{
    uint8_t *p = mmap(NULL, 12288, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "mremap mmap");
    if (p == MAP_FAILED) {
        return;
    }
    p[0] = 0x42;
    p[4095] = 0x24;
    uint8_t *q = mremap(p, 12288, 4096, 0);
    check(q == p && q[0] == 0x42 && q[4095] == 0x24, "mremap shrink");
    q = mremap(p, 4096, 8192, 0);
    check(q == p && q[0] == 0x42 && q[4096] == 0, "mremap grow in place");
    q[4096] = 0x77;
    /* Block the page right after q so MREMAP_MAYMOVE must relocate. */
    uint8_t *blk = mmap(q + 8192, 4096, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    check(blk == q + 8192, "mremap blocker");
    uint8_t *m = mremap(q, 8192, 12288, MREMAP_MAYMOVE);
    check(m != MAP_FAILED && m != q && m[0] == 0x42 && m[4095] == 0x24 && m[4096] == 0x77 &&
              m[8192] == 0,
          "mremap MAYMOVE relocates");
    uint8_t *dst = mmap(NULL, 12288, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    munmap(dst, 12288);
    uint8_t *f = mremap(m, 12288, 12288, MREMAP_MAYMOVE | MREMAP_FIXED, dst);
    check(f == dst && f[0] == 0x42 && f[4096] == 0x77, "mremap FIXED");
    uint8_t *d = mremap(f, 12288, 12288, MREMAP_MAYMOVE | MREMAP_DONTUNMAP);
    check(d != MAP_FAILED && d != f && d[0] == 0x42 && f[0] == 0, "mremap DONTUNMAP");
    munmap(f, 12288);
    munmap(d, 12288);
    munmap(blk, 4096);
}

static void test_mremap_cow_realloc(void)
{
    uint8_t *c = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(c != MAP_FAILED, "cow mremap mmap");
    if (c != MAP_FAILED) {
        c[0] = 0x55;
        pid_t pid = fork();
        if (pid == 0) {
            uint8_t *b = mmap(c + 4096, 4096, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            uint8_t *mv = mremap(c, 4096, 8192, MREMAP_MAYMOVE);
            int ok = b == c + 4096 && mv != MAP_FAILED && mv[0] == 0x55;
            if (ok) {
                mv[0] = 0xEE;
            }
            _exit(ok ? 0 : 1);
        }
        int st = 0;
        check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
                  c[0] == 0x55,
              "COW + mremap isolates parent");
        munmap(c, 4096);
    }
    uint8_t *buf = malloc(256u * 1024u);
    int rok = buf != NULL;
    if (rok) {
        memset(buf, 0x3C, 256u * 1024u);
        buf = realloc(buf, 512u * 1024u);
        rok = buf != NULL && buf[0] == 0x3C && buf[256u * 1024u - 1] == 0x3C;
        free(buf);
    }
    check(rok, "large realloc (mallocng mremap)");
}

static void test_mremap_file(void)
{
    int fd = open("/tmp/s5d_fmap", O_CREAT | O_RDWR | O_TRUNC, 0644);
    check(fd >= 0 && ftruncate(fd, 8192) == 0, "fmap setup");
    if (fd < 0) {
        return;
    }
    uint8_t *fm = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    uint8_t *blk = mmap(fm + 4096, 4096, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    fm[0] = 'A';
    uint8_t *fm2 = mremap(fm, 4096, 8192, MREMAP_MAYMOVE);
    int ok = fm2 != MAP_FAILED && fm2 != fm && fm2[0] == 'A';
    if (ok) {
        fm2[0] = 'B';
        fm2[4096] = 'C';
        ok &= msync(fm2, 8192, MS_SYNC) == 0;
        munmap(fm2, 8192);
    }
    munmap(blk, 4096);
    char b0 = 0, b1 = 0;
    ok &= pread(fd, &b0, 1, 0) == 1 && pread(fd, &b1, 1, 4096) == 1 && b0 == 'B' && b1 == 'C';
    check(ok, "file MAP_SHARED mremap + msync");
    close(fd);
    unlink("/tmp/s5d_fmap");
}

static void test_sched(void)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    check(sched_getaffinity(0, sizeof(set), &set) == 0 && CPU_ISSET(0, &set) &&
              CPU_COUNT(&set) == 1,
          "sched_getaffinity CPU 0");
    check(sched_setaffinity(0, sizeof(set), &set) == 0, "sched_setaffinity CPU 0");
    CPU_ZERO(&set);
    errno = 0;
    check(sched_setaffinity(0, sizeof(set), &set) == -1 && errno == EINVAL,
          "sched_setaffinity empty EINVAL");
    CPU_SET(1, &set);
    errno = 0;
    check(sched_setaffinity(0, sizeof(set), &set) == -1 && errno == EINVAL,
          "sched_setaffinity cpu1 EINVAL");
    errno = 0;
    check(sched_getaffinity(999999, sizeof(set), &set) == -1 && errno == ESRCH,
          "sched_getaffinity ESRCH");
    check(sched_get_priority_max(SCHED_OTHER) == 0 && sched_get_priority_min(SCHED_OTHER) == 0 &&
              sched_get_priority_max(SCHED_FIFO) == 99 && sched_get_priority_min(SCHED_FIFO) == 1 &&
              sched_get_priority_max(SCHED_RR) == 99 && sched_get_priority_min(SCHED_RR) == 1,
          "sched_get_priority_{max,min}");
    errno = 0;
    check(sched_get_priority_max(99) == -1 && errno == EINVAL, "sched_get_priority_max EINVAL");
}

int main(void)
{
    test_ioctl();
    test_uname();
    test_getrandom();
    test_rlimit();
    test_time_rusage();
    test_statfs();
    test_utimensat_chown();
    test_madvise();
    test_mremap_anon();
    test_mremap_cow_realloc();
    test_mremap_file();
    test_sched();
    printf("libc_sys5d: %d checks, %d failed\n", checks, failures);
    return failures;
}
