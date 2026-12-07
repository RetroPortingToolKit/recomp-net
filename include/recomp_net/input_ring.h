#ifndef RECOMP_NET_INPUT_RING_H
#define RECOMP_NET_INPUT_RING_H

#include "recomp_net/input.h"
#include "recomp_net/types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bounded opaque input payload history used by live sessions and offline
 * execution snapshots. Engines own pad encoding; samples retain every byte. */
typedef struct RNetInputRing
{
    RNetInputSample slots[RNET_HISTORY_LENGTH];
} RNetInputRing;

void rnet_ring_clear(RNetInputRing *ring);
void rnet_ring_store(RNetInputRing *ring, const RNetInputSample *sample);
int rnet_ring_get(const RNetInputRing *ring, rnet_u32 tick, RNetInputSample *out);
rnet_u32 rnet_ring_highest_valid(const RNetInputRing *ring);

/* Forget a discarded future after restoring an execution snapshot. Tick order
 * is modulo 2^32; callers keep a history window smaller than 2^31 ticks. */
rnet_u32 rnet_ring_discard_after(RNetInputRing *ring, rnet_u32 tick);

#ifdef __cplusplus
}
#endif

#endif /* RECOMP_NET_INPUT_RING_H */
