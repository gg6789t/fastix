/*
 * netlink.h - procd's side of the netd link (AGENTS.md 6.3 F, 14.5):
 * spawns netd (PID 4, Rank 40), maps each client's I/O window/procinfo/fdexp frames into
 * netd's VSpace, delivers async cancel/exit/timer wakes upward, and answers netd's downward calls.
 */
#ifndef PROCD_NETLINK_H
#define PROCD_NETLINK_H

#include <stdint.h>

#include <sel4/sel4.h>

struct anon_shm;
struct frame;

int netlink_init(void);
int netlink_start(void);

seL4_CPtr netlink_service_ep(void);
int netlink_mint_vfs_wake(seL4_CPtr vfsd_cnode);
int netlink_mint_tty_wake(seL4_CPtr ttyd_cnode);
struct frame *netlink_tty_ready_frame(void);

int netlink_map_client(uint32_t slot, struct anon_shm *win, struct frame *info,
                       struct frame *fdexp);
int netlink_set_window(uint32_t slot, struct anon_shm *win);
void netlink_unmap_client(uint32_t slot);

/* Async upward notifications from procd (Rank 10) to netd (Rank 40): never blocks. */
void netlink_cancel_waiter(uint32_t pid, uint32_t tid);
void netlink_note_proc_exit(uint32_t pid);
void netlink_signal_procd_wake(void);
void netlink_tick(void);

/* Handles one downward server-control call from netd (FASTIX_SRVID_NETD). */
void netlink_handle_server_msg(seL4_MessageInfo_t info, unsigned *nret);

#endif /* PROCD_NETLINK_H */
