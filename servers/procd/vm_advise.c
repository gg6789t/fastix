/*
 * vm_advise.c - procd madvise(2) and mremap(2) implementations (split from vmspace.c).
 * Uses vm_internal.h primitives; every error path rolls back cleanly with zero leaks.
 */
#include <stdbool.h>
#include <stdint.h>

#include <fastix/errno.h>
#include <fastix/mman.h>
#include <libos/assert.h>
#include <libos/list.h>
#include <libos/rtree.h>

#include "vm_internal.h"
#include "vmspace.h"

/* Unmaps and frees every resident page in [start, end). */
static void drop_pages_range(struct vmspace *vs, uint64_t start, uint64_t end)
{
    struct rnode *n = rtree_next(&vs->pages, start);
    while (n != NULL && n->start < end) {
        struct rnode *next = rtree_next(&vs->pages, n->end);
        vm_page_remove(vs, LIST_ENTRY(n, struct page, node));
        n = next;
    }
}

static bool valid_madvise_op(int advice)
{
    return advice == FASTIX_MADV_NORMAL || advice == FASTIX_MADV_RANDOM ||
           advice == FASTIX_MADV_SEQUENTIAL || advice == FASTIX_MADV_WILLNEED ||
           advice == FASTIX_MADV_DONTNEED || advice == FASTIX_MADV_FREE;
}

int vms_madvise(struct vmspace *vs, uint64_t addr, uint64_t len, int advice)
{
    if ((addr & PAGE_MASK) != 0 || !valid_madvise_op(advice)) {
        return -FASTIX_EINVAL;
    }
    if (len == 0) {
        return 0;
    }
    uint64_t size = vm_page_round(len);
    if (size == 0 || !vm_user_range_ok(addr, size)) {
        return -FASTIX_ENOMEM;
    }
    uint64_t end = addr + size;
    bool has_gap = false;
    for (uint64_t at = addr; at < end;) {
        struct vma *v = vm_vma_at(vs, at);
        if (v == NULL) {
            has_gap = true;
            struct rnode *next = rtree_next(&vs->vmas, at);
            at = (next != NULL && next->start < end) ? next->start : end;
            continue;
        }
        uint64_t seg_end = v->node.end < end ? v->node.end : end;
        if (v->flags & VMA_SPECIAL) {
            return -FASTIX_EINVAL;
        }
        bool anon_priv = (v->flags & (VMA_SHARED | VMA_FILE)) == 0;
        if (advice == FASTIX_MADV_FREE && !anon_priv) {
            return -FASTIX_EINVAL;
        }
        if ((advice == FASTIX_MADV_DONTNEED || advice == FASTIX_MADV_FREE) && anon_priv) {
            drop_pages_range(vs, at, seg_end);
        }
        at = seg_end;
    }
    return has_gap ? -FASTIX_ENOMEM : 0;
}

/* Copies resident page mappings in [old_addr, old_addr + copy_size) to dst_addr (zero-copy). */
static int move_pages(struct vmspace *vs, const struct vma *v, uint64_t old_addr, uint64_t dst_addr,
                      uint64_t copy_size)
{
    bool shared = (v->flags & VMA_SHARED) != 0;
    bool is_file = (v->flags & VMA_FILE) != 0;
    uint64_t limit = old_addr + copy_size;
    for (struct rnode *n = rtree_next(&vs->pages, old_addr); n != NULL && n->start < limit;
         n = rtree_next(&vs->pages, n->end)) {
        struct page *pg = LIST_ENTRY(n, struct page, node);
        uint64_t new_va = dst_addr + (n->start - old_addr);
        int err = vm_page_add_ex(vs, new_va, pg->frame, v->prot, shared, is_file,
                                 shared && pg->file_dirty);
        if (err != 0) {
            return err;
        }
    }
    return 0;
}

static int create_moved_vma(struct vmspace *vs, const struct vma *v, uint64_t old_addr,
                            uint64_t dst_addr, uint64_t new_size)
{
    uint64_t delta = old_addr - v->node.start;
    if (v->flags & VMA_FILE) {
        return vm_vma_new_file(vs, dst_addr, dst_addr + new_size, v->prot, v->flags, v->fmap,
                               v->file_off + delta);
    }
    return vm_vma_new(vs, dst_addr, dst_addr + new_size, v->prot, v->flags, v->shm,
                      v->shm != NULL ? v->shm_off + delta : 0);
}

static int pick_mremap_dst(struct vmspace *vs, uint64_t old_addr, uint64_t old_size,
                           uint64_t new_size, uint32_t flags, uint64_t new_addr, uint64_t *dst_out)
{
    if (flags & FASTIX_MREMAP_FIXED) {
        if ((new_addr & PAGE_MASK) != 0 || !vm_user_range_ok(new_addr, new_size) ||
            vm_overlaps_special(vs, new_addr, new_addr + new_size)) {
            return -FASTIX_EINVAL;
        }
        /* Destination must not overlap the source mapping. */
        if (new_addr < old_addr + old_size && old_addr < new_addr + new_size) {
            return -FASTIX_EINVAL;
        }
        if (!vm_range_is_free(vs, new_addr, new_addr + new_size)) {
            int err = vms_munmap(vs, new_addr, new_size);
            if (err != 0) {
                return err;
            }
        }
        *dst_out = new_addr;
        return 0;
    }
    uint64_t dst = vm_find_free(vs, new_size);
    if (dst == 0) {
        return -FASTIX_ENOMEM;
    }
    *dst_out = dst;
    return 0;
}

static int mremap_move(struct vmspace *vs, struct vma *v, uint64_t old_addr, uint64_t old_size,
                       uint64_t new_size, uint32_t flags, uint64_t new_addr, uint64_t *out)
{
    if ((flags & FASTIX_MREMAP_DONTUNMAP) &&
        (new_size != old_size || (v->flags & (VMA_SHARED | VMA_FILE)) != 0)) {
        return -FASTIX_EINVAL;
    }
    uint64_t dst_addr = 0;
    int err = pick_mremap_dst(vs, old_addr, old_size, new_size, flags, new_addr, &dst_addr);
    if (err != 0) {
        return err;
    }
    /* Re-lookup v in case MREMAP_FIXED unmapped neighboring VMAs (old_addr did not overlap). */
    v = vm_vma_at(vs, old_addr);
    err = create_moved_vma(vs, v, old_addr, dst_addr, new_size);
    if (err == 0) {
        uint64_t copy_size = old_size < new_size ? old_size : new_size;
        err = move_pages(vs, v, old_addr, dst_addr, copy_size);
    }
    if (err != 0) {
        (void)vms_munmap(vs, dst_addr, new_size);
        return err;
    }
    if (flags & FASTIX_MREMAP_DONTUNMAP) {
        drop_pages_range(vs, old_addr, old_addr + old_size);
    } else {
        err = vms_munmap(vs, old_addr, old_size);
        if (err != 0) {
            (void)vms_munmap(vs, dst_addr, new_size);
            return err;
        }
    }
    *out = dst_addr;
    return 0;
}

int vms_mremap(struct vmspace *vs, uint64_t old_addr, uint64_t old_len, uint64_t new_len,
               uint32_t flags, uint64_t new_addr, uint64_t *out)
{
    uint32_t allowed = FASTIX_MREMAP_MAYMOVE | FASTIX_MREMAP_FIXED | FASTIX_MREMAP_DONTUNMAP;
    if ((old_addr & PAGE_MASK) != 0 || (flags & ~allowed) != 0 ||
        ((flags & (FASTIX_MREMAP_FIXED | FASTIX_MREMAP_DONTUNMAP)) &&
         !(flags & FASTIX_MREMAP_MAYMOVE))) {
        return -FASTIX_EINVAL;
    }
    uint64_t old_size = vm_page_round(old_len), new_size = vm_page_round(new_len);
    if (old_size == 0 || new_size == 0 || !vm_user_range_ok(old_addr, old_size)) {
        return -FASTIX_EINVAL;
    }
    struct vma *v = vm_vma_at(vs, old_addr);
    if (v == NULL || (v->flags & VMA_SPECIAL) || old_addr + old_size > v->node.end) {
        return -FASTIX_EFAULT;
    }
    if (!(flags & (FASTIX_MREMAP_FIXED | FASTIX_MREMAP_DONTUNMAP))) {
        if (new_size <= old_size) {
            if (new_size < old_size) {
                int err = vms_munmap(vs, old_addr + new_size, old_size - new_size);
                if (err != 0) {
                    return err;
                }
            }
            *out = old_addr;
            return 0;
        }
        uint64_t grow_end = old_addr + new_size;
        if (old_addr + old_size == v->node.end && vm_user_range_ok(old_addr, new_size) &&
            vm_range_is_free(vs, v->node.end, grow_end)) {
            rtree_remove(&vs->vmas, &v->node);
            v->node.end = grow_end;
            libos_assert(rtree_insert(&vs->vmas, &v->node) == 0);
            *out = old_addr;
            return 0;
        }
    }
    if (!(flags & FASTIX_MREMAP_MAYMOVE)) {
        return -FASTIX_ENOMEM;
    }
    return mremap_move(vs, v, old_addr, old_size, new_size, flags, new_addr, out);
}
