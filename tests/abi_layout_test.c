/* Public layouts that loaders mirror by hand must not move within ABI 1.
 *
 * RNetHostIceView is mirrored field by field outside this repository (a Rust
 * loader asserts size 80 and send_signal at 56 on 64-bit targets). TURN for
 * waiting-room agents is configured with rnet_host_ice_set_turn() instead of
 * new view fields, so the view stays exactly as ABI minor 2 defined it. */
#include "recomp_net/host_ice.h"
#include "recomp_net/module.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

static int failures;
static void check(int ok, const char *why)
{
    if (!ok) { fprintf(stderr, "FAIL: %s\n", why); ++failures; }
}

int main(void)
{
    char long_text[512];
    RNetHostIce *h;
    if (sizeof(void *) == 8) {
        check(sizeof(RNetHostIceView) == 80u, "RNetHostIceView size is 80");
        check(offsetof(RNetHostIceView, peer_count) == 24u, "peer_count at 24");
        check(offsetof(RNetHostIceView, stun_host) == 32u, "stun_host at 32");
        check(offsetof(RNetHostIceView, stun_port) == 40u && offsetof(RNetHostIceView, bind_address) == 48u, "stun_port at 40, bind_address at 48");
        check(offsetof(RNetHostIceView, send_signal) == 56u, "send_signal at 56");
        check(offsetof(RNetHostIceView, send_json) == 64u, "send_json at 64");
        check(offsetof(RNetHostIceView, ctx) == 72u, "ctx at 72");
    }
    check(RNET_MODULE_ABI_VERSION == 1u, "ABI major unchanged");

    h = rnet_host_ice_create();
    check(h != NULL, "create");
    check(rnet_host_ice_set_turn(NULL, "turn.example", 3478, "u", "p", 0) == -1, "NULL refused");
    memset(long_text, 'x', sizeof(long_text) - 1);
    long_text[sizeof(long_text) - 1] = '\0';
    check(rnet_host_ice_set_turn(h, long_text, 3478, "u", "p", 0) == -1, "over-long host refused");
    check(rnet_host_ice_set_turn(h, "turn.example", 3478, "u", "p", 0) == 0, "TURN opt-in");
    check(rnet_host_ice_set_turn(h, NULL, 0, NULL, NULL, 0) == 0, "TURN cleared");
    rnet_host_ice_destroy(&h);
    if (failures) return 1;
    puts("RNetHostIceView layout matches ABI minor 2; TURN uses the additive setter");
    return 0;
}
