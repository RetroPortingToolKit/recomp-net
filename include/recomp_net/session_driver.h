/* SPDX-License-Identifier: MIT */
#ifndef RNET_SESSION_DRIVER_H
#define RNET_SESSION_DRIVER_H
#include "recomp_net/session.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct RNetSessionDriver RNetSessionDriver;
typedef struct RNetDriverStatus {
    int running, failed, expired, mismatch, desync, phase, profiles;
    rnet_u32 tick, desync_tick, local_hash, remote_hash, gone, silent;
    rnet_u32 rx, tx, profile, transcript;
} RNetDriverStatus;

/* Transfer a started external, delay-sync session to the driver on success.
 * Its transport callbacks must be nonblocking and callable on either thread
 * (serialized). No custom clock, ICE callbacks or reentrant session access.
 * Only the calling simulation thread samples and publishes during admit. */
RNetSessionDriver *rnet_driver_start(RNetSession *session, int backoff);
RNetDriverStatus rnet_driver_status(RNetSessionDriver *driver, rnet_u64 silence_ms);
int rnet_driver_ready(RNetSessionDriver *driver, RNetDriverStatus *out);
int rnet_driver_admit(RNetSessionDriver *driver, rnet_u32 tick);
void rnet_driver_advance(RNetSessionDriver *driver);
/* Stop and return sole ownership, e.g. to an independent rollback driver. */
RNetSession *rnet_driver_detach(RNetSessionDriver *driver);
void rnet_driver_close(RNetSessionDriver *driver);
#ifdef __cplusplus
}
#endif
#endif
