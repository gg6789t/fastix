/* vm_user.c - procd reading and writing user memory (split from vmspace.c). */
#include <arch/vm.h>
#include <fastix/config.h>
#include <fastix/errno.h>
#include <fastix/mman.h>
#include <fastix/signal_abi.h>
#include <fastix/vspace.h>
#include <libos/assert.h>
#include <libos/mem.h>
#include <libos/slab.h>
#include "cspace.h"
#include "fmap.h"
#include "heap.h"
#include "vm_internal.h"
#include "vmspace.h"

/* ---- file-backed pages that need vfsd first (FASTIX_EPAGEIN) ---- */

static int need_pagein(struct vmspace *vs, uint64_t addr, bool write)
{
    vs->pagein_addr = addr & ~PAGE_MASK;
    vs->pagein_write = write;
    vs->pagein_set = true;
    return -FASTIX_EPAGEIN;
}

/* 0 if procd may access `addr` in VMA `v` now: not a file page, or present and (for a write to
 * MAP_SHARED) already dirty in vfsd so the change cannot be lost. Else -FASTIX_EPAGEIN. */
static int file_page_ready(struct vmspace *vs, const struct vma *v, uint64_t addr, bool write)
{
    if (!(v->flags & VMA_FILE)) {
        return 0;
    }
    const struct page *pg = vm_page_at(vs, addr & ~PAGE_MASK);
    bool shared = (v->flags & VMA_SHARED) != 0;
    if (pg != NULL && !(write && shared && !pg->file_dirty)) {
        return 0;
    }
    return need_pagein(vs, addr, write);
}

static int check_range(struct vmspace *vs, uint64_t addr, size_t len, bool write, bool check_prot)
{
    if (len > UINT64_MAX - addr) {
        return -FASTIX_EFAULT;
    }
    uint64_t end = addr + len;
    for (uint64_t at = addr; at < end; at = (at & ~PAGE_MASK) + FASTIX_PAGE_SIZE) {
        const struct vma *v = vm_vma_at(vs, at);
        if (v == NULL || (check_prot && write && !(v->prot & FASTIX_PROT_WRITE)) ||
            (!write && v->prot == FASTIX_PROT_NONE)) {
            return -FASTIX_EFAULT;
        }
        int err = file_page_ready(vs, v, at, write);
        if (err != 0) {
            return err;
        }
    }
    return 0;
}

int vms_user_check(struct vmspace *vs, uint64_t addr, size_t len, bool write)
{
    return check_range(vs, addr, len, write, true);
}

bool vms_take_pagein(struct vmspace *vs, uint64_t *addr, bool *write)
{
    if (!vs->pagein_set) {
        return false;
    }
    vs->pagein_set = false;
    *addr = vs->pagein_addr;
    *write = vs->pagein_write;
    return true;
}

/* ---- copying to and from user memory ---- */

static int write_internal(struct vmspace *vs, uint64_t addr, const void *src, size_t len,
                          bool check_prot)
{
    const uint8_t *from = src;
    int cerr = check_range(vs, addr, len, true, check_prot); /* nothing written if it fails */
    if (cerr != 0) {
        return cerr;
    }

    while (len > 0) {
        const struct vma *v = vm_vma_at(vs, addr);
        if (v == NULL) {
            return -FASTIX_EFAULT;
        }
        if (check_prot && !(v->prot & FASTIX_PROT_WRITE)) {
            return -FASTIX_EFAULT;
        }
        bool shared = (v->flags & VMA_SHARED) != 0;
        uint64_t page = addr & ~PAGE_MASK, off = addr & PAGE_MASK;
        size_t chunk = FASTIX_PAGE_SIZE - off < len ? (size_t)(FASTIX_PAGE_SIZE - off) : len;
        struct page *pg = vm_page_at(vs, page);
        int err = 0;
        if (pg == NULL) {
            err = vm_add_vma_page(vs, v, page); /* anonymous: check_range vetted file pages */
        } else if (!shared && pg->frame->refs > 1) {
            err = vm_cow_copy(vs, pg, v->prot);
        }
        if (err == 0) {
            pg = vm_page_at(vs, page);
            err = frame_write(pg->frame, off, from, chunk, (v->prot & FASTIX_PROT_EXEC) != 0);
        }
        if (err != 0) {
            return err;
        }
        addr += chunk;
        from += chunk;
        len -= chunk;
    }
    return 0;
}

int vms_write(struct vmspace *vs, uint64_t addr, const void *src, size_t len)
{
    return write_internal(vs, addr, src, len, false);
}

int vms_write_user(struct vmspace *vs, uint64_t addr, const void *src, size_t len)
{
    return write_internal(vs, addr, src, len, true);
}

int vms_read(struct vmspace *vs, uint64_t addr, void *dst, size_t len)
{
    uint8_t *to = dst;

    while (len > 0) {
        const struct vma *v = vm_vma_at(vs, addr);
        if (v == NULL || v->prot == FASTIX_PROT_NONE) {
            return -FASTIX_EFAULT;
        }
        uint64_t page = addr & ~PAGE_MASK, off = addr & PAGE_MASK;
        size_t chunk = FASTIX_PAGE_SIZE - off < len ? (size_t)(FASTIX_PAGE_SIZE - off) : len;
        struct page *pg = vm_page_at(vs, page);
        if (pg == NULL) {
            if (v->flags & VMA_FILE) {
                return need_pagein(vs, addr, false);
            }
            /* Unfaulted private anonymous page reads as zero without allocating a frame. */
            if ((v->flags & VMA_SHARED) && v->shm != NULL) {
                struct rnode *sn = rtree_find(&v->shm->frames, v->shm_off + (page - v->node.start));
                if (sn != NULL) {
                    int err =
                        frame_read(LIST_ENTRY(sn, struct shm_slot, node)->frame, off, to, chunk);
                    if (err != 0) {
                        return err;
                    }
                } else {
                    memset(to, 0, chunk);
                }
            } else {
                memset(to, 0, chunk);
            }
        } else {
            int err = frame_read(pg->frame, off, to, chunk);
            if (err != 0) {
                return err;
            }
        }
        addr += chunk;
        to += chunk;
        len -= chunk;
    }
    return 0;
}

int vms_read_str(struct vmspace *vs, uint64_t addr, char *dst, size_t max_len)
{
    if (max_len == 0) {
        return -FASTIX_EINVAL;
    }
    size_t pos = 0;
    while (pos < max_len) {
        uint64_t off = addr & PAGE_MASK;
        size_t chunk = FASTIX_PAGE_SIZE - off;
        if (chunk > max_len - pos) {
            chunk = max_len - pos;
        }
        int err = vms_read(vs, addr, dst + pos, chunk);
        if (err != 0) {
            return err;
        }
        for (size_t i = 0; i < chunk; i++) {
            if (dst[pos + i] == '\0') {
                return 0;
            }
        }
        pos += chunk;
        addr += chunk;
    }
    return -FASTIX_ENAMETOOLONG;
}

int vms_get_frame(struct vmspace *vs, uint64_t addr, bool for_write, struct frame **out,
                  bool *is_shared)
{
    const struct vma *v = vm_vma_at(vs, addr);
    if (v == NULL || v->prot == FASTIX_PROT_NONE) {
        return -FASTIX_EFAULT;
    }
    if (for_write && !(v->prot & FASTIX_PROT_WRITE)) {
        return -FASTIX_EFAULT;
    }
    int err = file_page_ready(vs, v, addr, for_write);
    if (err != 0) {
        return err;
    }
    bool shared = (v->flags & VMA_SHARED) != 0;
    uint64_t page = addr & ~PAGE_MASK;
    struct page *pg = vm_page_at(vs, page);
    if (pg == NULL) {
        err = vm_add_vma_page(vs, v, page);
    } else if (for_write && !shared && pg->frame->refs > 1) {
        err = vm_cow_copy(vs, pg, v->prot);
    }
    if (err != 0) {
        return err;
    }
    pg = vm_page_at(vs, page);
    *out = pg->frame;
    if (is_shared != NULL) {
        *is_shared = shared;
    }
    return 0;
}

/* ---- special single-page mapping inside a reserved special VMA ---- */

int vms_map_special_page(struct vmspace *vs, uint64_t addr, struct frame *f, uint32_t prot)
{
    return vm_page_add_ex(vs, addr, f, prot, true, false, false);
}

void vms_unmap_special_page(struct vmspace *vs, uint64_t addr)
{
    struct page *pg = vm_page_at(vs, addr);
    if (pg != NULL) {
        vm_page_remove(vs, pg);
    }
}

seL4_CPtr vms_special_page_cap(const struct vmspace *vs, uint64_t addr)
{
    struct page *pg = vm_page_at(vs, addr);
    return pg != NULL ? pg->cap : seL4_CapNull;
}

/* ---- file-backed mmap, fault completion, msync, and reverse-unmap helpers ---- */

int vms_check_mmap_file_args(const struct vmspace *vs, uint64_t addr, uint64_t len, uint32_t prot,
                             uint32_t flags, uint64_t offset)
{
    uint64_t size = vm_page_round(len);
    uint32_t map_type = flags & FASTIX_MAP_TYPE;

    if (size == 0 || (offset & PAGE_MASK) != 0 || (prot & ~(uint32_t)FASTIX_PROT_MASK) != 0) {
        return -FASTIX_EINVAL;
    }
    if ((prot & FASTIX_PROT_WRITE) && (prot & FASTIX_PROT_EXEC)) {
        return -FASTIX_EACCES; /* W^X */
    }
    if (map_type != FASTIX_MAP_PRIVATE && map_type != FASTIX_MAP_SHARED) {
        return -FASTIX_EINVAL;
    }
    if (flags & (FASTIX_MAP_FIXED | FASTIX_MAP_FIXED_NOREPLACE)) {
        if ((addr & PAGE_MASK) != 0) {
            return -FASTIX_EINVAL;
        }
        if (!vm_user_range_ok(addr, size)) {
            return -FASTIX_ENOMEM;
        }
        if (vm_overlaps_special(vs, addr, addr + size)) {
            return -FASTIX_EINVAL;
        }
        if ((flags & FASTIX_MAP_FIXED_NOREPLACE) && !vm_range_is_free(vs, addr, addr + size)) {
            return -FASTIX_EEXIST;
        }
    }
    return 0;
}

int vms_mmap_file_finish(struct vmspace *vs, uint64_t addr, uint64_t len, uint32_t prot,
                         uint32_t flags, struct file_map *fmap, uint64_t file_off, bool may_write,
                         uint64_t *out)
{
    uint64_t size = vm_page_round(len);
    int err = vms_check_mmap_file_args(vs, addr, len, prot, flags, file_off);
    if (err != 0) {
        return err;
    }
    if (flags & (FASTIX_MAP_FIXED | FASTIX_MAP_FIXED_NOREPLACE)) {
        if (!vm_range_is_free(vs, addr, addr + size)) {
            err = vms_munmap(vs, addr, size);
            if (err != 0) {
                return err;
            }
        }
    } else {
        bool hint_ok = addr >= FASTIX_MMAP_BASE && (addr & PAGE_MASK) == 0 &&
                       size <= FASTIX_MMAP_END - addr && addr < FASTIX_MMAP_END &&
                       vm_range_is_free(vs, addr, addr + size);
        addr = hint_ok ? addr : vm_find_free(vs, size);
        if (addr == 0) {
            return -FASTIX_ENOMEM;
        }
    }
    uint32_t vflags = VMA_FILE;
    if ((flags & FASTIX_MAP_TYPE) == FASTIX_MAP_SHARED) {
        vflags |= VMA_SHARED;
    }
    if (may_write) {
        vflags |= VMA_MAYWRITE;
    }
    err = vm_vma_new_file(vs, addr, addr + size, prot, vflags, fmap, file_off);
    if (err == 0) {
        *out = addr;
    }
    return err;
}

int vms_fault_file_info(const struct vmspace *vs, uint64_t addr, uint64_t *vnode_id,
                        uint64_t *page_idx, bool *is_shared)
{
    const struct vma *v = vm_vma_at(vs, addr);
    if (v == NULL || !(v->flags & VMA_FILE) || v->fmap == NULL) {
        return -FASTIX_EINVAL;
    }
    uint64_t page_addr = addr & ~PAGE_MASK;
    uint64_t off = v->file_off + (page_addr - v->node.start);
    *vnode_id = fmap_vnode_id(v->fmap);
    *page_idx = off >> FASTIX_PAGE_SHIFT;
    *is_shared = (v->flags & VMA_SHARED) != 0;
    return 0;
}

int vms_fault_file_finish(struct vmspace *vs, uint64_t addr, enum vm_access access, struct frame *f)
{
    const struct vma *v = vm_vma_at(vs, addr);
    if (v == NULL || !(v->flags & VMA_FILE) || !vm_access_allowed(v->prot, access)) {
        return -FASTIX_EFAULT;
    }
    uint64_t page_addr = addr & ~PAGE_MASK;
    bool shared = (v->flags & VMA_SHARED) != 0;
    struct page *pg = vm_page_at(vs, page_addr);
    if (pg == NULL) {
        if (access == VM_WRITE && !shared) {
            struct frame *priv = NULL;
            int err = frame_new(&priv);
            if (err == 0) {
                err = frame_copy(priv, f);
            }
            if (err == 0) {
                err = vm_page_add_ex(vs, page_addr, priv, v->prot, false, true, false);
            }
            if (priv != NULL) {
                frame_put(priv);
            }
            return err;
        }
        return vm_page_add_ex(vs, page_addr, f, v->prot, shared, true,
                              shared && access == VM_WRITE);
    }
    if (access == VM_WRITE && shared) {
        bool changed;
        pg->file_dirty = true;
        return vm_page_apply(vs, pg, v->prot, true, true, &changed);
    }
    if (access == VM_WRITE && !shared && pg->frame->refs > 1) {
        return vm_cow_copy(vs, pg, v->prot);
    }
    return 0;
}

void vms_unmap_file_range(struct vma *v, uint64_t from_file_page, const struct frame *only_frame)
{
    uint64_t vma_first = v->file_off >> FASTIX_PAGE_SHIFT;
    uint64_t start_va = v->node.start;
    if (from_file_page > vma_first) {
        uint64_t delta = from_file_page - vma_first;
        if (delta > (v->node.end - v->node.start) >> FASTIX_PAGE_SHIFT) {
            return;
        }
        start_va += delta * FASTIX_PAGE_SIZE;
    }
    if (only_frame != NULL) {
        if (start_va < v->node.end) {
            struct page *pg = vm_page_at(v->vs, start_va);
            if (pg != NULL && pg->frame == only_frame) {
                vm_page_remove(v->vs, pg);
            }
        }
        return;
    }
    struct rnode *n = rtree_next(&v->vs->pages, start_va);
    while (n != NULL && n->start < v->node.end) {
        struct rnode *next = rtree_next(&v->vs->pages, n->end);
        vm_page_remove(v->vs, LIST_ENTRY(n, struct page, node));
        n = next;
    }
}

void vms_wrprotect_file_page(struct vma *v, uint64_t file_page)
{
    if (!(v->flags & VMA_SHARED)) {
        return;
    }
    uint64_t vma_first = v->file_off >> FASTIX_PAGE_SHIFT;
    if (file_page < vma_first) {
        return;
    }
    uint64_t delta = file_page - vma_first;
    if (delta >= (v->node.end - v->node.start) >> FASTIX_PAGE_SHIFT) {
        return;
    }
    struct page *pg = vm_page_at(v->vs, v->node.start + delta * FASTIX_PAGE_SIZE);
    if (pg != NULL && pg->file_dirty) {
        bool changed;
        pg->file_dirty = false;
        (void)vm_page_apply(v->vs, pg, v->prot, true, true, &changed);
    }
}

int vms_msync_check(const struct vmspace *vs, uint64_t addr, uint64_t len, uint32_t flags,
                    uint64_t *end_out)
{
    uint32_t allowed = FASTIX_MS_ASYNC | FASTIX_MS_SYNC | FASTIX_MS_INVALIDATE;
    if ((addr & PAGE_MASK) != 0 || (flags & ~allowed) != 0 ||
        ((flags & FASTIX_MS_ASYNC) && (flags & FASTIX_MS_SYNC))) {
        return -FASTIX_EINVAL;
    }
    if (len == 0) {
        *end_out = addr;
        return 0;
    }
    uint64_t size = vm_page_round(len);
    if (size == 0 || size > UINT64_MAX - addr) {
        return -FASTIX_ENOMEM;
    }
    uint64_t end = addr + size;
    for (uint64_t at = addr; at < end;) {
        const struct rnode *n = rtree_find(&vs->vmas, at);
        if (n == NULL) {
            return -FASTIX_ENOMEM;
        }
        at = n->end;
    }
    *end_out = end;
    return 0;
}
