/*
 * vmspace.h - a process address space: memory areas (VMAs), the pages
 * mapped in them, and the page tables holding those mappings.
 *
 * Copy-on-write needs no special flag: a private page is mapped writable only
 * when its VMA allows writing AND no other address space shares its frame
 * (frame->refs == 1). A VMA_SHARED page stays writable even when shared.
 * Address spaces are reference-counted so vfork() can share one safely.
 */
#ifndef PROCD_VMSPACE_H
#define PROCD_VMSPACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <libos/compiler.h>
#include <libos/list.h>
#include <libos/rtree.h>

#include "frame.h"
#include "kobj.h"

#define VMA_SPECIAL  0x1u  /* set up by procd (VDSO, info page, IPC buffer): fork skips it */
#define VMA_HEAP     0x2u  /* part of the brk heap */
#define VMA_SHARED   0x4u  /* MAP_SHARED: stays shared and writable across fork */
#define VMA_FILE     0x8u  /* file-backed mapping (fmap != NULL) */
#define VMA_MAYWRITE 0x10u /* MAP_SHARED file opened O_RDWR: mprotect(PROT_WRITE) allowed */

#define VM_FAULT_OK        0
#define VM_FAULT_SIGNAL    1
#define VM_FAULT_NEED_FILE 2 /* file-backed fault: caller must ask vfsd asynchronously */

struct anon_shm;
struct file_map;
struct vmspace;

struct vma {
    struct rnode node;          /* [start, end), page aligned */
    struct vmspace *vs;         /* owning address space */
    uint32_t prot;              /* FASTIX_PROT_* */
    uint32_t flags;             /* VMA_* */
    struct anon_shm *shm;       /* backing object when anonymous VMA_SHARED, else NULL */
    uint64_t shm_off;           /* byte offset into shm at node.start */
    struct file_map *fmap;      /* backing file object when VMA_FILE, else NULL */
    uint64_t file_off;          /* byte offset into file at node.start */
    struct list_node fmap_link; /* linked in fmap->vmas while VMA_FILE */
};

struct page {
    struct rnode node; /* one page */
    struct frame *frame;
    seL4_CPtr cap; /* this address space's copy of the frame cap */
    bool mapped;   /* hardware mapping state, so changes are only made when needed */
    bool writable;
    bool exec;
    bool file_dirty; /* VMA_FILE | VMA_SHARED: vfsd notified of write; may map writable */
};

struct vmspace {
    uint32_t refs;    /* processes sharing this address space (normal = 1, vfork = 2) */
    struct kobj root; /* the seL4 VSpace object */
    struct rtree vmas;
    struct rtree pages;
    struct list_node pts; /* page tables (struct pt_rec) */
    uint64_t brk_start;   /* first byte of the brk heap */
    uint64_t brk_end;     /* current program break */
    uint64_t pagein_addr; /* last user address that returned -FASTIX_EPAGEIN */
    bool pagein_write;    /* that access was a write */
    bool pagein_set;      /* pagein_addr is valid (cleared by vms_take_pagein) */
};

enum vm_access { VM_READ, VM_WRITE, VM_EXEC };

struct vm_stats {
    uint64_t vmas;  /* VMAs alive in all address spaces */
    uint64_t pages; /* page records alive */
    uint64_t pts;   /* page tables owned by address spaces */
};

void vms_module_init(void);

/* Allocates and initializes a new address space with refs = 1. Returns 0 or -errno. */
LIBOS_MUST_CHECK int vms_create(struct vmspace **out);
void vms_get(struct vmspace *vs);
void vms_put(struct vmspace *vs); /* destroys and frees vs when refs reaches 0 */

/* mmap for anonymous private or shared memory. Returns 0 and address in *out, or -errno. */
LIBOS_MUST_CHECK int vms_mmap(struct vmspace *vs, uint64_t addr, uint64_t len, uint32_t prot,
                              uint32_t flags, uint64_t *out);
LIBOS_MUST_CHECK int vms_munmap(struct vmspace *vs, uint64_t addr, uint64_t len);
LIBOS_MUST_CHECK int vms_mprotect(struct vmspace *vs, uint64_t addr, uint64_t len, uint32_t prot);
LIBOS_MUST_CHECK int vms_madvise(struct vmspace *vs, uint64_t addr, uint64_t len, int advice);
LIBOS_MUST_CHECK int vms_mremap(struct vmspace *vs, uint64_t old_addr, uint64_t old_len,
                                uint64_t new_len, uint32_t flags, uint64_t new_addr, uint64_t *out);

/* brk: enforces data_limit on growth; *out is the (possibly unchanged) break. */
void vms_brk(struct vmspace *vs, uint64_t addr, uint64_t data_limit, uint64_t *out);

/*
 * Handles a page fault. Returns 0 if the access can now proceed, or 1 with the
 * signal to deliver in *sig and *code (SIGSEGV MAPERR/ACCERR, SIGBUS when out of memory).
 */
int vms_fault(struct vmspace *vs, uint64_t addr, enum vm_access access, int *sig, int *code);

/* Copies every non-special VMA of `src` into `dst` (COW for private, shared for VMA_SHARED). */
LIBOS_MUST_CHECK int vms_clone(struct vmspace *dst, struct vmspace *src);

/* procd writes into process memory ignoring protection (used by ELF loader). */
LIBOS_MUST_CHECK int vms_write(struct vmspace *vs, uint64_t addr, const void *src, size_t len);

/* Writes into user memory checking VMA write permission (-EFAULT if not writable, or -EPAGEIN). */
LIBOS_MUST_CHECK int vms_write_user(struct vmspace *vs, uint64_t addr, const void *src, size_t len);

/* Reads from user memory checking VMA read permission (-EFAULT if not readable, or -EPAGEIN). */
LIBOS_MUST_CHECK int vms_read(struct vmspace *vs, uint64_t addr, void *dst, size_t len);

/*
 * procd may touch a file-backed user page only when it is present and, for a write to a
 * MAP_SHARED page, already marked changed in vfsd. Otherwise the vms_* user-memory calls
 * return -FASTIX_EPAGEIN and remember the address; the syscall layer then loads the page
 * through vfsd and the caller repeats the call. Call vms_user_check before a side effect
 * that cannot be repeated (consuming pipe data, reaping a child).
 * Returns 0, -FASTIX_EFAULT or -FASTIX_EPAGEIN.
 */
LIBOS_MUST_CHECK int vms_user_check(struct vmspace *vs, uint64_t addr, size_t len, bool write);

/* Takes the address remembered by the last -FASTIX_EPAGEIN. Returns false if there is none. */
bool vms_take_pagein(struct vmspace *vs, uint64_t *addr, bool *write);

/* Reads a NUL-terminated string up to max_len bytes (including NUL). Returns 0 or -EFAULT/-ENAMETOOLONG. */
LIBOS_MUST_CHECK int vms_read_str(struct vmspace *vs, uint64_t addr, char *dst, size_t max_len);

/* Resolves `addr` to its backing physical frame (demand-allocating if valid). Returns 0 or -EFAULT/-ENOMEM. */
LIBOS_MUST_CHECK int vms_get_frame(struct vmspace *vs, uint64_t addr, bool for_write,
                                   struct frame **out, bool *is_shared);

/* Maps frame `f` as a one-page special VMA at `addr` (takes its own reference). */
LIBOS_MUST_CHECK int vms_add_special(struct vmspace *vs, uint64_t addr, struct frame *f,
                                     uint32_t prot);

/* Maps `len` bytes of `shm` (from offset 0) at `addr` as a special shared VMA; pages are
 * created on first touch (I/O windows). Takes its own reference on `shm`. */
LIBOS_MUST_CHECK int vms_add_special_shm(struct vmspace *vs, uint64_t addr, uint64_t len,
                                         uint32_t prot, struct anon_shm *shm);

/* Reserves a special VMA range without mapping pages (used for vfsd's page-cache window). */
LIBOS_MUST_CHECK int vms_reserve_special(struct vmspace *vs, uint64_t addr, uint64_t len,
                                         uint32_t prot);

/* Maps/unmaps one page inside a reserved special VMA, and queries its mapped cap. */
LIBOS_MUST_CHECK int vms_map_special_page(struct vmspace *vs, uint64_t addr, struct frame *f,
                                          uint32_t prot);
void vms_unmap_special_page(struct vmspace *vs, uint64_t addr);
seL4_CPtr vms_special_page_cap(const struct vmspace *vs, uint64_t addr);

/* File-backed mmap / fault / msync / reverse-unmap helpers (fmap.c / vm_user.c). */
int vms_check_mmap_file_args(const struct vmspace *vs, uint64_t addr, uint64_t len, uint32_t prot,
                             uint32_t flags, uint64_t offset);
LIBOS_MUST_CHECK int vms_mmap_file_finish(struct vmspace *vs, uint64_t addr, uint64_t len,
                                          uint32_t prot, uint32_t flags, struct file_map *fmap,
                                          uint64_t file_off, bool may_write, uint64_t *out);
int vms_fault_file_info(const struct vmspace *vs, uint64_t addr, uint64_t *vnode_id,
                        uint64_t *page_idx, bool *is_shared);
LIBOS_MUST_CHECK int vms_fault_file_finish(struct vmspace *vs, uint64_t addr, enum vm_access access,
                                           struct frame *f);
void vms_unmap_file_range(struct vma *v, uint64_t from_file_page, const struct frame *only_frame);
void vms_wrprotect_file_page(struct vma *v, uint64_t file_page);
int vms_msync_check(const struct vmspace *vs, uint64_t addr, uint64_t len, uint32_t flags,
                    uint64_t *end_out);

/* Removes special VMAs (and their pages) in [addr, addr + len). */
void vms_remove_special(struct vmspace *vs, uint64_t addr, uint64_t len);

/* Anonymous shared-memory objects (MAP_SHARED backing, I/O windows). New objects hold 1 ref. */
LIBOS_MUST_CHECK int vms_shm_new(struct anon_shm **out);
void vms_shm_get(struct anon_shm *s);
void vms_shm_put(struct anon_shm *s); /* frees the object and its frames at 0 refs */

struct vm_stats vms_stats(void);

#endif /* PROCD_VMSPACE_H */
