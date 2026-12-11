/* vmtest.h - shared helpers for Fastix Phase 2+3 QEMU behavioral tests. */
#ifndef FASTIX_VMTEST_H
#define FASTIX_VMTEST_H

#include <stdbool.h>
#include <stdint.h>

#include <fastix/abi.h>
#include <fastix/config.h>
#include <fastix_sys/sys.h>

struct vm_test_stats {
    uint64_t v[6]; /* free bytes, slots, frames, pages, vmas|pts, procs */
};

void vmtest_report(const char *name, int ok);
struct vm_test_stats vmtest_get_stats(void);
int vmtest_same_stats(struct vm_test_stats a, struct vm_test_stats b);
int64_t vmtest_wait4(int64_t pid, int *status, uint64_t options);
_Noreturn void vmtest_exit(int code);

/* Phase 3 & 4B test suites */
void run_proc_tests(void);
void run_sig_tests(void);
void run_wait_tests(void);
void run_thread_tests(void);
void run_pipe_tests(void);
void run_dev_tests(void);
void run_vfs_tests(void);
void run_vfs_tests2(void);
void run_fs4d_tests(void);
void run_pcache_tests(void);
void run_libc_tests(void);

/* Phase 4F: an ext2 disk attached instead of the scratch disk runs only these. */
bool ext2_disk_attached(void);
void run_ext2_tests(void);

#endif /* FASTIX_VMTEST_H */
