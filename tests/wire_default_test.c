/* A session that opts in to nothing must put exactly the bytes on the wire
 * that main (before local rollback, telemetry and TURN existed) put there.
 *
 * Two LAN sessions talk through a relay this test owns, on one thread and one
 * injected clock, so every datagram is recorded in order: link, the legacy
 * startup profile agreement, then admitted ticks with changing inputs. The
 * digest of that transcript was computed by this same file built against
 * recomp-net main a76815b (wire version 3). It must not change unless main's
 * default protocol changes. Uses only API that exists on main. */
#include "recomp_net/recomp_net.h"
#include "recomp_net/startup_profiles.h"
#include "platform/rnet_platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

#define EXPECTED_DIGEST 0x689a9f7714a0188cull
#define TICKS 240u

static rnet_u64 g_now = 5000u;
static rnet_u64 g_digest = 0xcbf29ce484222325ull;
static unsigned g_datagrams[2];
static rnet_u32 g_admitted[2];

static rnet_u64 clock_ms(void *ctx) { (void)ctx; return g_now; }

static void sample(rnet_u32 tick, RNetInputSample *out, void *ctx)
{
    const int slot = (int)(size_t)ctx;
    memset(out, 0, sizeof(*out));
    out->tick = tick;
    out->valid = 1;
    out->size = 4;
    out->bytes[0] = (rnet_u8)(tick * 7u + (unsigned)slot);
    out->bytes[1] = (rnet_u8)((tick / 9u) & 0x0fu);
    out->bytes[2] = (rnet_u8)(slot ? 0x80u : 0x7fu);
    out->bytes[3] = (rnet_u8)(tick >> 3);
}

static void publish(rnet_u32 tick, const RNetInputSample *rows, int n, void *ctx)
{
    (void)tick; (void)rows; (void)n; (void)ctx;
}

static void fold(int direction, const rnet_u8 *bytes, int len)
{
    int i;
    g_digest = (g_digest ^ (rnet_u64)direction) * 0x100000001b3ull;
    g_digest = (g_digest ^ (rnet_u64)(unsigned)len) * 0x100000001b3ull;
    for (i = 0; i < len; ++i)
        g_digest = (g_digest ^ bytes[i]) * 0x100000001b3ull;
}

/* Everything one session sent this step, recorded, then forwarded from the
 * address the other session believes is its peer. */
static void relay(int direction, rnet_socket in, rnet_socket out, const struct sockaddr_in *to)
{
    rnet_u8 buf[2048];
    for (;;) {
        struct sockaddr_in src;
        int would_block = 0;
        int n = rnet_os_recvfrom(in, buf, sizeof(buf), &src, &would_block);
        if (n <= 0) break;
        fold(direction, buf, n);
        ++g_datagrams[direction];
        (void)rnet_os_sendto(out, buf, (size_t)n, to);
    }
}

static rnet_socket open_socket(unsigned port, struct sockaddr_in *addr)
{
    rnet_socket s = rnet_os_socket_create_dgram();
    if (!rnet_os_socket_valid(s) || rnet_os_resolve_sockaddr("127.0.0.1", (rnet_u16)port, addr) != 0 ||
        rnet_os_bind(s, addr) != 0 || rnet_os_set_nonblocking(s) != 0) {
        fprintf(stderr, "FAIL: relay socket on port %u\n", port);
        exit(1);
    }
    return s;
}

int main(void)
{
    const unsigned base = 61100u + ((unsigned)getpid() % 1000u) * 4u;
    RNetSession *s[2];
    RNetProfileCaps caps;
    struct sockaddr_in relay_addr[2], session_addr[2];
    rnet_socket relay_sock[2];
    char bind[2][32], peer[2][32];
    int i, step;

    rnet_os_startup();
    for (i = 0; i < 2; ++i) {
        RNetConfig cfg;
        RNetHostVTable vt;
        rnet_config_init_defaults(&cfg);
        cfg.slot_count = 2;
        cfg.local_slot = (rnet_u8)i;
        cfg.session_id = 0x5157u;
        memset(&vt, 0, sizeof(vt));
        vt.sample_local = sample;
        vt.publish = publish;
        vt.now_ms = clock_ms;
        vt.ctx = (void *)(size_t)i;
        s[i] = rnet_session_create(&cfg, &vt);
        if (!s[i]) { fprintf(stderr, "FAIL: create\n"); return 1; }
        memset(&caps, 0, sizeof(caps));
        caps.cpu_features = 3u; caps.backends = 1u; caps.profiles = 1u; caps.architecture = 1u;
        if (rnet_session_profiles_begin(s[i], 0x600du, &caps) != 0) {
            fprintf(stderr, "FAIL: profiles\n"); return 1;
        }
        relay_sock[i] = open_socket(base + 2u + (unsigned)i, &relay_addr[i]);
        (void)rnet_os_resolve_sockaddr("127.0.0.1", (rnet_u16)(base + (unsigned)i), &session_addr[i]);
        snprintf(bind[i], sizeof(bind[i]), "127.0.0.1:%u", base + (unsigned)i);
        snprintf(peer[i], sizeof(peer[i]), "127.0.0.1:%u", base + 2u + (unsigned)i);
    }
    for (i = 0; i < 2; ++i)
        if (rnet_session_start_lan(s[i], bind[i], peer[i]) != 0) {
            fprintf(stderr, "FAIL: start\n"); return 1;
        }

    /* A step bound in session steps, not time: the injected clock is the
     * only clock the sessions read. */
    for (step = 0; step < 20000 && (g_admitted[0] < TICKS || g_admitted[1] < TICKS); ++step) {
        g_now += 4u;
        for (i = 0; i < 2; ++i) {
            rnet_session_pump(s[i]);
            if (g_admitted[i] < TICKS && rnet_session_is_running(s[i]) &&
                rnet_session_profiles_status(s[i], NULL, NULL) == 1 &&
                rnet_session_try_admit(s[i], g_admitted[i])) {
                rnet_session_advance(s[i]);
                ++g_admitted[i];
            }
            /* Seat i talks to relay i; relay i forwards from the other relay
             * socket, which is the other seat's configured peer. */
            relay(i, relay_sock[i], relay_sock[1 - i], &session_addr[1 - i]);
        }
    }
    printf("wire_default: admitted %u/%u ticks, %u+%u datagrams, digest 0x%016llx\n",
           (unsigned)g_admitted[0], (unsigned)g_admitted[1], g_datagrams[0], g_datagrams[1],
           (unsigned long long)g_digest);
    for (i = 0; i < 2; ++i) {
        rnet_session_destroy(s[i]);
        rnet_os_socket_destroy(&relay_sock[i]);
    }
    if (g_admitted[0] < TICKS || g_admitted[1] < TICKS) {
        fprintf(stderr, "FAIL: the sessions did not admit %u ticks\n", TICKS);
        return 1;
    }
    if (g_digest != EXPECTED_DIGEST) {
        fprintf(stderr, "FAIL: default wire transcript differs from main\n");
        return 1;
    }
    puts("default session wire transcript identical to main");
    return 0;
}
