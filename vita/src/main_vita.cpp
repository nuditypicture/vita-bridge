// PS Vita entry point: network + world test harness (no renderer yet).
// Reads ux0:data/vitabridge/config.txt  ->  "192.168.1.50 25570 PlayerName 5"
// Logs to the debug console (PrincessLog / vitacompanion / psp2shell).
#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/power.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <stdio.h>
#include <string.h>
#include "game.h"
#include "platform.h"
#include "map_view.h"
#include "gl_view.h"
#include "mobmodel.h"

// Padding: vita-elf-create needs ~3.5 KB of free space after the code, and VitaSDK's link
// script starts the data segment on a 64 KB boundary. If the code happens to end just
// short of one, the "segment 1 overlaps" error appears. This 8 KB of read-only data moves
// the end of the code past the boundary. If that error ever returns after a code change,
// change 8192 to 12288 (or any other size) and rebuild.
extern "C" const unsigned char g_sce_pad[24576] __attribute__((used)) = {1};

// Homebrew heap. The default newlib heap is small; reserve what the game needs
// up front so a big malloc can't fail later (the classic C2-12828-1 crash).
// Keep total (this + textures + mesh buffers) well under the ~360 MB usable budget.
extern "C" { int _newlib_heap_size_user = 96 * 1024 * 1024; }

static float axis(uint8_t v) {               // 0..255 -> -1..1 with deadzone
    float f = ((int)v - 128) / 127.0f;
    if (f > -0.15f && f < 0.15f) return 0;
    return f > 1 ? 1 : f < -1 ? -1 : f;
}

int main() {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/vitabridge", 0777);
    plat::log("=== VitaBridge started ===");
    char ip[32] = "192.168.1.50", name[17] = "VitaPlayer";
    int port = VBP_DEFAULT_PORT, radius = 5;
    if (FILE* f = fopen("ux0:data/vitabridge/config.txt", "r")) {
        fscanf(f, "%31s %d %16s %d", ip, &port, name, &radius);
        fclose(f);
    }

    scePowerSetArmClockFrequency(444);        // meshing chunks is CPU-bound
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);

    int r = plat::net_init();
    if (r < 0) { plat::log("net_init failed 0x%08X", r); sceKernelExitProcess(0); return 0; }

    static Game game;                         // static: keep the big object off the stack
    plat::log("connecting to %s:%d as %s (radius %d)", ip, port, name, radius);
    game.connect(ip, (uint16_t)port, name, (uint8_t)radius);

    // 3D view needs the shader compiler module. Hold SELECT at launch to force the simple map view.
    bool use_gl = false;
    {
        SceCtrlData p0; sceCtrlPeekBufferPositive(0, &p0, 1);
        FILE* sc = fopen("ur0:data/libshacccg.suprx", "rb");
        bool have_sc = sc != NULL; if (sc) fclose(sc);
        if (!have_sc) plat::log("libshacccg.suprx not found at ur0:data/ -> map view");
        else if (p0.buttons & SCE_CTRL_SELECT) plat::log("SELECT held -> map view");
        else {
            plat::log("starting vitaGL...");
            use_gl = glview::init();
            plat::log(use_gl ? "vitaGL ready" : "vitaGL init failed -> map view");
        }
    }
    if (!use_gl && !mapview::init()) plat::log("framebuffer alloc failed");

    SceCtrlData pad, old;
    memset(&old, 0, sizeof(old));
    uint64_t last_log = 0;

    for (;;) {
        sceCtrlPeekBufferPositive(0, &pad, 1);
        if (pad.buttons & SCE_CTRL_START) break;

        PadInput in;
        in.move_fwd    = -axis(pad.ly);
        in.move_strafe =  axis(pad.lx);
        in.look_yaw    =  axis(pad.rx) * 180.0f;
        in.look_pitch  =  axis(pad.ry) * 120.0f;
        in.jump   = pad.buttons & SCE_CTRL_CROSS;
        in.sneak  = pad.buttons & SCE_CTRL_CIRCLE;
        in.sprint = pad.buttons & SCE_CTRL_L1;
        in.attack_pressed = (pad.buttons & SCE_CTRL_RTRIGGER) && !(old.buttons & SCE_CTRL_RTRIGGER);
        in.use_pressed    = (pad.buttons & SCE_CTRL_LTRIGGER) && !(old.buttons & SCE_CTRL_LTRIGGER);
        auto edge = [&](unsigned b) { return (pad.buttons & b) && !(old.buttons & b); };
        in.e_up = edge(SCE_CTRL_UP); in.e_down = edge(SCE_CTRL_DOWN); in.e_left = edge(SCE_CTRL_LEFT); in.e_right = edge(SCE_CTRL_RIGHT);
        in.e_cross = edge(SCE_CTRL_CROSS); in.e_square = edge(SCE_CTRL_SQUARE); in.e_triangle = edge(SCE_CTRL_TRIANGLE); in.e_circle = edge(SCE_CTRL_CIRCLE);
        if ((pad.buttons & SCE_CTRL_DOWN) && !(old.buttons & SCE_CTRL_DOWN)) in.drop = 1;
        if ((pad.buttons & SCE_CTRL_UP) && !(old.buttons & SCE_CTRL_UP)) in.drop = 2;
        if ((pad.buttons & SCE_CTRL_RIGHT) && !(old.buttons & SCE_CTRL_RIGHT)) in.slot_delta = 1;
        if ((pad.buttons & SCE_CTRL_LEFT) && !(old.buttons & SCE_CTRL_LEFT)) in.slot_delta = -1;
        if (use_gl && (pad.buttons & SCE_CTRL_SELECT) && !(old.buttons & SCE_CTRL_SELECT)) glview::toggle_cull();
        old = pad;

        uint64_t now = plat::time_us();
        if (!game.frame(in, now)) {
            plat::log("disconnected: %s", game.net.error_text());
            break;
        }

        if (use_gl) glview::draw(game, now); else mapview::draw(game, now);

        if (now - last_log > 1000000) {
            last_log = now;
            plat::log("pos %.1f %.1f %.1f | sections %u (dropped %u) | entities %u | ping %u ms | in %u KB",
                      game.me.x, game.me.y, game.me.z, game.world.sections_loaded,
                      game.world.sections_dropped, (unsigned)game.world.entities.size(),
                      game.ping_ms, game.net.stats.bytes_in.load() / 1024);
            // Diagnostic: rotation the Vita holds for the first remote player (type 21).
            for (auto& kv : game.world.entities) {
                if (kv.second.vita_type != VE_PLAYER) continue;
                const Snapshot& sn = kv.second.interp.s[kv.second.interp.head];
                plat::log("player eid=%u yaw=%.1f pitch=%.1f at %.1f %.1f %.1f (snapshots %u)", kv.first,
                          sn.yaw, sn.pitch, sn.x, sn.y, sn.z, (unsigned)kv.second.interp.count);
                break;
            }
        }
    }

    plat::log("exiting: connection ended or failed (see lines above)");
    sceKernelDelayThread(3 * 1000 * 1000);
    game.shutdown();
    plat::net_term();
    sceKernelExitProcess(0);
    return 0;
}
