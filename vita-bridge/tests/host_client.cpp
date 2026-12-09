// Host-side end-to-end test: runs the exact Vita client code (NetClient, World,
// Game) against a live proxy using POSIX sockets. Usage: host_client [ip] [port] [seconds]
#include <stdio.h>
#include <stdlib.h>
#include "../vita/src/game.h"
#include "../vita/src/platform.h"

#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } \
                              else { printf("ok:   " #cond "\n"); } } while (0)

int main(int argc, char** argv) {
    const char* ip = argc > 1 ? argv[1] : "127.0.0.1";
    int port = argc > 2 ? atoi(argv[2]) : VBP_DEFAULT_PORT;
    int seconds = argc > 3 ? atoi(argv[3]) : 8;
    int fails = 0;

    static Game g;
    if (!g.connect(ip, (uint16_t)port, "HostTest", 9 /* proxy must clamp to 6 */)) {
        printf("FAIL: connect start\n");
        return 1;
    }

    uint64_t t0 = plat::time_us();
    bool broke = false;
    uint32_t blocks_before = 0;
    uint32_t max_sections = 0;
    while (plat::time_us() - t0 < (uint64_t)seconds * 1000000) {
        PadInput in;
        double el = (plat::time_us() - t0) / 1e6;
        if (el > 2.0) { in.move_fwd = 1.0f; in.sprint = true; }    // walk across chunk borders
        if (!broke && el > 1.5 && g.world.joined) {
            g.me.pitch = 89.0f;                                     // look straight down
            in.attack_pressed = true;
            blocks_before = g.world.block_updates;
            broke = true;
        }
        if (!g.frame(in, plat::time_us())) break;
        g.world.dirty_chunks().clear();
        if (g.world.sections_loaded > max_sections) max_sections = g.world.sections_loaded;
        plat::sleep_ms(16);
    }

    World& w = g.world;
    printf("\n--- stats after %d s ---\n", seconds);
    printf("state=%d error=%s\n", (int)g.net.state(), g.net.error_text());
    printf("granted radius=%u  pos=(%.1f, %.1f, %.1f)  on_ground=%d\n", w.welcome.view_radius,
           g.me.x, g.me.y, g.me.z, g.me.on_ground);
    printf("sections loaded=%u (peak %u) dropped=%u  chunks unloaded=%u  block updates=%u\n",
           w.sections_loaded, max_sections, w.sections_dropped, w.chunks_unloaded, w.block_updates);
    printf("entities now=%zu peak=%u  bad frames=%u  ping=%u ms\n", w.entities.size(),
           w.max_entities_seen, g.bad_frames, g.ping_ms);
    printf("bytes in=%u KB  out=%u KB  frames in=%u  inputs sent=%u  recv stalls=%u\n",
           g.net.stats.bytes_in.load() / 1024, g.net.stats.bytes_out.load() / 1024,
           g.net.stats.frames_in.load(), g.input_seq, g.net.stats.recv_stalls.load());
    printf("last chat: %s\n\n", w.last_chat);

    CHECK(g.net.state() == NetState::Connected, "not connected: %s", g.net.error_text());
    CHECK(w.joined, "no WELCOME");
    CHECK(w.welcome.view_radius == 6, "radius not clamped to 6 (got %u)", w.welcome.view_radius);
    CHECK(w.sections_loaded > 100, "too few sections (%u)", w.sections_loaded);
    CHECK(w.sections_dropped == 0, "section pool overflow");
    CHECK(w.chunks_unloaded > 0, "walking did not unload any chunks");
    CHECK(w.max_entities_seen <= 48, "entity cap exceeded (%u)", w.max_entities_seen);
    CHECK(w.entities.size() > 0, "no entities visible");
    CHECK(g.bad_frames == 0, "malformed frames: %u", g.bad_frames);
    CHECK(w.block_updates > blocks_before, "block break not echoed");
    CHECK(g.me.on_ground, "player not standing on terrain");
    CHECK(g.ping_ms < 200, "ping %u", g.ping_ms);

    g.shutdown();
    printf("\n%s (%d failure%s)\n", fails ? "FAILED" : "PASSED", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
