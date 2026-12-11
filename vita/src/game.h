// Glue between NetClient, World and the local player. Platform-independent:
// the Vita main loop feeds it controller input, the host test feeds it a script.
#pragma once
#include "net_client.h"
#include "world.h"

struct PadInput {
    float move_fwd = 0, move_strafe = 0;   // -1..1
    float look_yaw = 0, look_pitch = 0;    // degrees per second
    bool jump = false, sneak = false, sprint = false;
    bool attack_pressed = false, use_pressed = false;   // edge-triggered
    bool e_up = false, e_down = false, e_left = false, e_right = false;       // d-pad edges
    bool e_cross = false, e_square = false, e_triangle = false, e_circle = false;   // face-button edges
    int drop = 0;                                        // 1 = drop one item, 2 = drop the stack (d-pad down / up)
    int slot_delta = 0;                                  // -1 / +1 from the d-pad (edge-triggered)
};

struct LocalPlayer {
    float x = 0, y = 0, z = 0, yaw = 0, pitch = 0, vy = 0;
    float px = 0, py = 0, pz = 0;   // previous physics state (for render blending)
    bool on_ground = false;
};

class Game {
public:
    Game() : world(3072) {}
    bool connect(const char* ip, uint16_t port, const char* name, uint8_t radius);
    // Run once per rendered frame. Returns false once the connection has ended.
    bool frame(const PadInput& in_raw, uint64_t now_us);
    bool dead() const { return spawned_ && world.last_state.server_tick != 0 && world.last_state.health == 0; }
    void shutdown() { net.stop(); }

    NetClient net;
    World world;
    LocalPlayer me;
    FixedStep step;
    uint32_t input_seq = 0;
    uint32_t ping_ms = 0;
    uint32_t bad_frames = 0;
    int slot = 0;                  // selected hotbar slot 0..8
    int ui_sel = 0;                // highlighted slot in an open container screen

private:
    static void on_frame(void* self, uint8_t type, const uint8_t* p, uint16_t len);
    void physics_tick(const PadInput& in);
    bool raycast(int* bx, int* by, int* bz, int* face) const;
    bool raycast_entity(uint32_t* eid, float* dist) const;
    uint64_t now_us_ = 0, last_ping_us_ = 0;
    bool spawned_ = false;
    bool jump_prev_ = false;
};
