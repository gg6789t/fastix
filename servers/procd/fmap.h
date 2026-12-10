/*
 * fmap.h - procd's unified page-cache frame table and file-backed mmap/msync
 * coordination with vfsd (docs/adr/0005-page-cache-and-blk-dma.md).
 */
#ifndef PROCD_FMAP_H
#define PROCD_FMAP_H

#include <stdbool.h>
#include <stdint.h>

#include <libos/compiler.h>
#include <sel4/sel4.h>

#include "vmspace.h"

struct proc;
struct thread;

void fmap_module_init(void);

/* Attaches/detaches a VMA to/from its backing file_map (detaching the last queues MMAP_CLOSE). */
void fmap_vma_attach(struct vma *v, struct file_map *fm);
void fmap_vma_detach(struct vma *v);
uint64_t fmap_vnode_id(const struct file_map *fm);

/* Handles FASTIX_SRV_PCACHE_* downward calls from vfsd. Returns 1 if handled, 0 otherwise. */
int fmap_handle_server_msg(struct proc *vfsd, seL4_MessageInfo_t info, unsigned *nret);

struct vfs_work;

/* Async file-backed mmap (caller must park in PARK_VFS when 0 is returned). */
LIBOS_MUST_CHECK int fmap_mmap_start(struct thread *caller, const uint64_t arg[6]);
/* Takes ownership of `w`, the finished MMAP_OPEN item (reused as the MMAP_CLOSE item). */
void fmap_mmap_complete(struct vfs_work *w, uint32_t wpid, uint32_t wtid, int64_t result,
                        uint64_t vnode_id, uint64_t may_write);

/* Async file-backed page fault (caller parks in PARK_VFS_FAULT when 0 is returned). */
LIBOS_MUST_CHECK int fmap_fault_start(struct thread *caller, uint64_t addr, enum vm_access access);
void fmap_fault_complete(uint32_t wpid, uint32_t wtid, int64_t result, uint32_t pc_id);

/* msync: returns 0 (with *parked = true if waiting on vfsd, false if done now) or -errno. */
LIBOS_MUST_CHECK int fmap_msync_start(struct thread *caller, uint64_t addr, uint64_t len,
                                      uint32_t flags, bool *parked);
void fmap_msync_complete(uint32_t wpid, uint32_t wtid, int64_t result);

#endif /* PROCD_FMAP_H */
