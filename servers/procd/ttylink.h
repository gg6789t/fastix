/*
 * ttylink.h - procd's side of the ttyd link (docs/adr/0013-ttyd.md, AGENTS.md 14.5):
 * spawns ttyd (PID 3, Rank 40), maps each client's I/O window/procinfo/fdexp frames into
 * ttyd's VSpace, delivers async cancel/exit/timer wakes upward, and answers ttyd's downward calls.
 */
#ifndef PROCD_TTYLINK_H
#define PROCD_TTYLINK_H

#include <stdint.h>

#include <sel4/sel4.h>

struct anon_shm;
struct frame;

int ttylink_init(void);
int ttylink_start(void);

seL4_CPtr ttylink_service_ep(void);
int ttylink_mint_vfs_wake(seL4_CPtr vfsd_cnode);

int ttylink_map_client(uint32_t slot, struct anon_shm *win, struct frame *info,
                       struct frame *fdexp);
int ttylink_set_window(uint32_t slot, struct anon_shm *win);
void ttylink_unmap_client(uint32_t slot);

/* Async upward notifications from procd (Rank 10) to ttyd (Rank 40): never blocks. */
void ttylink_cancel_waiter(uint32_t pid, uint32_t tid);
void ttylink_note_proc_exit(uint32_t pid, uint32_t exited_sid);
void ttylink_tick(void);

/* Handles one downward server-control call from ttyd (FASTIX_SRVID_TTYD). */
void ttylink_handle_server_msg(seL4_MessageInfo_t info, unsigned *nret);

#endif /* PROCD_TTYLINK_H */
