// Tick-rate synchronisation between the 20 TPS server and the Vita's 30/60 FPS render loop.
//
//  * ServerClock estimates the server's current tick from PLAYER_STATE timestamps
//    (sent every tick) and only ever moves forward smoothly, so jitter on Wi-Fi
//    doesn't make remote entities stutter or jump backwards.
//  * Remote entities are drawn INTERP_TICKS in the past and linearly interpolated
//    between the two snapshots that bracket that time (snapshot interpolation).
//  * The local player is NOT interpolated: it runs its own fixed 20 Hz physics
//    step (see FixedStep) and the renderer blends between the last two physics
//    states with alpha, so movement feels immediate at any frame rate.
#pragma once
#include <stdint.h>
#include <math.h>

static const float US_PER_TICK = 1000000.0f / 20.0f;
static const float INTERP_TICKS = 2.0f;   // 100 ms behind server: survives 1 lost/late tick

class ServerClock {
public:
    void on_server_tick(uint32_t tick, uint64_t now_us) {
        double sample = (double)tick - (double)now_us / US_PER_TICK;   // tick = now/US + offset
        if (!valid_) { offset_ = sample; valid_ = true; return; }
        // Late packets make sample smaller (that's latency jitter): follow slowly.
        // Early packets mean we've drifted behind: follow faster.
        double a = sample > offset_ ? 0.10 : 0.01;
        offset_ += (sample - offset_) * a;
    }
    bool valid() const { return valid_; }
    // Fractional server tick "now".
    double now(uint64_t now_us) const { return (double)now_us / US_PER_TICK + offset_; }
    double render_tick(uint64_t now_us) const { return now(now_us) - INTERP_TICKS; }
private:
    double offset_ = 0;
    bool valid_ = false;
};

struct Snapshot { uint32_t tick; float x, y, z, yaw, pitch; };

// Per-entity ring of the last 4 server snapshots.
struct EntityInterp {
    Snapshot s[4];
    uint8_t count = 0, head = 0;   // head = index of newest

    void push(const Snapshot& snap) {
        if (count && (int32_t)(snap.tick - s[head].tick) <= 0) { s[head] = snap; return; }
        head = (uint8_t)((head + 1) & 3);
        s[head] = snap;
        if (count < 4) count++;
    }

    // Sample position at fractional tick t. Extrapolates at most 1 tick past the
    // newest snapshot, then holds (avoids entities flying off on packet loss).
    Snapshot sample(double t) const {
        if (count == 0) return Snapshot{0, 0, 0, 0, 0, 0};
        const Snapshot& newest = s[head];
        if (count == 1 || t >= newest.tick) {
            if (count == 1) return newest;
            const Snapshot& prev = s[(head + 3) & 3];
            double over = t - newest.tick;
            if (over > 1.0) over = 1.0;
            return lerp(prev, newest, 1.0 + over / (double)(newest.tick - prev.tick));
        }
        for (int i = 0; i < count - 1; i++) {
            const Snapshot& b = s[(head - i + 4) & 3];
            const Snapshot& a = s[(head - i + 3) & 3];
            if (t >= a.tick) return lerp(a, b, (t - a.tick) / (double)(b.tick - a.tick));
        }
        return s[(head - (count - 1) + 4) & 3];   // older than everything: oldest
    }

    static float lerp_angle(float a, float b, float f) {
        float d = fmodf(b - a + 540.0f, 360.0f) - 180.0f;
        return a + d * f;
    }
    static Snapshot lerp(const Snapshot& a, const Snapshot& b, double fd) {
        float f = (float)fd;
        return Snapshot{b.tick, a.x + (b.x - a.x) * f, a.y + (b.y - a.y) * f, a.z + (b.z - a.z) * f,
                        lerp_angle(a.yaw, b.yaw, f), a.pitch + (b.pitch - a.pitch) * f};
    }
};

// Fixed-timestep accumulator for local game logic at exactly 20 Hz.
class FixedStep {
public:
    // Returns number of 50 ms steps to run this frame (capped to avoid spiral of death).
    int advance(uint64_t now_us) {
        if (!last_) { last_ = now_us; return 0; }
        acc_ += now_us - last_;
        last_ = now_us;
        int steps = 0;
        while (acc_ >= (uint64_t)US_PER_TICK && steps < 4) { acc_ -= (uint64_t)US_PER_TICK; steps++; }
        if (steps == 4) acc_ = 0;    // way behind (e.g. suspend/resume): drop the backlog
        return steps;
    }
    // 0..1 blend factor between previous and current physics state for rendering.
    float alpha() const { return (float)acc_ / US_PER_TICK; }
private:
    uint64_t last_ = 0, acc_ = 0;
};
