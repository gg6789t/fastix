/*
 * vm_internal.h - types and helpers shared by vmspace.c and vm_user.c only.
 * Not part of procd's public address-space API (vmspace.h).
 */
#ifndef PROCD_VM_INTERNAL_H
#define PROCD_VM_INTERNAL_H

#include <stdint.h>

#include <fastix/config.h>
#include <libos/compiler.h>
#include <libos/rtree.h>

#include "frame.h"
#include "vmspace.h"

#define PAGE_MASK ((uint64_t)FASTIX_PAGE_SIZE - 1)

/* One frame of a MAP_SHARED backing object. */
struct shm_slot {
    struct rnode node; /* [off, off + PAGE_SIZE) */
    struct frame *frame;
};

/* Backing object of MAP_SHARED anonymous memory, shared by every VMA mapping it. */
struct anon_shm {
    uint32_t refs;
    struct rtree frames; /* offset -> struct shm_slot */
};

/* VMA or page containing `addr`, or NULL. */
struct vma *vm_vma_at(const struct vmspace *vs, uint64_t addr);
struct page *vm_page_at(const struct vmspace *vs, uint64_t addr);

/* Adds a fresh (or shared-object) page for `page_addr` inside VMA `v`. Returns 0 or -errno. */
LIBOS_MUST_CHECK int vm_add_vma_page(struct vmspace *vs, const struct vma *v, uint64_t page_addr);

/* Gives `pg` a private copy of its shared frame. Returns 0 or -errno. */
LIBOS_MUST_CHECK int vm_cow_copy(struct vmspace *vs, struct page *pg, uint32_t prot);

/* Internal page & VMA primitives shared with vm_user.c (file-backed mmap & special mappings). */
LIBOS_MUST_CHECK int vm_page_add_ex(struct vmspace *vs, uint64_t addr, struct frame *f,
                                    uint32_t prot, bool shared, bool is_file, bool file_dirty);
void vm_page_remove(struct vmspace *vs, struct page *pg);
LIBOS_MUST_CHECK int vm_page_apply(struct vmspace *vs, struct page *pg, uint32_t prot, bool shared,
                                   bool is_file, bool *changed);
LIBOS_MUST_CHECK int vm_vma_new(struct vmspace *vs, uint64_t start, uint64_t end, uint32_t prot,
                                uint32_t flags, struct anon_shm *shm, uint64_t shm_off);
LIBOS_MUST_CHECK int vm_vma_new_file(struct vmspace *vs, uint64_t start, uint64_t end,
                                     uint32_t prot, uint32_t flags, struct file_map *fmap,
                                     uint64_t file_off);
uint64_t vm_page_round(uint64_t len);
bool vm_user_range_ok(uint64_t addr, uint64_t size);
bool vm_overlaps_special(const struct vmspace *vs, uint64_t start, uint64_t end);
bool vm_range_is_free(const struct vmspace *vs, uint64_t start, uint64_t end);
uint64_t vm_find_free(const struct vmspace *vs, uint64_t size);
bool vm_access_allowed(uint32_t prot, enum vm_access access);

#endif /* PROCD_VM_INTERNAL_H */
