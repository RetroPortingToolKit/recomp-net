/* Opt-ins added with local rollback stay off by default.
 *
 * A driver started without options allocates no telemetry (and so no ring),
 * reports nothing, and does not turn on its session's path echo. TELEMETRY
 * keeps counters only; TELEMETRY_RING retains rows; options survive start's
 * cold reset and cannot change once started. The local driver keeps counters
 * without a ring unless its config asks for rows. */
#include "recomp_net/recomp_net.h"
#include "recomp_net/rb_driver.h"
#include "recomp_net/local_rollback.h"
#include "recomp_net/telemetry.h"

#include <stdio.h>
#include <string.h>

static int failures;
static void check(int ok, const char *why)
{
    if (!ok) { fprintf(stderr, "FAIL: %s\n", why); ++failures; }
}

static uint64_t g_now = 1000u;
static int snap_save(void *c, uint32_t t) { (void)c; (void)t; return 1; }
static int snap_load(void *c, uint32_t t) { (void)c; (void)t; return 1; }
static int snap_has(void *c, uint32_t t) { (void)c; (void)t; return 1; }
static int snap_oldest(void *c, uint32_t *o) { (void)c; *o = 0u; return 1; }
static void snap_drop_after(void *c, uint32_t t) { (void)c; (void)t; }
static void publish(void *c, uint32_t t, const RNetRbFrame *r, int n, int replay)
{ (void)c; (void)t; (void)r; (void)n; (void)replay; }
static int run_tick(void *c, uint32_t t) { (void)c; (void)t; return 1; }
static void resim(void *c) { (void)c; }
static uint32_t digest_master(void *c) { (void)c; return 1u; }
static void digest_parts(void *c, RNetRbDigestParts *out) { (void)c; memset(out, 0, sizeof(*out)); }
static void decode_sample(void *c, int slot, const RNetInputSample *in, RNetRbFrame *out)
{ (void)c; (void)slot; (void)in; memset(out, 0, sizeof(*out)); }
static void neutral_row(void *c, int slot, RNetRbFrame *out) { (void)c; (void)slot; memset(out, 0, sizeof(*out)); }
static void request_return(void *c) { (void)c; }
static uint32_t now_ms(void *c) { (void)c; return (uint32_t)g_now; }

static void session_sample(rnet_u32 t, RNetInputSample *out, void *c)
{ (void)c; memset(out, 0, sizeof(*out)); out->tick = t; out->valid = 1; }
static void session_publish(rnet_u32 t, const RNetInputSample *in, int n, void *c)
{ (void)t; (void)in; (void)n; (void)c; }

static int start(RNetRbDriver *d, RNetSession **s)
{
    static int local = 0, slots = 2, delay = 2;
    RNetRbDriverConfig cfg;
    RNetRbHost host;
    memset(&cfg, 0, sizeof(cfg));
    cfg.session = s;
    cfg.local_slot = &local;
    cfg.slot_count = &slots;
    cfg.input_delay = &delay;
    cfg.replay_mode = RNET_RB_REPLAY_INLINE;
    cfg.snap_depth = 16;
    cfg.log_prefix = "driver_defaults";
    memset(&host, 0, sizeof(host));
    host.snap_save = snap_save; host.snap_load = snap_load; host.snap_has = snap_has;
    host.snap_oldest = snap_oldest; host.snap_drop_after = snap_drop_after;
    host.publish = publish; host.run_tick = run_tick;
    host.resim_begin = resim; host.resim_end = resim;
    host.digest_master = digest_master; host.digest_parts = digest_parts;
    host.decode_sample = decode_sample; host.neutral_row = neutral_row;
    host.request_return_to_lobby = request_return; host.now_ms = now_ms;
    return rnet_rb_driver_start(d, &cfg, &host);
}

static RNetSession *make_session(int local_inputs)
{
    RNetConfig cfg;
    RNetHostVTable vt;
    RNetSession *s;
    rnet_config_init_defaults(&cfg);
    cfg.slot_count = 2;
    memset(&vt, 0, sizeof(vt));
    vt.sample_local = session_sample;
    vt.publish = session_publish;
    s = rnet_session_create(&cfg, &vt);
    if (s && local_inputs) (void)rnet_session_enable_local_inputs(s);
    return s;
}

static void episode_driver(void)
{
    RNetSession *s = make_session(0);
    RNetRbDriver *d = rnet_rb_driver_create();
    char report[64];
    check(s && d, "create");
    if (!s || !d) return;
    check(rnet_rb_driver_options(d) == 0u, "no options by default");
    check(start(d, &s) == 1, "default start");
    check(rnet_rb_driver_telemetry(d) == NULL, "default start allocates no telemetry");
    check(rnet_rb_driver_report(d, report, sizeof(report)) == 0u, "default driver reports nothing");
    check(!rnet_session_telemetry_enabled(s), "default driver leaves the path echo off");
    check(rnet_rb_driver_set_options(d, RNET_RB_DRIVER_TELEMETRY) == -1, "options refused once started");
    rnet_rb_driver_shutdown(d);
    rnet_session_destroy(s);

    s = make_session(0);
    check(rnet_rb_driver_set_options(d, RNET_RB_DRIVER_TELEMETRY_RING) == -1, "ring requires telemetry");
    check(rnet_rb_driver_set_options(d, 1u << 7) == -1, "unknown option refused");
    check(rnet_rb_driver_set_options(d, RNET_RB_DRIVER_TELEMETRY) == 0, "telemetry opt-in");
    check(start(d, &s) == 1, "telemetry start");
    check(rnet_rb_driver_telemetry(d) != NULL &&
          rnet_telemetry_capacity(rnet_rb_driver_telemetry(d)) == 0u,
          "telemetry without the ring keeps counters only");
    check(rnet_rb_driver_report(d, NULL, 0) > 0u, "telemetry driver reports");
    check(rnet_session_telemetry_enabled(s), "telemetry enables the path echo");
    rnet_rb_driver_shutdown(d);
    rnet_session_destroy(s);

    s = make_session(0);
    check(rnet_rb_driver_set_options(d, RNET_RB_DRIVER_TELEMETRY | RNET_RB_DRIVER_TELEMETRY_RING) == 0,
          "ring opt-in");
    check(start(d, &s) == 1, "ring start");
    check(rnet_telemetry_capacity(rnet_rb_driver_telemetry(d)) == RNET_TELEMETRY_TICKS,
          "the ring is retained only on request");
    rnet_rb_driver_shutdown(d);
    rnet_session_destroy(s);

    s = make_session(0);
    check(start(d, &s) == 1 && rnet_rb_driver_options(d) ==
          (RNET_RB_DRIVER_TELEMETRY | RNET_RB_DRIVER_TELEMETRY_RING), "options survive the cold reset");
    rnet_rb_driver_destroy(d);
    rnet_session_destroy(s);
}

static int l_save(void *c, rnet_u32 t) { (void)c; (void)t; return 1; }
static int l_load(void *c, rnet_u32 t) { (void)c; (void)t; return 1; }
static void l_drop(void *c, rnet_u32 t) { (void)c; (void)t; }
static void l_publish(void *c, rnet_u32 t, const RNetInputSample *r, int n, int replay)
{ (void)c; (void)t; (void)r; (void)n; (void)replay; }
static rnet_u32 l_digest(void *c) { (void)c; return 1u; }
static rnet_u64 l_now(void *c) { (void)c; return g_now * 1000u; }
static void l_resim(void *c) { (void)c; }
static void l_neutral(void *c, int seat, RNetInputSample *out) { (void)c; (void)seat; memset(out, 0, sizeof(*out)); }

static void local_driver(void)
{
    RNetSession *s = make_session(1);
    RNetLocalConfig cfg;
    RNetLocalHost host;
    RNetLocalDriver *d;
    memset(&cfg, 0, sizeof(cfg));
    memset(&host, 0, sizeof(host));
    cfg.session = s; cfg.seats = 2; cfg.local_seat = 0; cfg.row_size = 4;
    cfg.delay = 1; cfg.rollback_depth = 8; cfg.tick_us = 16667;
    host.save = l_save; host.load = l_load; host.drop_after = l_drop;
    host.publish = l_publish; host.digest = l_digest; host.now_us = l_now;
    host.resim_begin = l_resim; host.resim_end = l_resim; host.neutral = l_neutral;
    d = rnet_local_create(&cfg, &host);
    check(d != NULL, "local create");
    if (d) {
        check(rnet_telemetry_capacity(rnet_local_telemetry(d)) == 0u,
              "the local driver keeps counters without a ring by default");
        check(rnet_local_report(d, NULL, 0) > 0u, "the local report works without a ring");
        rnet_local_destroy(d);
    }
    rnet_session_destroy(s);
    s = make_session(1);
    cfg.session = s; cfg.telemetry_ticks = 600u;
    d = rnet_local_create(&cfg, &host);
    check(d && rnet_telemetry_capacity(rnet_local_telemetry(d)) == 600u, "local rows on request");
    if (d) rnet_local_destroy(d);
    rnet_session_destroy(s);
}

int main(void)
{
    episode_driver();
    local_driver();
    if (failures) return 1;
    puts("driver opt-ins default off; rings only on request");
    return 0;
}
