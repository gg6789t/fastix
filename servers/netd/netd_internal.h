/*
 * netd_internal.h - helpers shared between netd/main.c (IPC loop, waiter pool,
 * downward calls) and netd/dispatch.c (socket & poll/epoll syscall dispatch).
 */
#ifndef NETD_INTERNAL_H
#define NETD_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/net_proto.h>

#include "unix.h"

void *netd_uptr(uint32_t slot, uint64_t uaddr, size_t len);
struct fastix_net_win *netd_win(uint32_t slot);
uint8_t *netd_win_data(uint32_t slot);
uint32_t netd_read_fdexp(uint32_t slot, int64_t fd);

int64_t netd_dispatch_call(uint64_t label, struct unix_caller *c, const uint64_t a[6],
                           struct unix_park *pk, bool *is_poll, uint32_t *owner,
                           int32_t pair_out[2]);

#endif /* NETD_INTERNAL_H */
