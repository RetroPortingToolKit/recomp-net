/* SPDX-License-Identifier: MIT */
#include "recomp_net/packet_pipe.h"
#include "protocol/rnet_protocol.h"
#include <stdlib.h>
#include <string.h>

int rnet_packet_hub_departure(rnet_u8 *out,size_t capacity,rnet_u32 magic,
                              rnet_u32 session_id,int slot,int slot_count) {
    if(!out || slot_count<2 || slot_count>RNET_MAX_SLOTS || slot<=0 || slot>=slot_count)return -1;
    return rnet_proto_encode_bye(out,capacity,magic,session_id,(rnet_u8)slot);
}

int rnet_packet_source_valid(const rnet_u8 *bytes,size_t size,rnet_u32 magic,
                             rnet_u32 session_id,int source_slot,int slot_count) {
    RNetDecodedPacket packet;
    if(slot_count<2 || slot_count>RNET_MAX_SLOTS || source_slot<0 || source_slot>=slot_count ||
       size>RNET_PACKET_PIPE_MAX || rnet_proto_decode(bytes,size,magic,&packet)!=0 ||
       packet.session_id!=session_id)return 0;
    if(packet.type==RNET_PKT_START || packet.type==RNET_PKT_DELAY_SYNC)return source_slot==0;
    return packet.local_slot==source_slot;
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>

typedef struct PipePacket {rnet_u16 size;rnet_u8 bytes[RNET_PACKET_PIPE_MAX];} PipePacket;
typedef struct PipeQueue {
    PipePacket *rows;
    unsigned first,count,capacity,peak;
} PipeQueue;
struct RNetPacketPipe {
    HANDLE input,output,reader,writer,wake;
    CRITICAL_SECTION lock;
    volatile LONG error;
    rnet_u8 path;
    unsigned limit;
    rnet_u64 failure_ms;
    int writing, in_flight;
    unsigned os_error, lost;
    PipeQueue incoming,outgoing;
    RNetPipeDepth *history;
    unsigned samples, next, thresholds[2];
    rnet_u64 last_period;
};
static void pipe_fail(RNetPacketPipe *p,LONG why,int writing) {
    DWORD os_error=why==RNET_PIPE_IO ? GetLastError() : 0;
    /* CRITICAL_SECTION is recursive when called from the queue operations. */
    EnterCriticalSection(&p->lock);
    if(!p->error) {
        p->failure_ms=GetTickCount64();
        p->writing=writing;p->os_error=os_error;
        InterlockedExchange(&p->error,why);
    }
    LeaveCriticalSection(&p->lock);
    SetEvent(p->wake);
}
RNetPacketPipeStats rnet_packet_pipe_stats(RNetPacketPipe *p) {
    RNetPacketPipeStats stats={0};
    if(!p)return stats;
    EnterCriticalSection(&p->lock);
    stats.peak_in=p->incoming.peak;stats.peak_out=p->outgoing.peak;
    stats.failure_ms=p->failure_ms;stats.writing=p->writing;stats.error=p->error;
    LeaveCriticalSection(&p->lock);
    return stats;
}
size_t rnet_packet_pipe_history(RNetPacketPipe *p,RNetPipeDepth *out,size_t capacity) {
    if(!p || !out || !p->history)return 0;
    EnterCriticalSection(&p->lock);
    size_t n=capacity<p->samples ? capacity : p->samples;
    for(size_t i=0;i<n;i++)out[i]=p->history[(p->next+512-n+i)%512];
    LeaveCriticalSection(&p->lock);
    return n;
}

static void sample_depth(RNetPacketPipe *p,const PipeQueue *q) {
    rnet_u64 now=GetTickCount64();
    unsigned dir=q==&p->outgoing;
    /* Count each upward power-of-two crossing once per period. A queue
       bouncing between zero and one must not evict the last stall. */
    int period=!p->samples || now-p->last_period>=100;
    if(period) {
        p->last_period=now;
        p->thresholds[0]=p->thresholds[1]=0;
    }
    int power=(q->count & (q->count-1))==0;
    if(!period && (!power || q->count<=p->thresholds[dir]))return;
    if(power)p->thresholds[dir]=q->count;
    RNetPipeDepth *row=&p->history[p->next];
    row->ms=now;row->incoming=p->incoming.count;row->outgoing=p->outgoing.count;
    p->next=(p->next+1)%512;
    if(p->samples<512)++p->samples;
}
/* Both producers hold the pipe lock. If a full ring wraps, move its prefix
 * into the new half so its contents remain contiguous from first. */
static void pipe_enqueue(RNetPacketPipe *p,PipeQueue *q,const rnet_u8 *bytes,size_t size) {
    if(q->count==q->capacity) {
        if(q->capacity==p->limit) {pipe_fail(p,RNET_PIPE_OVERFLOW,q==&p->outgoing);return;}
        unsigned next=q->capacity ? q->capacity*2 : RNET_PACKET_PIPE_CAPACITY;
        PipePacket *rows=realloc(q->rows,next*sizeof(*rows));
        if(!rows) {pipe_fail(p,RNET_PIPE_MEMORY,q==&p->outgoing);return;}
        if(q->first)memcpy(rows+q->capacity,rows,q->first*sizeof(*rows));
        q->rows=rows;q->capacity=next;
    }
    PipePacket *packet=&q->rows[(q->first+q->count)%q->capacity];
    packet->size=(rnet_u16)size;
    memcpy(packet->bytes,bytes,size);
    if(++q->count>q->peak)q->peak=q->count;
    if(p->history)sample_depth(p,q);
}
int rnet_packet_pipe_error(const RNetPacketPipe *p) {
    return p ? (int)InterlockedCompareExchange((volatile LONG*)&p->error,0,0):RNET_PIPE_CLOSED;
}
unsigned rnet_packet_pipe_os_error(RNetPacketPipe *p) {
    if(!p)return 0;
    EnterCriticalSection(&p->lock);
    unsigned code=p->os_error;
    LeaveCriticalSection(&p->lock);
    return code;
}
static int pipe_read(RNetPacketPipe *p,void *bytes,DWORD size) {
    rnet_u8 *cursor=bytes;
    while(size && !rnet_packet_pipe_error(p)) {
        DWORD got=0;
        if(!ReadFile(p->input,cursor,size,&got,NULL) || !got) {
            pipe_fail(p,RNET_PIPE_IO,0);return 0;
        }
        cursor+=got;size-=got;
    }
    return size==0;
}
static int pipe_write(RNetPacketPipe *p,const void *bytes,DWORD size) {
    const rnet_u8 *cursor=bytes;
    while(size && !rnet_packet_pipe_error(p)) {
        DWORD sent=0;
        if(!WriteFile(p->output,cursor,size,&sent,NULL) || !sent) {
            pipe_fail(p,RNET_PIPE_IO,1);return 0;
        }
        cursor+=sent;size-=sent;
    }
    return size==0;
}
static unsigned __stdcall pipe_reader(void *user) {
    RNetPacketPipe *p=user;
    while(!rnet_packet_pipe_error(p)) {
        rnet_u8 header[8];PipePacket packet;
        if(!pipe_read(p,header,sizeof(header)))break;
        packet.size=(rnet_u16)(((rnet_u16)header[4]<<8)|header[5]);
        /* Private bridge metadata, never accepted from network payloads. */
        if(p->history && !memcmp(header,"RNP1",4) && packet.size==1 &&
           header[6]==1 && !header[7]) {
            if(!pipe_read(p,packet.bytes,1))break;
            if(packet.bytes[0]>=RNET_MAX_SLOTS) {pipe_fail(p,RNET_PIPE_FRAME,0);break;}
            EnterCriticalSection(&p->lock);
            p->lost |= 1u << packet.bytes[0];
            LeaveCriticalSection(&p->lock);
            continue;
        }
        if(memcmp(header,"RNP1",4) || header[6] || header[7] || !packet.size ||
           packet.size>RNET_PACKET_PIPE_MAX) {pipe_fail(p,RNET_PIPE_FRAME,0);break;}
        if(!pipe_read(p,packet.bytes,packet.size))break;
        EnterCriticalSection(&p->lock);
        pipe_enqueue(p,&p->incoming,packet.bytes,packet.size);
        LeaveCriticalSection(&p->lock);
    }
    return 0;
}
static unsigned __stdcall pipe_writer(void *user) {
    RNetPacketPipe *p=user;
    while(!rnet_packet_pipe_error(p)) {
        PipePacket packet;int have=0;
        EnterCriticalSection(&p->lock);
        if(p->outgoing.count) {
            const PipePacket *from=&p->outgoing.rows[p->outgoing.first];
            packet.size=from->size;memcpy(packet.bytes,from->bytes,packet.size ? packet.size : 1);have=1;p->in_flight=1;
            p->outgoing.first=(p->outgoing.first+1)%p->outgoing.capacity;--p->outgoing.count;
        }
        LeaveCriticalSection(&p->lock);
        if(!have) {WaitForSingleObject(p->wake,INFINITE);continue;}
        const rnet_u8 local=(packet.size==0);
        if(local)packet.size=1;
        const rnet_u8 header[8]={'R','N','P','1',(rnet_u8)(packet.size>>8),(rnet_u8)packet.size,local,0};
        int sent=pipe_write(p,header,sizeof(header)) && pipe_write(p,packet.bytes,packet.size);
        EnterCriticalSection(&p->lock);p->in_flight=0;LeaveCriticalSection(&p->lock);
        if(!sent)break;
    }
    return 0;
}
static void pipe_join(HANDLE thread) {
    if(!thread)return;
    /* Cancellation may race the start of the next synchronous IO call. Keep
     * requesting cancellation until this owned worker exits; no kill cutoff. */
    while(WaitForSingleObject(thread,0)==WAIT_TIMEOUT) {
        CancelSynchronousIo(thread);WaitForSingleObject(thread,10);
    }
    CloseHandle(thread);
}
static void pipe_destroy(RNetPacketPipe *p,int close_handles) {
    pipe_fail(p,RNET_PIPE_CLOSED,0);
    pipe_join(p->reader);pipe_join(p->writer);
    if(close_handles) {CloseHandle(p->input);CloseHandle(p->output);}
    free(p->history);free(p->incoming.rows);free(p->outgoing.rows);
    CloseHandle(p->wake);DeleteCriticalSection(&p->lock);free(p);
}
int rnet_packet_pipe_available(void) {return 1;}
static RNetPacketPipe *pipe_open(uintptr_t input,uintptr_t output,rnet_u8 path,unsigned limit) {
    HANDLE in=(HANDLE)input,out=(HANDLE)output;
    if(!in || !out || in==out || in==INVALID_HANDLE_VALUE || out==INVALID_HANDLE_VALUE || path>3 ||
       GetFileType(in)!=FILE_TYPE_PIPE || GetFileType(out)!=FILE_TYPE_PIPE)return NULL;
    RNetPacketPipe *p=calloc(1,sizeof(*p));if(!p)return NULL;
    p->limit=limit;
    p->input=in;p->output=out;p->path=path;InitializeCriticalSection(&p->lock);
    p->wake=CreateEventW(NULL,FALSE,FALSE,NULL);
    if(!p->wake) {DeleteCriticalSection(&p->lock);free(p);return NULL;}
    if(limit>RNET_PACKET_PIPE_CAPACITY) {
        p->history=calloc(512,sizeof(*p->history));
        if(!p->history) {pipe_destroy(p,0);return NULL;}
    }
    p->reader=(HANDLE)_beginthreadex(NULL,0,pipe_reader,p,0,NULL);
    if(p->reader)p->writer=(HANDLE)_beginthreadex(NULL,0,pipe_writer,p,0,NULL);
    if(!p->reader || !p->writer) {pipe_destroy(p,0);return NULL;}
    if(!SetHandleInformation(in,HANDLE_FLAG_INHERIT,0) || !SetHandleInformation(out,HANDLE_FLAG_INHERIT,0)) {
        pipe_destroy(p,0);return NULL;
    }
    return p;
}
RNetPacketPipe *rnet_packet_pipe_open(uintptr_t in,uintptr_t out,rnet_u8 path) {
    return pipe_open(in,out,path,RNET_PACKET_PIPE_CAPACITY);
}
RNetPacketPipe *rnet_packet_pipe_open_buffered(uintptr_t in,uintptr_t out,rnet_u8 path) {
    return pipe_open(in,out,path,65536u);
}
void rnet_packet_pipe_close(RNetPacketPipe *p) {
    if(!p)return;
    if(p->history) {
        /* An empty queue does not mean the writer has finished the last frame. */
        rnet_u64 start=GetTickCount64();
        do {
            EnterCriticalSection(&p->lock);
            int busy=p->outgoing.count || p->in_flight;
            LeaveCriticalSection(&p->lock);
            if(!busy || rnet_packet_pipe_error(p))break;
            Sleep(1);
        } while(GetTickCount64()-start<250);
    }
    pipe_destroy(p,1);
}
static int drainable(RNetPacketPipe *p,int error) {
    return p->history && (error==RNET_PIPE_IO || error==RNET_PIPE_CLOSED);
}
int rnet_packet_pipe_send(RNetPacketPipe *p,const rnet_u8 *bytes,size_t size) {
    if(!p || rnet_packet_pipe_error(p))return -1;
    if(!bytes || !size || size>RNET_PACKET_PIPE_MAX) {pipe_fail(p,RNET_PIPE_FRAME,1);return -1;}
    EnterCriticalSection(&p->lock);
    pipe_enqueue(p,&p->outgoing,bytes,size);
    LeaveCriticalSection(&p->lock);SetEvent(p->wake);
    return rnet_packet_pipe_error(p)?-1:(int)size;
}
int rnet_packet_pipe_link_lost(RNetPacketPipe *p,rnet_u8 slot) {
    if(!p || !p->history || slot>=RNET_MAX_SLOTS)return -1;
    EnterCriticalSection(&p->lock);
    pipe_enqueue(p,&p->outgoing,&slot,1);
    if(!p->error) {
        PipeQueue *q=&p->outgoing;
        /* Zero size is reserved inside the writer queue for this signal. */
        q->rows[(q->first+q->count-1)%q->capacity].size=0;
    }
    LeaveCriticalSection(&p->lock);
    SetEvent(p->wake);
    return rnet_packet_pipe_error(p) ? -1 : 0;
}
unsigned rnet_packet_pipe_lost_mask(RNetPacketPipe *p) {
    if(!p)return 0;
    EnterCriticalSection(&p->lock);
    unsigned mask=p->lost;
    LeaveCriticalSection(&p->lock);
    return mask;
}
int rnet_packet_pipe_recv(RNetPacketPipe *p,rnet_u8 *bytes,size_t capacity) {
    if(!p)return -1;
    int result=0;
    EnterCriticalSection(&p->lock);
    int error=rnet_packet_pipe_error(p);
    if(error)result=-1;
    if(p->incoming.count && (!error || drainable(p,error))) {
        const PipePacket *packet=&p->incoming.rows[p->incoming.first];
        if(!bytes || capacity<packet->size) {
            pipe_fail(p,RNET_PIPE_FRAME,0);result=-1;
        } else {
            memcpy(bytes,packet->bytes,packet->size);result=packet->size;
            p->incoming.first=(p->incoming.first+1)%p->incoming.capacity;--p->incoming.count;
        }
    }
    LeaveCriticalSection(&p->lock);
    return result;
}
#else
int rnet_packet_pipe_available(void) {return 0;}
int rnet_packet_pipe_link_lost(RNetPacketPipe *p,rnet_u8 slot) {(void)p;(void)slot;return -1;}
unsigned rnet_packet_pipe_lost_mask(RNetPacketPipe *p) {(void)p;return 0;}
unsigned rnet_packet_pipe_os_error(RNetPacketPipe *p) {(void)p;return 0;}
size_t rnet_packet_pipe_history(RNetPacketPipe *p,RNetPipeDepth *out,size_t capacity) {
    (void)p;(void)out;(void)capacity;return 0;
}
RNetPacketPipe *rnet_packet_pipe_open(uintptr_t in,uintptr_t out,rnet_u8 path) {
    (void)in;(void)out;(void)path;return NULL;
}
RNetPacketPipe *rnet_packet_pipe_open_buffered(uintptr_t in,uintptr_t out,rnet_u8 path) {
    return rnet_packet_pipe_open(in,out,path);
}
RNetPacketPipeStats rnet_packet_pipe_stats(RNetPacketPipe *p) {
    RNetPacketPipeStats stats={0};(void)p;return stats;
}
void rnet_packet_pipe_close(RNetPacketPipe *p) {(void)p;}
int rnet_packet_pipe_error(const RNetPacketPipe *p) {(void)p;return RNET_PIPE_CLOSED;}
int rnet_packet_pipe_send(RNetPacketPipe *p,const rnet_u8 *b,size_t n) {(void)p;(void)b;(void)n;return -1;}
int rnet_packet_pipe_recv(RNetPacketPipe *p,rnet_u8 *b,size_t n) {(void)p;(void)b;(void)n;return -1;}
#endif
static int send_packet(void *p,const rnet_u8 *b,size_t n) {return rnet_packet_pipe_send(p,b,n);}
static int recv_packet(void *p,rnet_u8 *b,size_t n) {return rnet_packet_pipe_recv(p,b,n);}
static int pump_pipe(void *ctx) {
    int error=rnet_packet_pipe_error(ctx);
#ifdef _WIN32
    /* recv must observe queued BYEs before external_failed is latched. */
    if(ctx && drainable(ctx,error))return 0;
#endif
    return error ? -1 : 0;
}
RNetPacketTransport rnet_packet_pipe_transport(RNetPacketPipe *p) {
    RNetPacketTransport transport={p,send_packet,recv_packet,pump_pipe,0};
#ifdef _WIN32
    if(p)transport.path=p->path;
#endif
    return transport;
}

const char *rnet_packet_pipe_os_reason(unsigned error) {
    return (error==109 || error==232 || error==233) ? "peer closed" :
           error ? "system error" : "no system error";
}
