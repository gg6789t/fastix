/*
 * fastix/vfs_proto.h - vfsd protocols (AGENTS.md 6.3 C, 6.4; docs/adr/0003-vfsd-core.md):
 * the exported FD table read by procd, the procd -> vfsd work queue, and vfsd's address
 * layout for client pages.
 *
 * Client calls: label = FASTIX_SYS_* number, MR0..MR5 = the Linux-style arguments, reply
 * MR0 = result or -errno. Every pointer argument must point into the caller's own I/O window
 * (FASTIX_IOWIN_BASE ..), else -EFAULT. A call on an FD that another server owns returns
 * -FASTIX_ESTALEFD with MR1 = the owner (FASTIX_OWNER_*); the caller retries there once.
 */
#ifndef FASTIX_VFS_PROTO_H
#define FASTIX_VFS_PROTO_H

#include <stdint.h>

#include <fastix/config.h>
#include <fastix/vspace.h>

/* Who owns the object behind an FD. */
#define FASTIX_OWNER_NONE  0u
#define FASTIX_OWNER_VFSD  1u
#define FASTIX_OWNER_PROCD 2u
#define FASTIX_OWNER_TTYD  3u
#define FASTIX_OWNER_NETD  4u

/* Kinds of procd objects (work item flags). */
#define FASTIX_OBJ_PIPE     1u
#define FASTIX_OBJ_EVENTFD  2u
#define FASTIX_OBJ_TIMERFD  3u
#define FASTIX_OBJ_SIGNALFD 4u

/* Exported FD table: one 32-bit word per FD (owner << 28 | flags | object index; 0 = closed),
 * written by vfsd with single atomic stores and mapped read-only in procd and ttyd. */
#define FASTIX_FDEXP_OWNER_SHIFT 28
#define FASTIX_FDEXP_NONBLOCK    (1u << 27) /* O_NONBLOCK mirror for TTYD/NETD direct paths */
#define FASTIX_FDEXP_INDEX_MASK  0x07FFFFFFu
#define FASTIX_FDEXP_PAGES \
    ((FASTIX_DEFAULT_NOFILE * sizeof(uint32_t) + FASTIX_PAGE_SIZE - 1u) / FASTIX_PAGE_SIZE)

static inline uint32_t fastix_fdexp_obj(uint32_t owner, uint32_t index)
{
    return (owner << FASTIX_FDEXP_OWNER_SHIFT) | (index & FASTIX_FDEXP_INDEX_MASK);
}

static inline uint32_t fastix_fdexp_owner(uint32_t word)
{
    return word >> FASTIX_FDEXP_OWNER_SHIFT;
}

static inline uint32_t fastix_fdexp_index(uint32_t word)
{
    return word & FASTIX_FDEXP_INDEX_MASK;
}

/* vfsd -> procd server calls (FASTIX_BADGE_SERVER, srvid FASTIX_SRVID_VFSD; rank 30 -> 10). */
#define FASTIX_SRV_VFS_WORK \
    0xE10                               /* MR0 token done (0 = none), MR1 result, MR2..MR5 extra
                                         * -> MR0 next token (0 = queue empty), MR1.. item */
#define FASTIX_SRV_OBJ_RELEASE    0xE11 /* MR0 object index: last OFD reference is gone */
#define FASTIX_SRV_OBJ_SETFL      0xE12 /* MR0 object index, MR1 status flags (O_NONBLOCK) */
#define FASTIX_SRV_INITRAMFS_INFO 0xE13 /* -> MR0 0, MR1 vaddr, MR2 size */
#define FASTIX_SRV_SYS_INFO \
    0xE14 /* -> MR0 0, MR1 free_bytes, MR2 live_frames, MR3 nprocs, MR4 total_ram */
#define FASTIX_SRV_PROC_NEXT 0xE15 /* MR0 after_pid -> MR0 0, MR1 next_pid (0 = none) */
#define FASTIX_SRV_PROC_INFO \
    0xE16 /* MR0 pid -> MR0 0/-ENOENT, MR1 ppid|pgid<<32, MR2 sid|state<<32|threads<<40,
                                         *            MR3 uid|euid<<32, MR4 gid|egid<<32, MR5 vmas|pages<<32 */
#define FASTIX_SRV_PROC_TEXT \
    0xE17 /* MR0 pid, MR1 kind (0=comm,1=exe,2=cmdline), MR2 off
                                         * -> MR0 bytes (<=48) or -errno, MR1..MR6 payload */
#define FASTIX_SRV_PROC_MAP \
    0xE18 /* MR0 pid, MR1 index -> MR0 1 (found) / 0 (end) / -errno,
           *            MR1 start, MR2 end, MR3 prot|flags<<32 */
#define FASTIX_SRV_PCACHE_ALLOC \
    0xE19 /* -> MR0 0/-ENOMEM, MR1 pc_id (1..FASTIX_PCACHE_MAX_FRAMES) */
#define FASTIX_SRV_PCACHE_FREE \
    0xE1A /* MR0 pc_id, MR1 vnode_id (0=none), MR2 page_idx, MR3 unmap_users -> MR0 0/-errno */
#define FASTIX_SRV_PCACHE_INVALIDATE 0xE1B /* MR0 vnode_id, MR1 from_page -> MR0 0 */
#define FASTIX_SRV_PCACHE_WRPROTECT  0xE1C /* MR0 vnode_id, MR1 page_idx -> MR0 0 */
#define FASTIX_SRV_PCACHE_DMA_BEGIN \
    0xE1D /* MR0 pc_id, MR1 is_write -> cache maint + installs cap in FASTIX_CAP_PCACHE_XFER */
#define FASTIX_SRV_PCACHE_DMA_END \
    0xE1E /* MR0 pc_id, MR1 is_write -> deletes xfer cap + invalidates cache after read */

/* FASTIX_SRV_PROC_TEXT kinds. */
#define FASTIX_PTEXT_COMM    0u
#define FASTIX_PTEXT_EXE     1u
#define FASTIX_PTEXT_CMDLINE 2u

/* Work items (reply of FASTIX_SRV_VFS_WORK): MR1 kind, MR2 client slot, MR3 pid, then
 *   NEW:        MR4 parent slot (or NO_PARENT), MR5 1 = leave out FD_CLOEXEC descriptors
 *   INSTALL:    MR4/MR5 object index 0/1 (0 = none), MR6/MR7 their open flags with the
 *               object kind in bits 28..31.
 *   EXEC_LOAD:  path is in FASTIX_VFSD_EXEC_BASE; vfsd writes file bytes there and replies
 *               MR1=0, MR2=size, MR3=mode, MR4=uid, MR5=gid.
 *   MMAP_OPEN:  MR4 fd, MR5 prot, MR6 flags -> MR1 0/-errno, MR2 vnode_id, MR3 may_write
 *   MMAP_CLOSE: MR4 vnode_id, MR5 open_count -> MR1 0
 *   MMAP_FAULT: MR4 vnode_id, MR5 page_idx, MR6 is_write|(is_shared<<1) -> MR1 0/-errno, MR2 pc_id
 *   MSYNC:      MR4 vnode_id, MR5 start_page, MR6 end_page -> MR1 0/-errno */
#define FASTIX_VFSW_NEW        1u /* new client; copy parent's FDs unless parent = NO_PARENT */
#define FASTIX_VFSW_EXEC       2u /* close FD_CLOEXEC descriptors */
#define FASTIX_VFSW_EXIT       3u /* close everything and forget the client */
#define FASTIX_VFSW_INSTALL    4u /* allocate FDs for 1 or 2 procd objects -> fd0, fd1 */
#define FASTIX_VFSW_EXEC_LOAD  5u /* resolve and read executable into FASTIX_VFSD_EXEC_BASE */
#define FASTIX_VFSW_MMAP_OPEN  6u /* validate fd for mmap, pin vnode -> vnode_id, may_write */
#define FASTIX_VFSW_MMAP_CLOSE 7u /* release open_count mmap pins on vnode_id */
#define FASTIX_VFSW_MMAP_FAULT 8u /* fetch/dirty page-cache frame for (vnode_id, page_idx) */
#define FASTIX_VFSW_MSYNC      9u /* flush dirty pages of vnode_id in [start_page, end_page) */
#define FASTIX_VFS_NO_PARENT   0xFFFFFFFFu
#define FASTIX_VFS_KIND_SHIFT  28

/* Test-only client calls (debug/test builds):
 * TEST_STATS drains procd's work queue, then answers MR1..MR5 (clients, OFDs, tmpfs nodes/pages,
 * procfs nodes). TEST_PCACHE_STATS answers MR1..MR5 (live, dirty, evictions, hits, misses). */
#define FASTIX_VFS_TEST_STATS        0xF20
#define FASTIX_VFS_TEST_PCACHE_STATS 0xF21

/* Client slots: one per live (or exiting) process known to vfsd. */
#define FASTIX_VFS_MAX_CLIENTS FASTIX_MAX_PROCS

/* vfsd fixed special regions (above normal user space, below client windows). */
#define FASTIX_VFSD_INITRAMFS_BASE 0x0000100000000000ULL
#define FASTIX_VFSD_INITRAMFS_MAX  (4ULL << 20)
#define FASTIX_VFSD_EXEC_BASE      0x0000100100000000ULL
#define FASTIX_VFSD_EXEC_MAX       (4ULL << 20)
#define FASTIX_VFSD_PCACHE_BASE    0x0000100200000000ULL
#define FASTIX_PCACHE_MAX_FRAMES   32768u /* 128 MB window in vfsd */
/* Page-cache frames RAM-only (tmpfs) pages can never take, so disk I/O always has frames. */
#define FASTIX_PCACHE_DISK_RESERVE 1024u
#define FASTIX_VFSD_PCACHE_SIZE    ((uint64_t)FASTIX_PCACHE_MAX_FRAMES * FASTIX_PAGE_SIZE)

/* vfsd's view of client slot s: I/O windows, then the procinfo page, then the FD export. */
#define FASTIX_VFSD_CLIENT_BASE   0x0000200000000000ULL
#define FASTIX_VFSD_CLIENT_STRIDE 0x0000000008000000ULL /* 128 MB */
#define FASTIX_VFSD_WIN_OFF       0ULL
#define FASTIX_VFSD_INFO_OFF      FASTIX_IOWIN_REGION
#define FASTIX_VFSD_FDEXP_OFF     (FASTIX_IOWIN_REGION + 0x10000ULL)

static inline uint64_t fastix_vfsd_client_addr(uint32_t slot, uint64_t off)
{
    return FASTIX_VFSD_CLIENT_BASE + (uint64_t)slot * FASTIX_VFSD_CLIENT_STRIDE + off;
}

static inline uint64_t fastix_vfsd_pcache_addr(uint32_t pc_id)
{
    return FASTIX_VFSD_PCACHE_BASE + (uint64_t)(pc_id - 1u) * FASTIX_PAGE_SIZE;
}

_Static_assert(FASTIX_VFSD_FDEXP_OFF + FASTIX_FDEXP_PAGES * FASTIX_PAGE_SIZE <=
                   FASTIX_VFSD_CLIENT_STRIDE,
               "vfsd client pages exceed the client stride");
_Static_assert(FASTIX_VSPACE_USER_END <= FASTIX_VFSD_INITRAMFS_BASE,
               "vfsd initramfs overlaps normal process layout");
_Static_assert(FASTIX_VFSD_INITRAMFS_BASE + FASTIX_VFSD_INITRAMFS_MAX <= FASTIX_VFSD_EXEC_BASE,
               "vfsd initramfs overlaps exec buffer");
_Static_assert(FASTIX_VFSD_EXEC_BASE + FASTIX_VFSD_EXEC_MAX <= FASTIX_VFSD_PCACHE_BASE,
               "vfsd exec buffer overlaps page cache");
_Static_assert(FASTIX_VFSD_PCACHE_BASE + FASTIX_VFSD_PCACHE_SIZE <= FASTIX_VFSD_CLIENT_BASE,
               "vfsd page cache overlaps client pages");
_Static_assert(FASTIX_PCACHE_DISK_RESERVE < FASTIX_PCACHE_MAX_FRAMES,
               "page-cache disk reserve leaves no frames for tmpfs");
_Static_assert(FASTIX_VFSD_CLIENT_BASE +
                       (unsigned long long)FASTIX_VFS_MAX_CLIENTS * FASTIX_VFSD_CLIENT_STRIDE <=
                   0x0000800000000000ULL,
               "vfsd client pages exceed 47-bit VA");

#endif /* FASTIX_VFS_PROTO_H */
