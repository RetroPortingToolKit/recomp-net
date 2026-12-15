/* SPDX-License-Identifier: MIT */
#include "recomp_net/session_driver.h"
#include "platform/rnet_platform.h"
#include "rnet_driver_internal.h"
#include "transport/rnet_transport.h"
#include "protocol/rnet_protocol.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#include <process.h>
#else
#include <pthread.h>
#endif

enum { IDLE_QUEUE = 2048, HELLO_MS = 250, HANDOFF_MS = 100,
       SIMULATION_DEADLINE_MS = 60000 };

typedef struct {
    int len;
    rnet_u64 received;
    rnet_u8 bytes[RNET_MAX_PACKET];
} IdlePacket;

typedef struct {
    RNetTransport *transport;
    rnet_u32 magic, id, gone;
    rnet_u64 started, sent, heard[RNET_MAX_SLOTS];
    int foreground, head, count, dropped, hello_len;
    rnet_u8 hello[RNET_MAX_PACKET];
    IdlePacket queue[IDLE_QUEUE];
} IdleIO;

struct RNetSessionDriver {
    IdleIO *io;
    RNetSession *session;
    RNetDriverCounters counters;
    rnet_u64 last_request;
    int stopping, expired, warned;
#ifdef _WIN32
    SRWLOCK lock;
    HANDLE thread, timer;
#else
    pthread_mutex_t lock;
    pthread_t thread;
#endif
};
/* Called with the worker lock held and only outside a foreground pump or
 * transmit. Forward hub traffic even when the host simulation is stopped.
 * HELLO is the existing load-barrier heartbeat, never a predicted input. */
static void idle_poll(IdleIO *io, rnet_u64 now)
{
    if (now - io->sent >= HELLO_MS) {
        rnet_transport_send(io->transport, io->hello, (size_t)io->hello_len);
        io->sent = now;
    }
    for (int i = 0; i < 64; ++i) {
        RNetDecodedPacket pkt;
        rnet_u8 buf[RNET_MAX_PACKET];
        int n = rnet_transport_recv(io->transport, buf, sizeof(buf));
        if (n <= 0) break;
        if (rnet_proto_decode(buf, (size_t)n, io->magic, &pkt) || pkt.session_id != io->id)
            continue;
        int from = pkt.type == RNET_PKT_START ? 0 :
                   pkt.type == RNET_PKT_DELAY_SYNC ? -1 : (int)pkt.local_slot;
        if (from >= 0 && from < RNET_MAX_SLOTS) {
            io->heard[from] = now;
            if (pkt.type == RNET_PKT_BYE) io->gone |= 1u << from;
        }
        /* UDP loss is recoverable. Keep recent packets and a separate BYE
         * latch so losing an old queue entry cannot hide a departure. */
        if (io->count == IDLE_QUEUE) {
            io->head = (io->head + 1) % IDLE_QUEUE;
            --io->count;
            ++io->dropped;
        }
        IdlePacket *packet = &io->queue[(io->head + io->count++) % IDLE_QUEUE];
        packet->received = now;
        packet->len = n;
        memcpy(packet->bytes, buf, (size_t)n);
    }
}

#ifdef _WIN32
static void take(RNetSessionDriver *d) { AcquireSRWLockExclusive(&d->lock); }
static void give(RNetSessionDriver *d) { ReleaseSRWLockExclusive(&d->lock); }
static void rest(RNetSessionDriver *d, unsigned ms) {
    LARGE_INTEGER due;
    due.QuadPart=-(LONGLONG)ms * 10000;
    if (d->timer && SetWaitableTimer(d->timer,&due,0,NULL,NULL,FALSE))
        WaitForSingleObject(d->timer,INFINITE);
    else Sleep(ms);
}
static unsigned __stdcall drive(void *arg)
#else
static void take(RNetSessionDriver *d) { pthread_mutex_lock(&d->lock); }
static void give(RNetSessionDriver *d) { pthread_mutex_unlock(&d->lock); }
static void rest(RNetSessionDriver *d, unsigned ms) { (void)d; rnet_os_sleep_micros(1000u * ms); }
static void *drive(void *arg)
#endif
{
    RNetSessionDriver *d=arg;
    for (;;) {
        take(d);
        if (d->stopping) { give(d); break; }
        /* Startup is guarded by the caller's negotiation watchdog. Arm the
         * simulation deadline only after ready has handed the match over. */
        rnet_u64 elapsed=d->last_request ? rnet_os_monotonic_ms()-d->last_request : 0;
        if (d->io && (d->io->foreground || elapsed < HANDOFF_MS)) {
            give(d);
            rest(d, 10);
            continue;
        }
        if (elapsed>=SIMULATION_DEADLINE_MS) {
            d->expired=1;
            give(d);
            fprintf(stderr,"[netplay] no simulation request for 60 seconds, pump stopped\n");
            break;
        }
        if (d->io) {
            idle_poll(d->io, rnet_os_monotonic_ms());
            give(d);
            rest(d, 1);
            continue;
        }
        int warn=elapsed>=1000 && !d->warned;
        if (warn) d->warned=1;
        rnet_session_pump(d->session);
        int full=d->counters.full;
        int failed=rnet_session_transport_failed(d->session);
        give(d);
        if (warn) fprintf(stderr,"[netplay] simulation idle for one second\n");
        if (failed) break;
        if (!full) rest(d, 1);
    }
    return 0;
}

static RNetSessionDriver *launch(RNetSessionDriver *d) {
#ifdef _WIN32
    InitializeSRWLock(&d->lock);
    d->timer=CreateWaitableTimerExW(NULL,NULL,2 /* HIGH_RESOLUTION */,TIMER_ALL_ACCESS);
    d->thread=(HANDLE)_beginthreadex(NULL,0,drive,d,0,NULL);
    if (d->thread) return d;
    if (d->timer) CloseHandle(d->timer);
#else
    if (!pthread_mutex_init(&d->lock,NULL)) {
        if (!pthread_create(&d->thread,NULL,drive,d)) return d;
        pthread_mutex_destroy(&d->lock);
    }
#endif
    return NULL;
}

RNetSessionDriver *rnet_driver_start(RNetSession *s,int backoff) {
    RNetSessionDriver *d=calloc(1,sizeof(*d));
    if (!d) return NULL;
    d->session=s;
    d->counters.backoff=backoff;
    if (!rnet_driver_bind(s,&d->counters)) { free(d);return NULL; }
    if (launch(d)) return d;
    rnet_driver_bind(s,NULL);
    free(d);
    return NULL;
}

RNetDriverStatus rnet_driver_status(RNetSessionDriver *d,rnet_u64 silence_ms) {
    take(d);
    RNetDriverStatus status=rnet_driver_snapshot(d->session,silence_ms);
    status.expired=d->expired;
    give(d);
    return status;
}

int rnet_driver_ready(RNetSessionDriver *d,RNetDriverStatus *out) {
    take(d);
    *out=rnet_driver_snapshot(d->session,15000);
    out->expired=d->expired;
    int ready=out->running && out->profiles>0;
    if (ready && !d->last_request) d->last_request=rnet_os_monotonic_ms();
    give(d);
    return ready;
}

int rnet_driver_admit(RNetSessionDriver *d,rnet_u32 tick) {
    take(d);
    if (d->expired) { give(d);return -1; }
    rnet_u64 now=rnet_os_monotonic_ms(),elapsed=d->warned ? now-d->last_request : 0;
    d->warned=0;
    d->last_request=now;
    rnet_session_pump(d->session);
    give(d);
    if (elapsed) fprintf(stderr,"[netplay] simulation resumed after %llu ms\n",(unsigned long long)elapsed);
    take(d);
    int result=rnet_session_try_admit(d->session,tick);
    give(d);
    return result;
}
void rnet_driver_advance(RNetSessionDriver *d) {
    take(d);
    rnet_session_advance(d->session);
    give(d);
}
static void join_driver(RNetSessionDriver *d) {
    take(d);d->stopping=1;give(d);
#ifdef _WIN32
    WaitForSingleObject(d->thread,INFINITE);
    CloseHandle(d->thread);
    if (d->timer) CloseHandle(d->timer);
#else
    pthread_join(d->thread,NULL);
    pthread_mutex_destroy(&d->lock);
#endif
}

RNetSession *rnet_driver_detach(RNetSessionDriver *d) {
    if (!d) return NULL;
    join_driver(d);
    RNetSession *s=d->session;
    rnet_driver_bind(s,NULL);
    free(d);
    return s;
}
void rnet_driver_close(RNetSessionDriver *d) {
    RNetSession *s=rnet_driver_detach(d);
    if (s) { rnet_session_send_bye(s); rnet_session_destroy(s); }
}

RNetSessionDriver *rnet_idle_start(RNetTransport *transport, rnet_u32 magic,
                                   rnet_u32 id, const rnet_u8 *hello, int len)
{
    if (len <= 0 || len > RNET_MAX_PACKET) return NULL;
    RNetSessionDriver *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    IdleIO *io = d->io = calloc(1, sizeof(*io));
    if (io) {
        io->transport = transport;
        io->magic = magic;
        io->id = id;
        io->started = d->last_request = rnet_os_monotonic_ms();
        memcpy(io->hello, hello, (size_t)len);
        io->hello_len = len;
        if (launch(d)) return d;
    }
    free(io);
    free(d);
    return NULL;
}

void rnet_idle_stop(RNetSessionDriver **ptr)
{
    RNetSessionDriver *d = *ptr;
    if (!d) return;
    join_driver(d);
    if (d->io->dropped)
        fprintf(stderr,"recomp-net: dropped %d queued rollback packets during stalls\n", d->io->dropped);
    free(d->io);
    free(d);
    *ptr = NULL;
}

/* Claim the transport, then release the lock before any game callback.
 * Foreground calls may nest (e.g. a pump replying to an incoming packet). */
void rnet_idle_enter(RNetSessionDriver *d)
{
    if (!d) return;
    take(d);
    ++d->io->foreground;
    give(d);
}

void rnet_idle_leave(RNetSessionDriver *d)
{
    if (!d) return;
    take(d);
    if (!--d->io->foreground) d->last_request = rnet_os_monotonic_ms();
    give(d);
}

/* Only called by the foreground owner. */
int rnet_idle_recv(RNetSessionDriver *d, rnet_u8 *buf, rnet_u64 *received)
{
    IdleIO *io = d->io;
    if (!io->count) return 0;
    IdlePacket *packet = &io->queue[io->head];
    io->head = (io->head + 1) % IDLE_QUEUE;
    --io->count;
    memcpy(buf, packet->bytes, (size_t)packet->len);
    *received = packet->received;
    return packet->len;
}

int rnet_idle_disconnected(RNetSessionDriver *d, const rnet_u64 *rx, rnet_u32 peers,
                           rnet_u64 timeout, rnet_u64 now)
{
    take(d);
    IdleIO *io = d->io;
    int lost = (io->gone & peers) != 0;
    if (timeout) {
        if (timeout < RNET_ROLLBACK_SILENCE_MS) timeout = RNET_ROLLBACK_SILENCE_MS;
        if (d->expired) lost = 1;
        for (int i = 0; i < RNET_MAX_SLOTS; ++i) {
            if (!(peers & (1u << i))) continue;
            rnet_u64 last = rx[i] > io->heard[i] ? rx[i] : io->heard[i];
            if (last < io->started) last = io->started;
            if (now > last && now - last >= timeout) lost = 1;
        }
    }
    give(d);
    return lost;
}
