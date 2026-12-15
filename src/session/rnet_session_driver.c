/* SPDX-License-Identifier: MIT */
#include "recomp_net/session_driver.h"
#include "platform/rnet_platform.h"
#include "rnet_driver_internal.h"
#include <stdlib.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#include <process.h>
#else
#include <pthread.h>
#endif

struct RNetSessionDriver {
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
#ifdef _WIN32
static void take(RNetSessionDriver *d) { AcquireSRWLockExclusive(&d->lock); }
static void give(RNetSessionDriver *d) { ReleaseSRWLockExclusive(&d->lock); }
static void rest(RNetSessionDriver *d) {
    LARGE_INTEGER due;
    due.QuadPart=-10000;
    if (d->timer && SetWaitableTimer(d->timer,&due,0,NULL,NULL,FALSE))
        WaitForSingleObject(d->timer,INFINITE);
    else Sleep(1);
}
static unsigned __stdcall drive(void *arg)
#else
static void take(RNetSessionDriver *d) { pthread_mutex_lock(&d->lock); }
static void give(RNetSessionDriver *d) { pthread_mutex_unlock(&d->lock); }
static void rest(RNetSessionDriver *d) { (void)d; rnet_os_sleep_micros(1000); }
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
        if (elapsed>=60000) {
            d->expired=1;
            give(d);
            fprintf(stderr,"[netplay] no simulation request for 60 seconds, pump stopped\n");
            break;
        }
        int warn=elapsed>=1000 && !d->warned;
        if (warn) d->warned=1;
        rnet_session_pump(d->session);
        int full=d->counters.full;
        int failed=rnet_session_transport_failed(d->session);
        give(d);
        if (warn) fprintf(stderr,"[netplay] simulation idle for one second\n");
        if (failed) break;
        if (!full) rest(d);
    }
    return 0;
}

RNetSessionDriver *rnet_driver_start(RNetSession *s,int backoff) {
    RNetSessionDriver *d=calloc(1,sizeof(*d));
    if (!d) return NULL;
    d->session=s;
    d->counters.backoff=backoff;
    if (!rnet_driver_bind(s,&d->counters)) { free(d);return NULL; }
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
RNetSession *rnet_driver_detach(RNetSessionDriver *d) {
    if (!d) return NULL;
    take(d);d->stopping=1;give(d);
#ifdef _WIN32
    WaitForSingleObject(d->thread,INFINITE);
    CloseHandle(d->thread);
    if (d->timer) CloseHandle(d->timer);
#else
    pthread_join(d->thread,NULL);
    pthread_mutex_destroy(&d->lock);
#endif
    RNetSession *s=d->session;
    rnet_driver_bind(s,NULL);
    free(d);
    return s;
}
void rnet_driver_close(RNetSessionDriver *d) {
    RNetSession *s=rnet_driver_detach(d);
    if (s) { rnet_session_send_bye(s); rnet_session_destroy(s); }
}
