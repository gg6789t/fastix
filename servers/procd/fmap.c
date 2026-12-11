/* fmap.c - procd page-cache frame backend and file-backed mmap/msync (see fmap.h). */
#include <arch/vm.h>
#include <fastix/config.h>
#include <fastix/cspace.h>
#include <fastix/errno.h>
#include <fastix/mman.h>
#include <fastix/signal_abi.h>
#include <fastix/vfs_proto.h>
#include <libos/assert.h>
#include <libos/hashtab.h>
#include <libos/list.h>
#include <libos/slab.h>

#include "cspace.h"
#include "fmap.h"
#include "frame.h"
#include "heap.h"
#include "proc.h"
#include "reply.h"
#include "server.h"
#include "signal.h"
#include "vfslink.h"
#include "vm_internal.h"

#define FMAP_CAP 1024u

struct file_map {
    uint64_t vnode_id;
    uint32_t vma_refs;
    uint32_t vfs_opens;
    struct list_node vmas;       /* struct vma.fmap_link */
    struct vfs_work *close_work; /* reserved MMAP_CLOSE item so unmap/exit never fails */
};

static struct frame *pc_frames[FASTIX_PCACHE_MAX_FRAMES];
/* Lowest page-cache index that may be free (all below are in use): ids are handed out lowest
 * first, so vfsd's page tables for its page-cache window stay bounded by its peak use. */
static uint32_t pc_hint;
static struct slab_cache fmap_cache;
static struct hashtab fmap_tab;
static struct hashtab_slot fmap_slots[FMAP_CAP];

void fmap_module_init(void)
{
    slab_init(&fmap_cache, "file_map", sizeof(struct file_map), heap_provider());
    (void)hashtab_init(&fmap_tab, fmap_slots, FMAP_CAP);
}

uint64_t fmap_vnode_id(const struct file_map *fm)
{
    return fm->vnode_id;
}

/* ---- file_map registry ---- */

/* Finds or creates the file_map of vnode_id. A new one keeps `spare` (the finished MMAP_OPEN
 * work item) as its reserved MMAP_CLOSE item and sets *took, so this never allocates one. */
static int fmap_acquire(uint64_t vnode_id, struct vfs_work *spare, struct file_map **out,
                        bool *took)
{
    *took = false;
    struct file_map *fm = hashtab_get(&fmap_tab, vnode_id);
    if (fm != NULL) {
        fm->vfs_opens++;
        *out = fm;
        return 0;
    }
    fm = slab_alloc(&fmap_cache);
    if (fm == NULL) {
        return -FASTIX_ENOMEM;
    }
    if (hashtab_set(&fmap_tab, vnode_id, fm, NULL) != 0) {
        slab_free(&fmap_cache, fm);
        return -FASTIX_ENOMEM;
    }
    fm->vnode_id = vnode_id;
    fm->vma_refs = 0;
    fm->vfs_opens = 1;
    fm->close_work = spare;
    list_init(&fm->vmas);
    *took = true;
    *out = fm;
    return 0;
}

static void fmap_queue_close(struct file_map *fm)
{
    uint64_t a[4] = { fm->vnode_id, fm->vfs_opens, 0, 0 };
    (void)hashtab_del(&fmap_tab, fm->vnode_id);
    vfslink_enqueue_raw(fm->close_work, FASTIX_VFSW_MMAP_CLOSE, NULL, NULL, a);
    slab_free(&fmap_cache, fm);
}

void fmap_vma_attach(struct vma *v, struct file_map *fm)
{
    v->fmap = fm;
    list_push_back(&fm->vmas, &v->fmap_link);
    fm->vma_refs++;
}

void fmap_vma_detach(struct vma *v)
{
    struct file_map *fm = v->fmap;
    list_remove(&v->fmap_link);
    v->fmap = NULL;
    libos_assert(fm->vma_refs > 0);
    if (--fm->vma_refs == 0) {
        fmap_queue_close(fm);
    }
}

/* ---- page-cache frame table (FASTIX_SRV_PCACHE_*) ---- */

static struct frame *pc_get(uint32_t pc_id)
{
    if (pc_id == 0 || pc_id > FASTIX_PCACHE_MAX_FRAMES) {
        return NULL;
    }
    return pc_frames[pc_id - 1u];
}

static void srv_pcache_alloc(struct proc *vfsd, unsigned *nret)
{
    uint32_t pc_id = 0;
    for (uint32_t i = 0; i < FASTIX_PCACHE_MAX_FRAMES; i++) {
        uint32_t idx = (pc_hint + i) % FASTIX_PCACHE_MAX_FRAMES;
        if (pc_frames[idx] == NULL) {
            pc_id = idx + 1u;
            pc_hint = idx + 1u;
            break;
        }
    }
    if (pc_id == 0) {
        seL4_SetMR(0, (seL4_Word)(int64_t)-FASTIX_ENOMEM);
        *nret = 1;
        return;
    }
    struct frame *f = NULL;
    int err = frame_new(&f);
    if (err == 0) {
        err = vms_map_special_page(vfsd->vs, fastix_vfsd_pcache_addr(pc_id), f,
                                   FASTIX_PROT_READ | FASTIX_PROT_WRITE);
    }
    if (err != 0) {
        if (f != NULL) {
            frame_put(f);
        }
        seL4_SetMR(0, (seL4_Word)(int64_t)err);
        *nret = 1;
        return;
    }
    pc_frames[pc_id - 1u] = f;
    seL4_SetMR(0, 0);
    seL4_SetMR(1, pc_id);
    *nret = 2;
}

static int64_t srv_pcache_free(struct proc *vfsd, uint32_t pc_id, uint64_t vnode_id,
                               uint64_t page_idx, bool unmap_users)
{
    struct frame *f = pc_get(pc_id);
    if (f == NULL) {
        return -FASTIX_EINVAL;
    }
    if (unmap_users && vnode_id != 0) {
        struct file_map *fm = hashtab_get(&fmap_tab, vnode_id);
        if (fm != NULL) {
            struct list_node *n;
            LIST_FOREACH(n, &fm->vmas)
            {
                vms_unmap_file_range(LIST_ENTRY(n, struct vma, fmap_link), page_idx, f);
            }
        }
    }
    vms_unmap_special_page(vfsd->vs, fastix_vfsd_pcache_addr(pc_id));
    pc_frames[pc_id - 1u] = NULL;
    if (pc_id - 1u < pc_hint) {
        pc_hint = pc_id - 1u;
    }
    frame_put(f);
    return 0;
}

static int64_t srv_pcache_invalidate(uint64_t vnode_id, uint64_t from_page)
{
    struct file_map *fm = hashtab_get(&fmap_tab, vnode_id);
    if (fm != NULL) {
        struct list_node *n;
        LIST_FOREACH(n, &fm->vmas)
        {
            vms_unmap_file_range(LIST_ENTRY(n, struct vma, fmap_link), from_page, NULL);
        }
    }
    return 0;
}

static int64_t srv_pcache_wrprotect(uint64_t vnode_id, uint64_t page_idx)
{
    struct file_map *fm = hashtab_get(&fmap_tab, vnode_id);
    if (fm != NULL) {
        struct list_node *n;
        LIST_FOREACH(n, &fm->vmas)
        {
            vms_wrprotect_file_page(LIST_ENTRY(n, struct vma, fmap_link), page_idx);
        }
    }
    return 0;
}

static int64_t srv_pcache_dma_begin(struct proc *vfsd, uint32_t pc_id, bool is_write)
{
    struct frame *f = pc_get(pc_id);
    if (f == NULL) {
        return -FASTIX_EINVAL;
    }
    seL4_CPtr pg_cap = vms_special_page_cap(vfsd->vs, fastix_vfsd_pcache_addr(pc_id));
    if (pg_cap == seL4_CapNull) {
        return -FASTIX_EINVAL;
    }
    seL4_Error se = is_write ? arch_page_clean_data(pg_cap, 0, FASTIX_PAGE_SIZE)
                             : arch_page_clean_invalidate_data(pg_cap, 0, FASTIX_PAGE_SIZE);
    if (se != seL4_NoError) {
        return kobj_sel4_err(se);
    }
    (void)seL4_CNode_Delete(vfsd->cnode.cap, FASTIX_CAP_PCACHE_XFER, FASTIX_ROOT_CNODE_BITS);
    se = seL4_CNode_Copy(vfsd->cnode.cap, FASTIX_CAP_PCACHE_XFER, FASTIX_ROOT_CNODE_BITS,
                         cspace_root(), f->cap, seL4_WordBits, seL4_AllRights);
    return kobj_sel4_err(se);
}

static int64_t srv_pcache_dma_end(struct proc *vfsd, uint32_t pc_id, bool is_write)
{
    (void)seL4_CNode_Delete(vfsd->cnode.cap, FASTIX_CAP_PCACHE_XFER, FASTIX_ROOT_CNODE_BITS);
    struct frame *f = pc_get(pc_id);
    if (f == NULL) {
        return -FASTIX_EINVAL;
    }
    if (!is_write) {
        seL4_CPtr pg_cap = vms_special_page_cap(vfsd->vs, fastix_vfsd_pcache_addr(pc_id));
        if (pg_cap != seL4_CapNull) {
            seL4_Error se = arch_page_invalidate_data(pg_cap, 0, FASTIX_PAGE_SIZE);
            if (se != seL4_NoError) {
                return kobj_sel4_err(se);
            }
        }
    }
    return 0;
}

int fmap_handle_server_msg(struct proc *vfsd, seL4_MessageInfo_t info, unsigned *nret)
{
    int64_t rc = 0;
    switch (seL4_MessageInfo_get_label(info)) {
    case FASTIX_SRV_PCACHE_ALLOC:
        srv_pcache_alloc(vfsd, nret);
        return 1;
    case FASTIX_SRV_PCACHE_FREE:
        rc = srv_pcache_free(vfsd, (uint32_t)seL4_GetMR(0), seL4_GetMR(1), seL4_GetMR(2),
                             seL4_GetMR(3) != 0);
        break;
    case FASTIX_SRV_PCACHE_INVALIDATE:
        rc = srv_pcache_invalidate(seL4_GetMR(0), seL4_GetMR(1));
        break;
    case FASTIX_SRV_PCACHE_WRPROTECT:
        rc = srv_pcache_wrprotect(seL4_GetMR(0), seL4_GetMR(1));
        break;
    case FASTIX_SRV_PCACHE_DMA_BEGIN:
        rc = srv_pcache_dma_begin(vfsd, (uint32_t)seL4_GetMR(0), seL4_GetMR(1) != 0);
        break;
    case FASTIX_SRV_PCACHE_DMA_END:
        rc = srv_pcache_dma_end(vfsd, (uint32_t)seL4_GetMR(0), seL4_GetMR(1) != 0);
        break;
    default:
        return 0;
    }
    seL4_SetMR(0, (seL4_Word)rc);
    *nret = 1;
    return 1;
}

/* ---- async file-backed mmap / fault / msync ---- */

int fmap_mmap_start(struct thread *caller, const uint64_t arg[6])
{
    int err = vms_check_mmap_file_args(caller->proc->vs, arg[0], arg[1], (uint32_t)arg[2],
                                       (uint32_t)arg[3], arg[5]);
    if (err != 0) {
        return err;
    }
    caller->vfs_req_a[0] = arg[0]; /* addr */
    caller->vfs_req_a[1] = arg[1]; /* len */
    caller->vfs_req_a[2] = arg[2]; /* prot */
    caller->vfs_req_a[3] = arg[3]; /* flags */
    caller->vfs_req_a[4] = arg[5]; /* file offset */
    uint64_t wa[4] = { arg[4], arg[2], arg[3], 0 };
    return vfslink_enqueue_args(FASTIX_VFSW_MMAP_OPEN, caller->proc, caller, wa);
}

void fmap_mmap_complete(struct vfs_work *w, uint32_t wpid, uint32_t wtid, int64_t result,
                        uint64_t vnode_id, uint64_t may_write)
{
    struct proc *p = proc_get(wpid);
    struct thread *t = (p != NULL && !p->zombie) ? proc_find_thread(p, wtid) : NULL;
    if (result < 0) {
        vfslink_work_free(w);
        vfslink_reply_waiter(wpid, wtid, result);
        return;
    }
    struct file_map *fm = NULL;
    bool took = false;
    int err = fmap_acquire(vnode_id, w, &fm, &took);
    if (err != 0) {
        uint64_t ca[4] = { vnode_id, 1, 0, 0 }; /* undo vfsd's open with the same item */
        vfslink_enqueue_raw(w, FASTIX_VFSW_MMAP_CLOSE, NULL, NULL, ca);
        vfslink_reply_waiter(wpid, wtid, err);
        return;
    }
    if (!took) {
        vfslink_work_free(w);
    }
    uint64_t mapped = 0;
    if (t == NULL || t->park_kind != PARK_VFS) {
        err = -FASTIX_ESRCH;
    } else {
        err = vms_mmap_file_finish(p->vs, t->vfs_req_a[0], t->vfs_req_a[1],
                                   (uint32_t)t->vfs_req_a[2], (uint32_t)t->vfs_req_a[3], fm,
                                   t->vfs_req_a[4], may_write != 0, &mapped);
    }
    if (err != 0 && fm->vma_refs == 0) {
        fmap_queue_close(fm);
    }
    vfslink_reply_waiter(wpid, wtid, err != 0 ? (int64_t)err : (int64_t)mapped);
}

int fmap_fault_start(struct thread *caller, uint64_t addr, enum vm_access access)
{
    uint64_t vnode_id = 0, page_idx = 0;
    bool is_shared = false;
    int err = vms_fault_file_info(caller->proc->vs, addr, &vnode_id, &page_idx, &is_shared);
    if (err != 0) {
        return err;
    }
    caller->vfs_req_a[0] = addr;
    caller->vfs_req_a[1] = (uint64_t)access;
    uint64_t flags = (access == VM_WRITE ? 1u : 0u) | (is_shared ? 2u : 0u);
    uint64_t wa[4] = { vnode_id, page_idx, flags, 0 };
    return vfslink_enqueue_args(FASTIX_VFSW_MMAP_FAULT, caller->proc, caller, wa);
}

void fmap_fault_complete(uint32_t wpid, uint32_t wtid, int64_t result, uint32_t pc_id)
{
    struct proc *p = proc_get(wpid);
    struct thread *t = (p != NULL && !p->zombie) ? proc_find_thread(p, wtid) : NULL;
    if (t == NULL || t->park_kind != PARK_VFS_FAULT || t->park_reply == NULL) {
        return;
    }
    struct reply_obj *rep = t->park_reply;
    t->park_reply = NULL;
    t->park_kind = PARK_NONE;
    uint64_t addr = t->vfs_req_a[0];
    enum vm_access access = (enum vm_access)t->vfs_req_a[1];

    struct frame *f = result == 0 ? pc_get(pc_id) : NULL;
    int err = f != NULL ? vms_fault_file_finish(p->vs, addr, access, f) : -FASTIX_EIO;
    if (t->vfs_pagein) { /* a syscall buffer: let the stub repeat the call, or fail it */
        t->vfs_pagein = false;
        uint64_t mr[1] = { (uint64_t)(int64_t)(err == 0 ? -FASTIX_EPAGEIN : -FASTIX_EFAULT) };
        reply_send(rep, 1, mr);
        return;
    }
    if (err == 0) {
        reply_send(rep, 0, NULL); /* empty reply resumes faulting instruction */
        return;
    }
    reply_put(rep);
    if (!sig_deliver_fault(t, FASTIX_SIGBUS, FASTIX_BUS_ADRERR, addr)) {
        server_kill_by_fault(p, FASTIX_SIGBUS, FASTIX_BUS_ADRERR, addr);
    }
}

static int msync_step(struct thread *t, uint64_t cur, uint64_t end, bool *enqueued)
{
    *enqueued = false;
    struct vmspace *vs = t->proc->vs;
    for (struct rnode *n = rtree_next(&vs->vmas, cur); n != NULL && n->start < end;
         n = rtree_next(&vs->vmas, n->end)) {
        const struct vma *v = LIST_ENTRY(n, struct vma, node);
        if (!(v->flags & VMA_FILE) || !(v->flags & VMA_SHARED) || v->fmap == NULL) {
            continue;
        }
        uint64_t lo = cur > n->start ? cur : n->start;
        uint64_t hi = end < n->end ? end : n->end;
        uint64_t spg = (v->file_off + (lo - n->start)) >> FASTIX_PAGE_SHIFT;
        uint64_t epg = (v->file_off + (hi - n->start)) >> FASTIX_PAGE_SHIFT;
        t->vfs_req_a[0] = hi;
        t->vfs_req_a[1] = end;
        uint64_t wa[4] = { fmap_vnode_id(v->fmap), spg, epg, 0 };
        int err = vfslink_enqueue_args(FASTIX_VFSW_MSYNC, t->proc, t, wa);
        if (err == 0) {
            *enqueued = true;
        }
        return err;
    }
    return 0;
}

int fmap_msync_start(struct thread *caller, uint64_t addr, uint64_t len, uint32_t flags,
                     bool *parked)
{
    *parked = false;
    uint64_t end = 0;
    int err = vms_msync_check(caller->proc->vs, addr, len, flags, &end);
    if (err != 0 || end == addr || !(flags & FASTIX_MS_SYNC)) {
        return err;
    }
    return msync_step(caller, addr, end, parked);
}

void fmap_msync_complete(uint32_t wpid, uint32_t wtid, int64_t result)
{
    struct proc *p = proc_get(wpid);
    struct thread *t = (p != NULL && !p->zombie) ? proc_find_thread(p, wtid) : NULL;
    if (t == NULL || t->park_kind != PARK_VFS) {
        return;
    }
    if (result == 0 && t->vfs_req_a[0] < t->vfs_req_a[1]) {
        bool more = false;
        int err = msync_step(t, t->vfs_req_a[0], t->vfs_req_a[1], &more);
        if (err == 0 && more) {
            return;
        }
        result = err;
    }
    vfslink_reply_waiter(wpid, wtid, result);
}
