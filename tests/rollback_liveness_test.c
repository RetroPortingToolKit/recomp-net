/* SPDX-License-Identifier: MIT */
/* One guest pauses its simulation, another vanishes without BYE. Traffic
 * from the paused peer must neither time out nor hide the missing seat. */
#include "session/rnet_driver_internal.h"
#include "platform/rnet_platform.h"
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>

static void sample(rnet_u32 tick, RNetInputSample *out, void *ctx)
{
    (void)tick; (void)out; (void)ctx;
    abort(); /* No worker may call the host. */
}

static void publish(rnet_u32 tick, const RNetInputSample *rows, int count, void *ctx)
{
    (void)tick; (void)rows; (void)count; (void)ctx;
    abort();
}

int main(void)
{
    RNetSession *s[3];
    char address[3][40];
    RNetHostVTable host = {0};
    host.sample_local = sample;
    host.publish = publish;
    rnet_os_startup();
    for (int i = 0; i < 3; ++i) {
        RNetConfig cfg;
        rnet_config_init_defaults(&cfg);
        cfg.slot_count = 3;
        cfg.local_slot = (rnet_u8)i;
        cfg.session_id = 0x634000u + (unsigned)getpid();
        snprintf(address[i], sizeof(address[i]), "127.0.0.1:%u",
                 32000u + 3u * ((unsigned)getpid() % 5000u) + (unsigned)i);
        s[i] = rnet_session_create(&cfg, &host);
        assert(s[i]);
        rnet_session_manage_rollback(s[i], 7u & ~(1u << i));
        if (i == 0) assert(!rnet_session_start_lan_hub(s[i], address[i]));
        else assert(!rnet_session_start_lan(s[i], address[i], address[0]));
    }
    do {
        for (int i = 0; i < 3; ++i) rnet_session_pump(s[i]);
        rnet_os_sleep_micros(2000);
    } while (!rnet_session_is_running(s[0]) || !rnet_session_is_running(s[1]) ||
             !rnet_session_is_running(s[2]));

    rnet_session_destroy(s[2]);
    rnet_u64 start = rnet_os_monotonic_ms();
    while (rnet_os_monotonic_ms() - start < RNET_ROLLBACK_SILENCE_MS + 1000u) {
        rnet_session_pump(s[0]);
        if (rnet_os_monotonic_ms() - start < RNET_ROLLBACK_SILENCE_MS - 1000u)
            assert(!rnet_session_peer_disconnected(s[0], 3000));
        rnet_os_sleep_micros(5000);
    }
    assert(rnet_session_peer_rx_age_ms(s[0], 1) < 1000);
    assert(rnet_session_peer_disconnected(s[0], 3000));
    assert(!rnet_session_peer_disconnected(s[0], 60000));
    assert(!rnet_session_peer_disconnected(s[0], 0));
    rnet_session_send_bye(s[1]);
    rnet_session_destroy(s[1]);
    rnet_os_sleep_micros(300000);
    assert(rnet_session_peer_disconnected(s[0], 0));
    rnet_session_pump(s[0]);
    assert(rnet_session_peer_gone(s[0], 1));
    rnet_session_destroy(s[0]);
    puts("rollback liveness: paused peer, missing peer and BYE passed");
    return 0;
}
