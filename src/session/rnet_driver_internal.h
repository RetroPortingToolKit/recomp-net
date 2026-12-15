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
#endif
