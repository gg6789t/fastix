/* vmspace.c - process address spaces (see vmspace.h). */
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

struct pt_rec {
    struct list_node link;
    struct kobj obj;
};

static struct slab_cache vs_cache, vma_cache, page_cache, pt_cache, shm_cache, shm_slot_cache;

void vms_module_init(void)
{
    slab_init(&vs_cache, "vmspace", sizeof(struct vmspace), heap_provider());
    slab_init(&vma_cache, "vma", sizeof(struct vma), heap_provider());
    slab_init(&page_cache, "page", sizeof(struct page), heap_provider());
    slab_init(&pt_cache, "pt", sizeof(struct pt_rec), heap_provider());
    slab_init(&shm_cache, "anon_shm", sizeof(struct anon_shm), heap_provider());
    slab_init(&shm_slot_cache, "shm_slot", sizeof(struct shm_slot), heap_provider());
}

struct vm_stats vms_stats(void)
{
    return (struct vm_stats){ vma_cache.in_use, page_cache.in_use, pt_cache.in_use };
}

/* ---- anonymous shared-memory backing object ---- */

int vms_shm_new(struct anon_shm **out)
{
    struct anon_shm *s = slab_alloc(&shm_cache);
    if (s == NULL) {
        return -FASTIX_ENOMEM;
    }
    s->refs = 1;
    rtree_init(&s->frames);
    *out = s;
    return 0;
}

void vms_shm_get(struct anon_shm *s)
{
    if (s != NULL) {
        s->refs++;
    }
}

void vms_shm_put(struct anon_shm *s)
{
    if (s == NULL) {
        return;
    }
    libos_assert(s->refs > 0);
    if (--s->refs != 0) {
        return;
    }
    struct rnode *n = rtree_next(&s->frames, 0);
    while (n != NULL) {
        struct rnode *next = rtree_next(&s->frames, n->end);
        struct shm_slot *sl = LIST_ENTRY(n, struct shm_slot, node);
        rtree_remove(&s->frames, n);
        frame_put(sl->frame);
        slab_free(&shm_slot_cache, sl);
        n = next;
    }
    slab_free(&shm_cache, s);
}

/* Returns existing or newly allocated frame at byte offset `off` inside `s` (borrowed ref). */
static int shm_get_or_alloc(struct anon_shm *s, uint64_t off, struct frame **out)
{
    struct rnode *n = rtree_find(&s->frames, off);
    if (n != NULL) {
        *out = LIST_ENTRY(n, struct shm_slot, node)->frame;
        return 0;
    }
    struct shm_slot *sl = slab_alloc(&shm_slot_cache);
    if (sl == NULL) {
        return -FASTIX_ENOMEM;
    }
    int err = frame_new(&sl->frame);
    if (err != 0) {
        slab_free(&shm_slot_cache, sl);
        return err;
    }
    sl->node.start = off;
    sl->node.end = off + FASTIX_PAGE_SIZE;
    if (rtree_insert(&s->frames, &sl->node) != 0) {
        libos_assert(0 && "shm slot already present");
    }
    *out = sl->frame;
    return 0;
}

/* ---- small helpers ---- */

struct vma *vm_vma_at(const struct vmspace *vs, uint64_t addr)
{
    struct rnode *n = rtree_find(&vs->vmas, addr);
    return n ? LIST_ENTRY(n, struct vma, node) : NULL;
}

struct page *vm_page_at(const struct vmspace *vs, uint64_t addr)
{
    struct rnode *n = rtree_find(&vs->pages, addr);
    return n ? LIST_ENTRY(n, struct page, node) : NULL;
}

/* Rounds len up to whole pages; 0 on overflow. */
uint64_t vm_page_round(uint64_t len)
{
    return len > UINT64_MAX - PAGE_MASK ? 0 : (len + PAGE_MASK) & ~PAGE_MASK;
}

/* Checks a page-aligned range lies inside the user address space. */
bool vm_user_range_ok(uint64_t addr, uint64_t size)
{
    return (addr & PAGE_MASK) == 0 && size != 0 && addr >= FASTIX_NULL_GUARD_END &&
           size <= FASTIX_VSPACE_USER_END - addr && addr < FASTIX_VSPACE_USER_END;
}

bool vm_overlaps_special(const struct vmspace *vs, uint64_t start, uint64_t end)
{
    for (struct rnode *n = rtree_next(&vs->vmas, start); n != NULL && n->start < end;
         n = rtree_next(&vs->vmas, n->end)) {
        if (LIST_ENTRY(n, struct vma, node)->flags & VMA_SPECIAL) {
            return true;
        }
    }
    return false;
}

static int keep_pt(void *ctx, const struct kobj *pt)
{
    struct vmspace *vs = ctx;
    struct pt_rec *r = slab_alloc(&pt_cache);

    if (r == NULL) {
        return -FASTIX_ENOMEM;
    }
    r->obj = *pt;
    list_push(&vs->pts, &r->link);
    return 0;
}

/* ---- pages ---- */

/* Makes the hardware mapping of `pg` match `prot`, sharing, and file-dirty state. */
int vm_page_apply(struct vmspace *vs, struct page *pg, uint32_t prot, bool shared, bool is_file,
                  bool *changed)
{
    bool writable = (prot & FASTIX_PROT_WRITE) != 0 &&
                    (is_file && shared ? pg->file_dirty : (shared || pg->frame->refs == 1));
    bool exec = (prot & FASTIX_PROT_EXEC) != 0;

    *changed = false;
    if (prot == FASTIX_PROT_NONE) {
        if (pg->mapped) {
            if (arch_unmap_page(pg->cap) != seL4_NoError) {
                libos_assert(0 && "cannot unmap page");
            }
            pg->mapped = false;
            *changed = true;
        }
        return 0;
    }
    if (pg->mapped && pg->writable == writable && pg->exec == exec) {
        return 0;
    }
    bool need_icache = is_file && exec && (!pg->mapped || !pg->exec);
    int err = vm_map_cap(vs->root.cap, pg->cap, pg->node.start, writable, exec, keep_pt, vs);
    if (err != 0) {
        return err;
    }
    if (need_icache) {
        (void)arch_sync_icache(pg->cap, 0, FASTIX_PAGE_SIZE);
    }
    pg->mapped = true;
    pg->writable = writable;
    pg->exec = exec;
    *changed = true;
    return 0;
}

void vm_page_remove(struct vmspace *vs, struct page *pg)
{
    rtree_remove(&vs->pages, &pg->node);
    /* Deleting our cap copy also removes the mapping. */
    if (seL4_CNode_Delete(cspace_root(), pg->cap, seL4_WordBits) != seL4_NoError) {
        libos_assert(0 && "cannot delete page cap");
    }
    kobj_slot_put(pg->cap);
    frame_put(pg->frame);
    slab_free(&page_cache, pg);
}

/* Adds a page record for frame `f` at `addr` (taking a reference) and maps it. */
int vm_page_add_ex(struct vmspace *vs, uint64_t addr, struct frame *f, uint32_t prot, bool shared,
                   bool is_file, bool file_dirty)
{
    struct page *pg = slab_alloc(&page_cache);
    bool changed;

    if (pg == NULL) {
        return -FASTIX_ENOMEM;
    }
    int err = kobj_slot_get(&pg->cap);
    if (err != 0) {
        slab_free(&page_cache, pg);
        return err;
    }
    err = kobj_sel4_err(seL4_CNode_Copy(cspace_root(), pg->cap, seL4_WordBits, cspace_root(),
                                        f->cap, seL4_WordBits, seL4_AllRights));
    if (err != 0) {
        kobj_slot_put(pg->cap);
        slab_free(&page_cache, pg);
        return err;
    }
    frame_get(f);
    pg->frame = f;
    pg->file_dirty = file_dirty;
    pg->node.start = addr;
    pg->node.end = addr + FASTIX_PAGE_SIZE;
    if (rtree_insert(&vs->pages, &pg->node) != 0) {
        libos_assert(0 && "page already present");
    }
    err = vm_page_apply(vs, pg, prot, shared, is_file, &changed);
    if (err != 0) {
        vm_page_remove(vs, pg);
    }
    return err;
}

static int page_add(struct vmspace *vs, uint64_t addr, struct frame *f, uint32_t prot, bool shared)
{
    return vm_page_add_ex(vs, addr, f, prot, shared, false, false);
}

/* Demand-allocates a page at `page_addr` inside VMA `v`. */
int vm_add_vma_page(struct vmspace *vs, const struct vma *v, uint64_t page_addr)
{
    bool shared = (v->flags & VMA_SHARED) != 0;
    if (shared && v->shm != NULL) {
        struct frame *f;
        uint64_t off = v->shm_off + (page_addr - v->node.start);
        int err = shm_get_or_alloc(v->shm, off, &f);
        if (err != 0) {
            return err;
        }
        return page_add(vs, page_addr, f, v->prot, true);
    }
    struct frame *f;
    int err = frame_new(&f);
    if (err != 0) {
        return err;
    }
    err = page_add(vs, page_addr, f, v->prot, false);
    frame_put(f); /* the page record holds its own reference */
    return err;
}

/* Gives `pg` a private copy of its shared frame. */
int vm_cow_copy(struct vmspace *vs, struct page *pg, uint32_t prot)
{
    struct frame *f;
    uint64_t addr = pg->node.start;
    int err = frame_new(&f);

    if (err != 0) {
        return err;
    }
    err = frame_copy(f, pg->frame);
    if (err == 0) {
        vm_page_remove(vs, pg);
        err = page_add(vs, addr, f, prot, false);
    }
    frame_put(f);
    return err;
}

static void pages_remove_range(struct vmspace *vs, uint64_t start, uint64_t end)
{
    struct rnode *n = rtree_next(&vs->pages, start);

    while (n != NULL && n->start < end) {
        struct rnode *next = rtree_next(&vs->pages, n->end);
        vm_page_remove(vs, LIST_ENTRY(n, struct page, node));
        n = next;
    }
}

/* ---- VMAs ---- */

static int vma_new(struct vmspace *vs, uint64_t start, uint64_t end, uint32_t prot, uint32_t flags,
                   struct anon_shm *shm, uint64_t shm_off)
{
    struct vma *v = slab_alloc(&vma_cache);

    if (v == NULL) {
        return -FASTIX_ENOMEM;
    }
    v->node.start = start;
    v->node.end = end;
    v->vs = vs;
    v->prot = prot;
    v->flags = flags;
    v->shm = shm;
    v->shm_off = shm_off;
    vms_shm_get(shm);
    int err = rtree_insert(&vs->vmas, &v->node);
    if (err != 0) {
        vms_shm_put(shm);
        slab_free(&vma_cache, v);
    }
    return err;
}

int vm_vma_new(struct vmspace *vs, uint64_t start, uint64_t end, uint32_t prot, uint32_t flags,
               struct anon_shm *shm, uint64_t shm_off)
{
    return vma_new(vs, start, end, prot, flags, shm, shm_off);
}

int vm_vma_new_file(struct vmspace *vs, uint64_t start, uint64_t end, uint32_t prot, uint32_t flags,
                    struct file_map *fmap, uint64_t file_off)
{
    struct vma *v = slab_alloc(&vma_cache);
    if (v == NULL) {
        return -FASTIX_ENOMEM;
    }
    v->node.start = start;
    v->node.end = end;
    v->vs = vs;
    v->prot = prot;
    v->flags = flags;
    v->file_off = file_off;
    int err = rtree_insert(&vs->vmas, &v->node);
    if (err != 0) {
        slab_free(&vma_cache, v);
        return err;
    }
    fmap_vma_attach(v, fmap);
    return 0;
}

/* Makes `at` a VMA boundary by splitting the VMA that straddles it. */
static int split_at(struct vmspace *vs, uint64_t at)
{
    struct vma *v = vm_vma_at(vs, at);

    if (v == NULL || v->node.start == at) {
        return 0;
    }
    struct vma *upper = slab_alloc(&vma_cache);
    if (upper == NULL) {
        return -FASTIX_ENOMEM;
    }
    *upper = (struct vma){
        .node = { .start = at, .end = v->node.end },
        .vs = vs,
        .prot = v->prot,
        .flags = v->flags,
        .shm = v->shm,
        .shm_off = v->shm != NULL ? v->shm_off + (at - v->node.start) : 0,
        .file_off = v->fmap != NULL ? v->file_off + (at - v->node.start) : 0,
    };
    vms_shm_get(upper->shm);
    v->node.end = at; /* shrinking in place keeps the tree ordered */
    if (rtree_insert(&vs->vmas, &upper->node) != 0) {
        libos_assert(0 && "split produced an overlap");
    }
    if (v->fmap != NULL) {
        fmap_vma_attach(upper, v->fmap);
    }
    return 0;
}

static void vmas_remove_range(struct vmspace *vs, uint64_t start, uint64_t end)
{
    struct rnode *n = rtree_next(&vs->vmas, start);

    while (n != NULL && n->start < end) {
        struct rnode *next = rtree_next(&vs->vmas, n->end);
        struct vma *v = LIST_ENTRY(n, struct vma, node);
        rtree_remove(&vs->vmas, n);
        if (v->fmap != NULL) {
            fmap_vma_detach(v);
        }
        vms_shm_put(v->shm);
        slab_free(&vma_cache, v);
        n = next;
    }
}

static uint64_t find_gap(const struct vmspace *vs, uint64_t lo, uint64_t hi, uint64_t size)
{
    uint64_t candidate = lo;

    while (candidate < hi && size <= hi - candidate) {
        const struct rnode *n = rtree_next(&vs->vmas, candidate);
        if (n == NULL || n->start >= candidate + size) {
            return candidate;
        }
        candidate = n->end;
    }
    return 0;
}

/* Lowest free gap of `size` bytes: canonical mmap region first, then above brk_end. */
uint64_t vm_find_free(const struct vmspace *vs, uint64_t size)
{
    uint64_t addr = find_gap(vs, FASTIX_MMAP_BASE, FASTIX_MMAP_END, size);
    if (addr != 0) {
        return addr;
    }
    uint64_t brk_top = vm_page_round(vs->brk_end);
    if (brk_top < FASTIX_NULL_GUARD_END) {
        brk_top = FASTIX_NULL_GUARD_END;
    }
    return brk_top < FASTIX_MMAP_BASE ? find_gap(vs, brk_top, FASTIX_MMAP_BASE, size) : 0;
}

bool vm_range_is_free(const struct vmspace *vs, uint64_t start, uint64_t end)
{
    const struct rnode *n = rtree_next(&vs->vmas, start);
    return n == NULL || n->start >= end;
}

/* ---- public operations ---- */

int vms_create(struct vmspace **out)
{
    struct vmspace *vs = slab_alloc(&vs_cache);
    if (vs == NULL) {
        return -FASTIX_ENOMEM;
    }
    vs->refs = 1;
    rtree_init(&vs->vmas);
    rtree_init(&vs->pages);
    list_init(&vs->pts);
    vs->pagein_set = false;
    int err = kobj_alloc(ARCH_VSPACE_OBJECT, 0, &vs->root);
    if (err != 0) {
        slab_free(&vs_cache, vs);
        return err;
    }
    err = kobj_sel4_err(arch_assign_asid(vs->root.cap));
    if (err != 0) {
        kobj_free(&vs->root);
        slab_free(&vs_cache, vs);
        return err;
    }
    *out = vs;
    return 0;
}

void vms_get(struct vmspace *vs)
{
    libos_assert(vs != NULL && vs->refs > 0);
    vs->refs++;
}

void vms_put(struct vmspace *vs)
{
    if (vs == NULL) {
        return;
    }
    libos_assert(vs->refs > 0);
    if (--vs->refs != 0) {
        return;
    }
    pages_remove_range(vs, 0, UINT64_MAX);
    vmas_remove_range(vs, 0, UINT64_MAX);
    struct list_node *n;
    while ((n = list_pop(&vs->pts)) != NULL) {
        struct pt_rec *r = LIST_ENTRY(n, struct pt_rec, link);
        kobj_free(&r->obj);
        slab_free(&pt_cache, r);
    }
    if (vs->root.block != NULL) {
        kobj_free(&vs->root);
    }
    slab_free(&vs_cache, vs);
}

int vms_mmap(struct vmspace *vs, uint64_t addr, uint64_t len, uint32_t prot, uint32_t flags,
             uint64_t *out)
{
    uint64_t size = vm_page_round(len);
    uint32_t map_type = flags & FASTIX_MAP_TYPE;

    if (size == 0 || (prot & ~(uint32_t)FASTIX_PROT_MASK) != 0) {
        return -FASTIX_EINVAL;
    }
    if ((prot & FASTIX_PROT_WRITE) && (prot & FASTIX_PROT_EXEC)) {
        return -FASTIX_EACCES; /* W^X */
    }
    if (map_type != FASTIX_MAP_PRIVATE && map_type != FASTIX_MAP_SHARED) {
        return -FASTIX_EINVAL;
    }
    if (!(flags & FASTIX_MAP_ANONYMOUS)) {
        return -FASTIX_EBADF; /* file mappings go through fmap_mmap_start */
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
        if (!vm_range_is_free(vs, addr, addr + size)) {
            if (flags & FASTIX_MAP_FIXED_NOREPLACE) {
                return -FASTIX_EEXIST;
            }
            int err = vms_munmap(vs, addr, size);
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

    struct anon_shm *shm = NULL;
    uint32_t vma_flags = 0;
    if (map_type == FASTIX_MAP_SHARED) {
        int err = vms_shm_new(&shm);
        if (err != 0) {
            return err;
        }
        vma_flags = VMA_SHARED;
    }
    int err = vma_new(vs, addr, addr + size, prot, vma_flags, shm, 0);
    vms_shm_put(shm); /* VMA holds its own reference now */
    if (err == 0) {
        *out = addr;
    }
    return err;
}

int vms_munmap(struct vmspace *vs, uint64_t addr, uint64_t len)
{
    uint64_t size = vm_page_round(len);

    if ((addr & PAGE_MASK) != 0 || size == 0 || size > UINT64_MAX - addr) {
        return -FASTIX_EINVAL;
    }
    uint64_t end = addr + size;
    if (vm_overlaps_special(vs, addr, end)) {
        return -FASTIX_EINVAL;
    }
    int err = split_at(vs, addr);
    if (err == 0) {
        err = split_at(vs, end);
    }
    if (err != 0) {
        return err;
    }
    vmas_remove_range(vs, addr, end);
    pages_remove_range(vs, addr, end);
    return 0;
}

/* POSIX: the whole range must be mapped, and MAP_SHARED on O_RDONLY rejects PROT_WRITE. */
static int mprotect_check_range(const struct vmspace *vs, uint64_t addr, uint64_t end,
                                uint32_t prot)
{
    for (uint64_t at = addr; at < end;) {
        struct rnode *n = rtree_find(&vs->vmas, at);
        if (n == NULL) {
            return -FASTIX_ENOMEM;
        }
        const struct vma *v = LIST_ENTRY(n, struct vma, node);
        if ((v->flags & VMA_FILE) && (v->flags & VMA_SHARED) && (prot & FASTIX_PROT_WRITE) &&
            !(v->flags & VMA_MAYWRITE)) {
            return -FASTIX_EACCES;
        }
        at = n->end;
    }
    return 0;
}

int vms_mprotect(struct vmspace *vs, uint64_t addr, uint64_t len, uint32_t prot)
{
    uint64_t size = vm_page_round(len);

    if ((addr & PAGE_MASK) != 0 || size == 0 || size > UINT64_MAX - addr ||
        (prot & ~(uint32_t)FASTIX_PROT_MASK) != 0) {
        return -FASTIX_EINVAL;
    }
    if ((prot & FASTIX_PROT_WRITE) && (prot & FASTIX_PROT_EXEC)) {
        return -FASTIX_EACCES; /* W^X */
    }
    uint64_t end = addr + size;
    if (vm_overlaps_special(vs, addr, end)) {
        return -FASTIX_EINVAL;
    }
    int err = mprotect_check_range(vs, addr, end, prot);
    if (err == 0) {
        err = split_at(vs, addr);
    }
    if (err == 0) {
        err = split_at(vs, end);
    }
    if (err != 0) {
        return err;
    }
    for (struct rnode *n = rtree_next(&vs->vmas, addr); n != NULL && n->start < end;
         n = rtree_next(&vs->vmas, n->end)) {
        struct vma *v = LIST_ENTRY(n, struct vma, node);
        v->prot = prot;
        bool shared = (v->flags & VMA_SHARED) != 0;
        bool is_file = (v->flags & VMA_FILE) != 0;
        for (struct rnode *p = rtree_next(&vs->pages, n->start); p != NULL && p->start < n->end;
             p = rtree_next(&vs->pages, p->end)) {
            bool changed;
            err = vm_page_apply(vs, LIST_ENTRY(p, struct page, node), prot, shared, is_file,
                                &changed);
            if (err != 0) {
                return err;
            }
        }
    }
    return 0;
}

void vms_brk(struct vmspace *vs, uint64_t addr, uint64_t data_limit, uint64_t *out)
{
    *out = vs->brk_end;
    if (addr < vs->brk_start || addr > FASTIX_MMAP_BASE) {
        return; /* includes brk(0), the "what is the break" query */
    }
    if (addr > vs->brk_end && addr - vs->brk_start > data_limit) {
        return; /* RLIMIT_DATA prevents growing the heap further */
    }
    uint64_t old_top = vm_page_round(vs->brk_end), new_top = vm_page_round(addr);
    if (new_top > old_top) {
        if (!vm_range_is_free(vs, old_top, new_top) ||
            vma_new(vs, old_top, new_top, FASTIX_PROT_READ | FASTIX_PROT_WRITE, VMA_HEAP, NULL,
                    0) != 0) {
            return;
        }
    } else if (new_top < old_top && vms_munmap(vs, new_top, old_top - new_top) != 0) {
        return;
    }
    vs->brk_end = addr;
    *out = addr;
}

bool vm_access_allowed(uint32_t prot, enum vm_access access)
{
    switch (access) {
    case VM_WRITE:
        return (prot & FASTIX_PROT_WRITE) != 0;
    case VM_EXEC:
        return (prot & FASTIX_PROT_EXEC) != 0;
    default:
        return prot != FASTIX_PROT_NONE;
    }
}

int vms_fault(struct vmspace *vs, uint64_t addr, enum vm_access access, int *sig, int *code)
{
    const struct vma *v = vm_vma_at(vs, addr);

    *sig = FASTIX_SIGSEGV;
    *code = FASTIX_SEGV_MAPERR;
    if (v == NULL) {
        return VM_FAULT_SIGNAL;
    }
    *code = FASTIX_SEGV_ACCERR;
    if (!vm_access_allowed(v->prot, access)) {
        return VM_FAULT_SIGNAL;
    }
    bool shared = (v->flags & VMA_SHARED) != 0;
    bool is_file = (v->flags & VMA_FILE) != 0;
    struct page *pg = vm_page_at(vs, addr & ~PAGE_MASK);
    if (is_file && (pg == NULL || (access == VM_WRITE && shared && !pg->file_dirty))) {
        return VM_FAULT_NEED_FILE;
    }
    bool changed = true;
    int err;
    if (pg == NULL) {
        err = vm_add_vma_page(vs, v, addr & ~PAGE_MASK);
    } else if (access == VM_WRITE && !shared && pg->frame->refs > 1) {
        err = vm_cow_copy(vs, pg, v->prot);
    } else {
        err = vm_page_apply(vs, pg, v->prot, shared, is_file, &changed);
    }
    if (err != 0) {
        *sig = FASTIX_SIGBUS;
        *code = FASTIX_BUS_ADRERR;
        return VM_FAULT_SIGNAL;
    }
    return changed ? VM_FAULT_OK : VM_FAULT_SIGNAL;
}

int vms_clone(struct vmspace *dst, struct vmspace *src)
{
    for (struct rnode *n = rtree_next(&src->vmas, 0); n != NULL;
         n = rtree_next(&src->vmas, n->end)) {
        const struct vma *v = LIST_ENTRY(n, struct vma, node);
        if (v->flags & VMA_SPECIAL) {
            continue;
        }
        bool shared = (v->flags & VMA_SHARED) != 0;
        bool is_file = (v->flags & VMA_FILE) != 0;
        int err = is_file ? vm_vma_new_file(dst, n->start, n->end, v->prot, v->flags, v->fmap,
                                            v->file_off)
                          : vma_new(dst, n->start, n->end, v->prot, v->flags, v->shm, v->shm_off);
        if (err != 0) {
            return err;
        }
        for (struct rnode *p = rtree_next(&src->pages, n->start); p != NULL && p->start < n->end;
             p = rtree_next(&src->pages, p->end)) {
            struct page *pg = LIST_ENTRY(p, struct page, node);
            bool changed;
            err = vm_page_add_ex(dst, p->start, pg->frame, v->prot, shared, is_file,
                                 shared && pg->file_dirty);
            if (err == 0 && !shared) {
                err = vm_page_apply(src, pg, v->prot, false, is_file, &changed);
            }
            if (err != 0) {
                return err;
            }
        }
    }
    dst->brk_start = src->brk_start;
    dst->brk_end = src->brk_end;
    return 0;
}

int vms_reserve_special(struct vmspace *vs, uint64_t addr, uint64_t len, uint32_t prot)
{
    return vma_new(vs, addr, addr + len, prot, VMA_SPECIAL, NULL, 0);
}

int vms_add_special(struct vmspace *vs, uint64_t addr, struct frame *f, uint32_t prot)
{
    int err = vma_new(vs, addr, addr + FASTIX_PAGE_SIZE, prot, VMA_SPECIAL, NULL, 0);
    if (err != 0) {
        return err;
    }
    err = page_add(vs, addr, f, prot, true);
    if (err != 0) {
        vmas_remove_range(vs, addr, addr + FASTIX_PAGE_SIZE);
    }
    return err;
}

int vms_add_special_shm(struct vmspace *vs, uint64_t addr, uint64_t len, uint32_t prot,
                        struct anon_shm *shm)
{
    return vma_new(vs, addr, addr + len, prot, VMA_SPECIAL | VMA_SHARED, shm, 0);
}

void vms_remove_special(struct vmspace *vs, uint64_t addr, uint64_t len)
{
    vmas_remove_range(vs, addr, addr + len);
    pages_remove_range(vs, addr, addr + len);
}
