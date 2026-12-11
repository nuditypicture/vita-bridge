#include "game.h"
#include "platform.h"
#include "mobmodel.h"
#include "container_ui.h"
#include <math.h>
#include <string.h>

static const float DEG = 3.14159265f / 180.0f;

bool Game::connect(const char* ip, uint16_t port, const char* name, uint8_t radius) {
    return net.start(ip, port, name, radius);
}

void Game::on_frame(void* self, uint8_t type, const uint8_t* p, uint16_t len) {
    Game* g = (Game*)self;
    if (type == VBP_S_PONG && len >= 4) {
        uint32_t sent; memcpy(&sent, p, 4);
        g->ping_ms = (uint32_t)(g->now_us_ / 1000) - sent;
        return;
    }
    if (!g->world.handle(type, p, len, g->now_us_)) g->bad_frames++;
}

static bool solid(uint8_t id) {
    // Liquids and air are passable. Extend with your Vita block table.
    return id != 0 && id != 8 && id != 9 && id != 10 && id != 11;
}

void Game::physics_tick(const PadInput& in) {
    me.px = me.x; me.py = me.y; me.pz = me.z;
    float speed = (in.sprint ? 5.6f : in.sneak ? 1.3f : 4.3f) / 20.0f;   // blocks per tick
    auto liquid_at = [&](float yy) {
        uint8_t b = world.block((int)floorf(me.x), (int)floorf(yy), (int)floorf(me.z));
        return b == 8 || b == 9 || b == 10 || b == 11;
    };
    const bool in_liquid = liquid_at(me.y + 0.1f) || liquid_at(me.y + 0.9f);
    if (in_liquid) speed *= 0.45f;                                         // swimming is about half walking speed
    float s = sinf(me.yaw * DEG), c = cosf(me.yaw * DEG);
    // yaw 0 faces +Z (south); the player's right-hand side is (-cos, -sin) in (x, z).
    float dx = (-s * in.move_fwd - c * in.move_strafe) * speed;
    float dz = ( c * in.move_fwd - s * in.move_strafe) * speed;

    // Minimal AABB-less collision: feet + head cells. Good enough to walk terrain;
    // swap for a proper swept AABB when the renderer lands.
    // Player is 0.6 wide: test the four bottom corners so we never end up inside a block's edge.
    // No automatic step-up: like the real game you jump onto a block (the old 1-block teleport
    // made the server rubber-band us, which looked like lag next to walls).
    const float R = 0.3f;
    auto blocked = [&](float nx, float ny, float nz) {
        int by = (int)floorf(ny);
        for (int sx = -1; sx <= 1; sx += 2)
            for (int sz = -1; sz <= 1; sz += 2) {
                int bx = (int)floorf(nx + sx * R), bz = (int)floorf(nz + sz * R);
                if (solid(world.block(bx, by, bz)) || solid(world.block(bx, by + 1, bz))) return true;
            }
        return false;
    };
    // Sneaking on the ground never walks you off an edge: a step is refused when no corner of the
    // new footprint would still have a block under it.
    auto supported = [&](float nx, float nz) {
        int by = (int)floorf(me.y - 0.05f);
        for (int sx = -1; sx <= 1; sx += 2)
            for (int sz = -1; sz <= 1; sz += 2)
                if (solid(world.block((int)floorf(nx + sx * R), by, (int)floorf(nz + sz * R)))) return true;
        return false;
    };
    const bool edge_guard = in.sneak && me.on_ground && !in_liquid;
    bool hit_wall = false;
    if (!blocked(me.x + dx, me.y, me.z) && !(edge_guard && !supported(me.x + dx, me.z))) me.x += dx; else hit_wall = true;
    if (!blocked(me.x, me.y, me.z + dz) && !(edge_guard && !supported(me.x, me.z + dz))) me.z += dz; else hit_wall = true;

    if (in_liquid) {
        // Same numbers as the real game: vertical drag 0.8 and weak gravity, jump swims up, sneak sinks,
        // and pushing against a ledge while holding jump hops you out.
        if (in.jump) me.vy += 0.04f;
        if (in.sneak) me.vy -= 0.04f;
        if (in.jump && hit_wall && !liquid_at(me.y + 1.6f)) me.vy = 0.3f;
    } else if (in.jump && me.on_ground) {
        me.vy = 0.42f;
    }
    float ny = me.y + me.vy;
    // Vertical collision uses the same 0.6-wide footprint as the server's player box (all four
    // corners), otherwise the server thinks we are standing on an edge we are already falling past
    // and snaps us back, which feels like lag.
    auto column_solid = [&](int yy) {
        for (int sx = -1; sx <= 1; sx += 2)
            for (int sz = -1; sz <= 1; sz += 2)
                if (solid(world.block((int)floorf(me.x + sx * R), yy, (int)floorf(me.z + sz * R)))) return true;
        return false;
    };
    if (me.vy < 0 && column_solid((int)floorf(ny))) {
        me.y = floorf(ny) + 1.0f; me.vy = 0; me.on_ground = true;
    } else if (me.vy > 0 && column_solid((int)floorf(ny) + 2)) {
        me.vy = 0;
    } else {
        me.y = ny; me.on_ground = false;
    }
    if (in_liquid) me.vy = me.vy * 0.8f - 0.02f;
    else me.vy = (me.vy - 0.08f) * 0.98f;     // gravity applies after the move, like the real game (jump peaks at 1.25 blocks)
    if (me.y < -64) { me.y = 200; me.vy = 0; }   // fell out of the world before chunks arrived
}

// Nearest attackable entity along the view ray (slab test against a per-type box), within reach.
bool Game::raycast_entity(uint32_t* out_eid, float* out_dist) const {
    const float ox = me.x, oy = me.y + 1.62f, oz = me.z;
    const float dx = -sinf(me.yaw * DEG) * cosf(me.pitch * DEG);
    const float dy = -sinf(me.pitch * DEG);
    const float dz =  cosf(me.yaw * DEG) * cosf(me.pitch * DEG);
    const float REACH = 3.6f;
    float best = REACH; bool found = false;
    for (const auto& kv : world.entities) {
        const RemoteEntity& e = kv.second;
        if (e.vita_type == VE_ITEM || e.vita_type == 24) continue;          // items and arrows can't be hit
        float hw = 0.35f, h = 1.8f;                                         // half width, height
        switch (e.vita_type) {
            case VE_PIG: case VE_SHEEP: hw = 0.45f; h = 0.95f; break;
            case VE_COW: hw = 0.45f; h = 1.4f; break;
            case VE_CHICKEN: hw = 0.2f; h = 0.7f; break;
            case VE_SPIDER: hw = 0.7f; h = 0.9f; break;
            case VE_WOLF: hw = 0.3f; h = 0.85f; break;
            case VE_CREEPER: h = 1.7f; break;
            case 14: hw = 0.45f; h = 0.95f; break;                          // squid
            case 22: case 23: hw = 0.7f; h = 0.7f; break;                   // boat, minecart
            default: break;
        }
        const Snapshot& s = e.interp.s[e.interp.head];
        float lo[3] = { s.x - hw, s.y, s.z - hw }, hi[3] = { s.x + hw, s.y + h, s.z + hw };
        float o[3] = { ox, oy, oz }, d[3] = { dx, dy, dz };
        float t0 = 0, t1 = best; bool hit = true;
        for (int i = 0; i < 3 && hit; i++) {
            if (fabsf(d[i]) < 1e-6f) { if (o[i] < lo[i] || o[i] > hi[i]) hit = false; continue; }
            float ta = (lo[i] - o[i]) / d[i], tb = (hi[i] - o[i]) / d[i];
            if (ta > tb) { float t = ta; ta = tb; tb = t; }
            if (ta > t0) t0 = ta;
            if (tb < t1) t1 = tb;
            if (t0 > t1) hit = false;
        }
        if (hit && t0 < best) { best = t0; *out_eid = kv.first; found = true; }
    }
    if (found) *out_dist = best;
    return found;
}

bool Game::raycast(int* bx, int* by, int* bz, int* face) const {
    float ox = me.x, oy = me.y + 1.62f, oz = me.z;
    float dx = -sinf(me.yaw * DEG) * cosf(me.pitch * DEG);
    float dy = -sinf(me.pitch * DEG);
    float dz =  cosf(me.yaw * DEG) * cosf(me.pitch * DEG);
    int lx = (int)floorf(ox), ly = (int)floorf(oy), lz = (int)floorf(oz);
    for (float t = 0; t < 5.0f; t += 0.05f) {
        int x = (int)floorf(ox + dx * t), y = (int)floorf(oy + dy * t), z = (int)floorf(oz + dz * t);
        if (x == lx && y == ly && z == lz) continue;
        if (solid(world.block(x, y, z))) {
            *bx = x; *by = y; *bz = z;
            *face = ly < y ? 0 : ly > y ? 1 : lz < z ? 2 : lz > z ? 3 : lx < x ? 4 : 5;
            return true;
        }
        lx = x; ly = y; lz = z;
    }
    return false;
}

bool Game::frame(const PadInput& in_raw, uint64_t now_us) {
    now_us_ = now_us;
    PadInput in = in_raw;
    if (dead()) {                                  // dead: no walking or digging; X asks for a respawn
        bool respawn = in_raw.jump && !jump_prev_;
        in = PadInput();
        if (respawn) {
            vbp_action_t a; memset(&a, 0, sizeof(a));
            a.type = VBP_ACT_RESPAWN;
            net.send_action(a);
        }
    }
    jump_prev_ = in_raw.jump;
    if (world.container.open) {                    // a container screen is up: d-pad moves, X / square / triangle click, O closes
        in = PadInput();
        const World::Container& c = world.container;
        UiSlot ls[255];
        ui_layout(c.type, c.n, ls);
        if (ui_sel >= c.n) ui_sel = 0;
        int dir = in_raw.e_up ? 1 : in_raw.e_down ? 2 : in_raw.e_left ? 3 : in_raw.e_right ? 4 : 0;
        if (dir) ui_sel = ui_nav(ls, c.n, ui_sel, dir);
        int btn = -1, mode = 0;
        if (in_raw.e_cross) { btn = 0; mode = 0; }
        else if (in_raw.e_square) { btn = 1; mode = 0; }
        else if (in_raw.e_triangle) { btn = 0; mode = 1; }
        if (btn >= 0 && c.n > 0) {
            vbp_action_t a; memset(&a, 0, sizeof(a));
            a.type = VBP_ACT_CLICK; a.x = ui_sel; a.slot = (uint8_t)btn; a.face = (uint8_t)mode;
            net.send_action(a);
        }
        if (in_raw.e_circle) {
            vbp_action_t a; memset(&a, 0, sizeof(a));
            a.type = VBP_ACT_CLOSE;
            net.send_action(a);
            world.container.open = false;
        }
    } else if (in_raw.e_triangle && !dead()) {     // open the player inventory (the proxy answers with the slot list)
        vbp_action_t a; memset(&a, 0, sizeof(a));
        a.type = VBP_ACT_OPEN_INV;
        net.send_action(a);
    }
    net.poll(&Game::on_frame, this);

    NetState st = net.state();
    if (st == NetState::Failed || st == NetState::Disconnected) return false;
    if (!world.joined) return true;

    if (!spawned_ || world.teleport_now) {
        // Copy by value: packed structs can be unaligned, and an unaligned float
        // pointer load is an alignment fault on the Vita's ARM VFP.
        float sx = spawned_ ? world.last_state.x : world.welcome.x;
        float sy = spawned_ ? world.last_state.y : world.welcome.y;
        float sz = spawned_ ? world.last_state.z : world.welcome.z;
        me.x = me.px = sx; me.y = me.py = sy; me.z = me.pz = sz;
        if (spawned_) { me.yaw = world.last_state.yaw; me.pitch = world.last_state.pitch; }
        me.vy = 0;
        spawned_ = true;
        world.teleport_now = false;
    }

    // Looking is applied every rendered frame (not every 20 Hz tick) so the camera turns smoothly
    // while the blended position moves; the physics tick just reads the current yaw.
    {
        static uint64_t last_look_us = 0;
        float dt = last_look_us ? (float)(now_us - last_look_us) / 1e6f : 0.0f;
        last_look_us = now_us;
        if (dt > 0.1f) dt = 0.1f;
        me.yaw   += in.look_yaw * dt;
        me.pitch += in.look_pitch * dt;
        if (me.pitch > 89.5f) me.pitch = 89.5f;
        if (me.pitch < -89.5f) me.pitch = -89.5f;
    }

    int steps = step.advance(now_us);
    for (int i = 0; i < steps; i++) {
        physics_tick(in);
        vbp_input_t pkt;
        pkt.seq = ++input_seq;
        pkt.client_tick = (uint32_t)world.clock.now(now_us);
        pkt.x = me.x; pkt.y = me.y; pkt.z = me.z;
        pkt.yaw = me.yaw; pkt.pitch = me.pitch;
        pkt.buttons = (in.jump ? VBP_BTN_JUMP : 0) | (in.sneak ? VBP_BTN_SNEAK : 0) |
                      (in.sprint ? VBP_BTN_SPRINT : 0);
        pkt.on_ground = me.on_ground;
        net.send_input(pkt);
    }

    if (in.drop) {
        vbp_action_t a; memset(&a, 0, sizeof(a));
        a.type = VBP_ACT_DROP; a.slot = (uint8_t)(in.drop == 2 ? 1 : 0);
        net.send_action(a);
    }
    if (in.slot_delta) {
        slot = (slot + in.slot_delta + 9) % 9;
        vbp_action_t a; memset(&a, 0, sizeof(a));
        a.type = VBP_ACT_SELECT_SLOT; a.slot = (uint8_t)slot;
        net.send_action(a);
    }

    int bx, by, bz, face;
    if (in.attack_pressed) {                                   // hit a mob if one is in front of the crosshair and nearer than the block
        uint32_t eid; float ed;
        if (raycast_entity(&eid, &ed)) {
            float bd = 99.0f;
            if (raycast(&bx, &by, &bz, &face)) {
                float ddx = bx + 0.5f - me.x, ddy = by + 0.5f - (me.y + 1.62f), ddz = bz + 0.5f - me.z;
                bd = sqrtf(ddx * ddx + ddy * ddy + ddz * ddz) - 0.5f;
            }
            if (ed <= bd) {
                vbp_action_t a; memset(&a, 0, sizeof(a));
                a.type = VBP_ACT_ATTACK; a.x = (int32_t)eid;
                net.send_action(a);
                return true;
            }
        }
    }
    if (in.use_pressed) {                                      // eat / drink / throw whatever is in hand
        vbp_action_t a; memset(&a, 0, sizeof(a));
        a.type = VBP_ACT_USE_ITEM; a.slot = (uint8_t)slot;
        net.send_action(a);
    }
    if ((in.attack_pressed || in.use_pressed) && raycast(&bx, &by, &bz, &face)) {
        vbp_action_t a;
        a.type = in.attack_pressed ? VBP_ACT_DIG_FINISH : VBP_ACT_PLACE;
        a.x = bx; a.y = (int16_t)by; a.z = bz; a.face = (uint8_t)face; a.slot = (uint8_t)slot;
        net.send_action(a);
    }

    if (now_us - last_ping_us_ > 1000000) {
        net.send_ping((uint32_t)(now_us / 1000));
        last_ping_us_ = now_us;
    }
    return true;
}
