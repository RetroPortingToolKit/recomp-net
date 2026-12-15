/* SPDX-License-Identifier: MIT */
#ifndef RNET_DRIVER_INTERNAL_H
#define RNET_DRIVER_INTERNAL_H
#include "recomp_net/session_driver.h"
typedef struct RNetDriverCounters {
    int full, backoff;
    rnet_u32 tx, awaited;
    rnet_u64 stalled;
} RNetDriverCounters;
int rnet_driver_bind(RNetSession *,RNetDriverCounters *);
RNetDriverStatus rnet_driver_snapshot(RNetSession *,rnet_u64);
/* Direct rollback gives only packet I/O to the worker during a hitch.
 * The session, its clock, callbacks, input rings and rollback state remain
 * exclusively on the simulation thread. */
struct RNetTransport;
void rnet_session_manage_rollback(RNetSession *,rnet_u32 peers);
RNetSessionDriver *rnet_idle_start(struct RNetTransport *, rnet_u32 magic,
                                   rnet_u32 id, const rnet_u8 *hello, int len);
void rnet_idle_stop(RNetSessionDriver **);
void rnet_idle_enter(RNetSessionDriver *);
void rnet_idle_leave(RNetSessionDriver *);
int rnet_idle_recv(RNetSessionDriver *, rnet_u8 *, rnet_u64 *);
int rnet_idle_disconnected(RNetSessionDriver *, const rnet_u64 *, rnet_u32 peers,
                           rnet_u64 timeout, rnet_u64 now);
#endif
