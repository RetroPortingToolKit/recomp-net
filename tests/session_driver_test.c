/* SPDX-License-Identifier: MIT */
/* In-memory host fan-out, no lobby, socket or credentials. Pass "stress"
   to run the ten-minute four-seat stall workload separately. */
#include "recomp_net/session_driver.h"
#include "platform/rnet_platform.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#define CAP 4096
typedef struct Packet { rnet_u64 due; int size; rnet_u8 bytes[1200]; } Packet;
typedef struct Peer {
    unsigned slot, head, count, high, seed, tick, digest;
    RNetSessionDriver *d;
    Packet q[CAP];
} Peer;
static Peer peers[4];
static int seats, loss, delay;
static atomic_flag hub=ATOMIC_FLAG_INIT;
static void lock_hub(void) {while(atomic_flag_test_and_set(&hub)){}}
static void unlock_hub(void) {atomic_flag_clear(&hub);}
static unsigned next(unsigned *seed) {return *seed=*seed*1664525u+1013904223u;}
static int send_msg(void *ctx,const rnet_u8 *buf,size_t len) {
    Peer *from=ctx;
    lock_hub();
    for(int i=0;i<seats;i++) {
        Peer *to=&peers[i];
        if(from==to || (next(&from->seed)>>8)%100u<(unsigned)loss)continue;
        assert(to->count<CAP && len<=1200);
        Packet *p=&to->q[(to->head+to->count++)%CAP];
        if(to->count>to->high)to->high=to->count;
        p->due=rnet_os_monotonic_ms()+delay;
        p->size=(int)len;memcpy(p->bytes,buf,len);
    }
    unlock_hub();
    return (int)len;
}
static int receive_msg(void *ctx,rnet_u8 *buf,size_t cap) {
    Peer *to=ctx;
    int n=0;
    lock_hub();
    Packet *p=&to->q[to->head];
    if(to->count && rnet_os_monotonic_ms()>=p->due) {
        n=p->size;assert((size_t)n<=cap);memcpy(buf,p->bytes,n);
        --to->count;to->head=(to->head+1)%CAP;
    }
    unlock_hub();
    return n;
}
static void sample(rnet_u32 tick,RNetInputSample *out,void *ctx) {
    Peer *p=ctx;out->size=8;out->valid=1;
    for(unsigned i=0;i<8;i++)out->bytes[i]=(rnet_u8)(tick*13+i*5+p->slot);
}
static void publish(rnet_u32 tick,const RNetInputSample *rows,int count,void *ctx) {
    Peer *p=ctx;assert(tick==p->tick);
    for(int i=0;i<count;i++)for(unsigned j=0;j<rows[i].size;j++)
        p->digest=p->digest*33u+rows[i].bytes[j];
}
static RNetDriverStatus status(int i) {return rnet_driver_status(peers[i].d,15000);}
static void start(int n,int latency,int drop) {
    memset(peers,0,sizeof(peers));seats=n;delay=latency;loss=drop;
    for(int i=0;i<n;i++){peers[i].slot=i;peers[i].seed=i+91;}
    for(int i=0;i<n;i++) {
        Peer *p=&peers[i];RNetConfig cfg;rnet_config_init_defaults(&cfg);
        cfg.slot_count=n;cfg.local_slot=i;cfg.session_id=713;cfg.input_delay=6;
        RNetHostVTable host={.sample_local=sample,.publish=publish,.ctx=p};
        RNetSession *s=rnet_session_create(&cfg,&host);assert(s);
        RNetPacketTransport t={p,send_msg,receive_msg,NULL,2};
        assert(!rnet_session_start_external(s,&t));
        p->d=rnet_driver_start(s,1);assert(p->d);
    }
    for(int i=0;i<n;i++){
        RNetDriverStatus st;
        while(!rnet_driver_ready(peers[i].d,&st)) {
            assert(!st.failed && !st.silent && !st.mismatch);
            rnet_os_sleep_micros(1000);
        }
    }
}
static void finish(void) {
    for(int i=0;i<seats;i++)rnet_driver_close(peers[i].d);
}
static int step(int i) {
    Peer *p=&peers[i];RNetDriverStatus st=status(i);
    assert(!st.desync && !st.failed && !st.expired && !st.silent && !st.gone);
    int ok=rnet_driver_admit(p->d,p->tick);assert(ok>=0);
    if(ok){rnet_driver_advance(p->d);p->tick++;}
    return ok;
}
static void play(unsigned ticks,int cap_ms) {
    for(unsigned k=0;k<ticks;k++){
        unsigned target=peers[0].tick+1;
        rnet_u64 begin=rnet_os_monotonic_ms();
        for(;;){
            int done=1;
            for(int i=0;i<seats;i++)if(peers[i].tick<target && !step(i))done=0;
            if(done)break;
            rnet_os_sleep_micros(1000);
        }
        if(cap_ms)assert(rnet_os_monotonic_ms()-begin<(unsigned)cap_ms);
        for(int i=1;i<seats;i++)assert(peers[i].digest==peers[0].digest);
    }
}
static void pause_case(int n,int duration,int capped) {
    start(n,2,0);play(20,0);
    unsigned tx=status(0).tx;
    rnet_u64 start_ms=rnet_os_monotonic_ms();
    for(;;){
        rnet_u64 elapsed=rnet_os_monotonic_ms()-start_ms;
        if(capped && status(0).silent) {
            assert(elapsed>=60000 && elapsed<=80000 && status(n-1).expired);
            printf("expired after %llu ms\n",(unsigned long long)elapsed);finish();return;
        }
        if(elapsed>=(unsigned)duration)break;
        for(int i=0;i<n-1;i++)step(i);
        rnet_os_sleep_micros(2000);
    }
    assert(!capped);
    unsigned sent=status(0).tx-tx;
    if(duration==10000)assert(sent<3000);
    unsigned target=0;
    for(int i=0;i<n;i++)if(peers[i].tick>=target)target=peers[i].tick+1;
    rnet_u64 resumed=rnet_os_monotonic_ms();
    for(;;){
        int done=1;
        for(int i=0;i<n;i++)if(peers[i].tick<target){step(i);done=0;}
        if(done)break;
        rnet_os_sleep_micros(1000);
    }
    unsigned ms=(unsigned)(rnet_os_monotonic_ms()-resumed);
    lock_hub();unsigned peak=peers[n-1].high;unlock_hub();
    printf("%d seats: %d ms pause, sent %u, peak %u, resume %u ms\n",n,duration,sent,peak,ms);
    assert(ms<200 && peak<1024);play(2,200);finish();
}
int main(int argc,char **argv){
    setbuf(stdout,NULL);
    if(argc>1 && !strcmp(argv[1],"stress")){
        start(4,3,0);
        unsigned seed=51;
        rnet_u64 end=rnet_os_monotonic_ms()+600000;
        while(rnet_os_monotonic_ms()<end) {
            int frozen=next(&seed)%4;
            rnet_u64 until=rnet_os_monotonic_ms()+next(&seed)%501;
            while(rnet_os_monotonic_ms()<until) {
                for(int i=0;i<4;i++)if(i!=frozen)step(i);
                rnet_os_sleep_micros(2000);
            }
            unsigned target=0;
            for(int i=0;i<4;i++)if(peers[i].tick>target)target=peers[i].tick;
            for(int i=0;i<4;i++)while(peers[i].tick<target){step(i);rnet_os_sleep_micros(1000);}
            play(6,0);
        }
        printf("stress parity tick %u\n",peers[0].tick);finish();return 0;
    }
    start(2,20,5);play(600,300);finish();puts("600 ticks with 40 ms RTT and 5% loss passed");
    pause_case(2,10000,0);pause_case(2,30000,0);pause_case(4,30000,0);
    pause_case(2,80000,1);
    return 0;
}
