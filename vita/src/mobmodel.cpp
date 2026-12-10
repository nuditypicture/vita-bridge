#include "mobmodel.h"
#include <math.h>

namespace {
const float PI_F = 3.14159265f;

struct Part {
    float u, v;                 // texture origin
    float x, y, z, w, h, d;     // box (part-local, model px, y points DOWN)
    float px, py, pz;           // rotation point (model px)
    float rx, ry, rz;           // rotation (radians)
    bool mirror;
    float grow;                 // inflate the box on every side (texture rect unchanged)
};

struct Ctx {
    std::vector<MeshVert>* out;
    float ex, ey, ez, cosT, sinT;    // entity pos, rotation of the whole model about Y
    float tw, th;
};

// model px (y down, Java convention) -> world
void to_world(const Ctx& c, float mx, float my, float mz, float& wx, float& wy, float& wz) {
    float lx = -mx / 16.0f, ly = (24.0f - my) / 16.0f, lz = mz / 16.0f;     // Java: scale(-1,-1,1), feet at y=24
    wx = c.ex + lx * c.cosT + lz * c.sinT;
    wy = c.ey + ly;
    wz = c.ez - lx * c.sinT + lz * c.cosT;
}

// Java applies Z, then Y, then X rotations as GL matrices => the vertex gets X first, then Y, then Z.
void rot(const Part& p, float& x, float& y, float& z) {
    if (p.rx != 0) { float c = cosf(p.rx), s = sinf(p.rx); float ny = y * c - z * s, nz = y * s + z * c; y = ny; z = nz; }
    if (p.ry != 0) { float c = cosf(p.ry), s = sinf(p.ry); float nx = x * c + z * s, nz = -x * s + z * c; x = nx; z = nz; }
    if (p.rz != 0) { float c = cosf(p.rz), s = sinf(p.rz); float nx = x * c - y * s, ny = x * s + y * c; x = nx; y = ny; }
}

void add_part(const Ctx& c, const Part& p) {
    float x0 = p.x - p.grow, x1 = p.x + p.w + p.grow, y0 = p.y - p.grow, y1 = p.y + p.h + p.grow, z0 = p.z - p.grow, z1 = p.z + p.d + p.grow;
    if (p.mirror) { float t = x0; x0 = x1; x1 = t; }
    float vx[8] = { x0, x1, x1, x0, x0, x1, x1, x0 };
    float vy[8] = { y0, y0, y1, y1, y0, y0, y1, y1 };
    float vz[8] = { z0, z0, z0, z0, z1, z1, z1, z1 };
    float wx[8], wy[8], wz[8];
    for (int i = 0; i < 8; i++) {
        float x = vx[i], y = vy[i], z = vz[i];
        rot(p, x, y, z);
        to_world(c, x + p.px, y + p.py, z + p.pz, wx[i], wy[i], wz[i]);
    }
    // quads (vertex order as in the Java model box) and their texture rectangles
    struct Q { int a, b, cc, d; float ux1, vy1, ux2, vy2; };
    const float u = p.u, v = p.v, W = p.w, H = p.h, D = p.d;
    const Q quads[6] = {
        { 5, 1, 2, 6, u + D + W,         v + D, u + D + W + D,     v + D + H },   // +x side
        { 0, 4, 7, 3, u,                 v + D, u + D,             v + D + H },   // -x side
        { 5, 4, 0, 1, u + D,             v,     u + D + W,         v + D     },   // top
        { 2, 3, 7, 6, u + D + W,         v,     u + D + W + W,     v + D     },   // bottom
        { 1, 0, 3, 2, u + D,             v + D, u + D + W,         v + D + H },   // front (-z)
        { 4, 5, 6, 7, u + D + W + D,     v + D, u + D + W + D + W, v + D + H },   // back (+z)
    };
    const float e = 0.02f;                                                         // texel inset against bleeding
    for (const Q& q : quads) {
        float U1 = (q.ux1 + e) / c.tw, U2 = (q.ux2 - e) / c.tw, V1 = (q.vy1 + e) / c.th, V2 = (q.vy2 - e) / c.th;
        MeshVert m[4];
        const int idx[4] = { q.a, q.b, q.cc, q.d };
        const float us[4] = { U2, U1, U1, U2 }, vs[4] = { V1, V1, V2, V2 };       // Java TexturedQuad corner assignment
        for (int i = 0; i < 4; i++) {
            m[i].x = wx[idx[i]]; m[i].y = wy[idx[i]]; m[i].z = wz[idx[i]];
            m[i].r = m[i].g = m[i].b = 255; m[i].a = 255; m[i].u = us[i]; m[i].v = vs[i];
        }
        c.out->push_back(m[0]); c.out->push_back(m[1]); c.out->push_back(m[2]);
        c.out->push_back(m[0]); c.out->push_back(m[2]); c.out->push_back(m[3]);
    }
}

Part P(float u, float v, float x, float y, float z, float w, float h, float d, float px, float py, float pz,
       float rx = 0, float ry = 0, float rz = 0, bool mirror = false, float grow = 0) {
    return Part{ u, v, x, y, z, w, h, d, px, py, pz, rx, ry, rz, mirror, grow };
}

void biped(const Ctx& c, float swing, float amp, float pitch, bool arms_forward, bool thin) {
    float ra = cosf(swing + PI_F) * 2.0f * amp * 0.5f, la = cosf(swing) * 2.0f * amp * 0.5f;
    float rl = cosf(swing) * 1.4f * amp, ll = cosf(swing + PI_F) * 1.4f * amp;
    if (arms_forward) { ra = la = -PI_F / 2; }
    add_part(c, P(0, 0, -4, -8, -4, 8, 8, 8, 0, 0, 0, pitch));                    // head
    add_part(c, P(16, 16, -4, 0, -2, 8, 12, 4, 0, 0, 0));                         // body
    if (thin) {
        add_part(c, P(40, 16, -1, -2, -1, 2, 12, 2, -5, 2, 0, ra));                 // skeleton arms/legs are 2px
        add_part(c, P(40, 16, -1, -2, -1, 2, 12, 2, 5, 2, 0, la, 0, 0, true));
        add_part(c, P(0, 16, -1, 0, -1, 2, 12, 2, -2, 12, 0, rl));
        add_part(c, P(0, 16, -1, 0, -1, 2, 12, 2, 2, 12, 0, ll, 0, 0, true));
    } else {
        add_part(c, P(40, 16, -3, -2, -2, 4, 12, 4, -5, 2, 0, ra));
        add_part(c, P(40, 16, -1, -2, -2, 4, 12, 4, 5, 2, 0, la, 0, 0, true));
        add_part(c, P(0, 16, -2, 0, -2, 4, 12, 4, -2, 12, 0, rl));
        add_part(c, P(0, 16, -2, 0, -2, 4, 12, 4, 2, 12, 0, ll, 0, 0, true));
    }
}

// legs: leg1/leg4 swing together, leg2/leg3 the other way
void quad_legs(const Ctx& c, float swing, float amp, float lu, float lv, float lw, float lh, float ld,
               float lx, float ly, float zf, float zb) {
    float a = cosf(swing) * 1.4f * amp, b = cosf(swing + PI_F) * 1.4f * amp;
    add_part(c, P(lu, lv, -lw / 2, 0, -ld / 2, lw, lh, ld, -lx, ly, zb, a));
    add_part(c, P(lu, lv, -lw / 2, 0, -ld / 2, lw, lh, ld,  lx, ly, zb, b));
    add_part(c, P(lu, lv, -lw / 2, 0, -ld / 2, lw, lh, ld, -lx, ly, zf, b));
    add_part(c, P(lu, lv, -lw / 2, 0, -ld / 2, lw, lh, ld,  lx, ly, zf, a));
}
} // namespace

const char* mob_skin_file(uint16_t t) {
    switch (t) {
        case VE_CREEPER: return "creeper.png";   case VE_SKELETON: return "skeleton.png";
        case VE_SPIDER: return "spider.png";     case VE_ZOMBIE: return "zombie.png";
        case VE_PIGZOMBIE: return "pigzombie.png"; case VE_PIG: return "pig.png";
        case VE_SHEEP: return "sheep.png";       case VE_COW: return "cow.png";
        case VE_CHICKEN: return "chicken.png";   case VE_PLAYER: return "DevSteve.png";
        case VE_WOLF: return "wolf.png";
        case VE_SHEEP_FUR: return "sheep_fur.png";
        default: return nullptr;
    }
}

bool build_mob(uint16_t t, float x, float y, float z, float yaw_deg, float pitch_deg,
               float phase, float amp, int tex_w, int tex_h, std::vector<MeshVert>& out) {
    if (!mob_skin_file(t)) return false;
    Ctx c;
    c.out = &out; c.ex = x; c.ey = y; c.ez = z; c.tw = (float)tex_w; c.th = (float)tex_h;
    float th = (180.0f - yaw_deg) * PI_F / 180.0f;               // Java: rotate(180 - yaw)
    c.cosT = cosf(th); c.sinT = sinf(th);
    float pitch = pitch_deg * PI_F / 180.0f;
    float sw = phase;

    switch (t) {
    case VE_PLAYER:     biped(c, sw, amp, pitch, false, false); break;
    case VE_ZOMBIE:
    case VE_PIGZOMBIE:  biped(c, sw, amp, pitch, true, false); break;
    case VE_SKELETON:   biped(c, sw, amp, pitch, false, true); break;

    case VE_CREEPER: {
        add_part(c, P(0, 0, -4, -8, -4, 8, 8, 8, 0, 6, 0, pitch));
        add_part(c, P(16, 16, -4, 0, -2, 8, 12, 4, 0, 6, 0));
        float a = cosf(sw) * 1.4f * amp, b = cosf(sw + PI_F) * 1.4f * amp;
        add_part(c, P(0, 16, -2, 0, -2, 4, 6, 4, -2, 18,  4, a));
        add_part(c, P(0, 16, -2, 0, -2, 4, 6, 4,  2, 18,  4, b));
        add_part(c, P(0, 16, -2, 0, -2, 4, 6, 4, -2, 18, -4, b));
        add_part(c, P(0, 16, -2, 0, -2, 4, 6, 4,  2, 18, -4, a));
        break; }

    case VE_PIG: {
        add_part(c, P(0, 0, -4, -4, -8, 8, 8, 8, 0, 12, -6, pitch));
        add_part(c, P(16, 16, -2, 0, -9, 4, 3, 1, 0, 12, -6, pitch));                 // snout (moves with head)
        add_part(c, P(28, 8, -5, -10, -7, 10, 16, 8, 0, 11, 2, PI_F / 2));
        quad_legs(c, sw, amp, 0, 16, 4, 6, 4, 3, 18, -5, 7);
        break; }

    case VE_SHEEP: {
        add_part(c, P(0, 0, -3, -4, -6, 6, 6, 8, 0, 6, -8, pitch));
        add_part(c, P(28, 8, -4, -10, -7, 8, 16, 6, 0, 5, 2, PI_F / 2));
        quad_legs(c, sw, amp, 0, 16, 4, 12, 4, 3, 12, -5, 7);
        break; }

    case VE_SHEEP_FUR: {                       // wool layer: same pose as the sheep, boxes inflated
        add_part(c, P(0, 0, -3, -4, -4, 6, 6, 6, 0, 6, -8, pitch, 0, 0, false, 0.6f));
        add_part(c, P(28, 8, -4, -10, -7, 8, 16, 6, 0, 5, 2, PI_F / 2, 0, 0, false, 1.75f));
        float a = cosf(sw) * 1.4f * amp, b = cosf(sw + PI_F) * 1.4f * amp;
        add_part(c, P(0, 16, -2, 0, -2, 4, 6, 4, -3, 12,  7, a, 0, 0, false, 0.5f));
        add_part(c, P(0, 16, -2, 0, -2, 4, 6, 4,  3, 12,  7, b, 0, 0, false, 0.5f));
        add_part(c, P(0, 16, -2, 0, -2, 4, 6, 4, -3, 12, -5, b, 0, 0, false, 0.5f));
        add_part(c, P(0, 16, -2, 0, -2, 4, 6, 4,  3, 12, -5, a, 0, 0, false, 0.5f));
        break; }

    case VE_COW: {
        add_part(c, P(0, 0, -4, -4, -6, 8, 8, 6, 0, 4, -8, pitch));
        add_part(c, P(22, 0, -5, -5, -5, 1, 3, 1, 0, 4, -8, pitch));                  // horns
        add_part(c, P(22, 0, 4, -5, -5, 1, 3, 1, 0, 4, -8, pitch));
        add_part(c, P(18, 4, -6, -10, -7, 12, 18, 10, 0, 5, 2, PI_F / 2));
        add_part(c, P(52, 0, -2, 2, -8, 4, 6, 1, 0, 5, 2, PI_F / 2));                 // udder
        quad_legs(c, sw, amp, 0, 16, 4, 12, 4, 4, 12, -6, 7);
        break; }

    case VE_CHICKEN: {
        add_part(c, P(0, 0, -2, -6, -2, 4, 6, 3, 0, 15, -4, pitch));
        add_part(c, P(14, 0, -2, -4, -4, 4, 2, 2, 0, 15, -4, pitch));                 // bill
        add_part(c, P(14, 4, -1, -2, -3, 2, 2, 2, 0, 15, -4, pitch));                 // wattle
        add_part(c, P(0, 9, -3, -4, -3, 6, 8, 6, 0, 16, 0, PI_F / 2));
        float a = cosf(sw) * 1.4f * amp, b = cosf(sw + PI_F) * 1.4f * amp;
        add_part(c, P(26, 0, -1, 0, -3, 3, 5, 3, -2, 19, 1, a));
        add_part(c, P(26, 0, -1, 0, -3, 3, 5, 3,  1, 19, 1, b));
        add_part(c, P(24, 13, 0, 0, -3, 1, 4, 6, -4, 13, 0));
        add_part(c, P(24, 13, -1, 0, -3, 1, 4, 6, 4, 13, 0));
        break; }


    case VE_WOLF: {
        // Java's wolf is built 1 px off-centre; +1 on every pivot x centres it.
        add_part(c, P(0, 0, -3, -3, -2, 6, 6, 4, 0, 13.5f, -7, pitch));                // head
        add_part(c, P(16, 14, -3, -5, 0, 2, 2, 1, 0, 13.5f, -7, pitch));               // ears
        add_part(c, P(16, 14, 1, -5, 0, 2, 2, 1, 0, 13.5f, -7, pitch));
        add_part(c, P(0, 10, -1.5f, 0, -5, 3, 3, 4, 0, 13.5f, -7, pitch));             // snout
        add_part(c, P(18, 14, -4, -2, -3, 6, 9, 6, 1, 14, 2, PI_F / 2));               // body
        add_part(c, P(21, 0, -4, -3, -3, 8, 6, 7, 0, 14, -3, PI_F / 2));               // mane
        float a = cosf(sw) * 1.4f * amp, b = cosf(sw + PI_F) * 1.4f * amp;
        add_part(c, P(0, 18, -1, 0, -1, 2, 8, 2, -1.5f, 16, 7, a));
        add_part(c, P(0, 18, -1, 0, -1, 2, 8, 2,  1.5f, 16, 7, b));
        add_part(c, P(0, 18, -1, 0, -1, 2, 8, 2, -1.5f, 16, -4, b));
        add_part(c, P(0, 18, -1, 0, -1, 2, 8, 2,  1.5f, 16, -4, a));
        add_part(c, P(9, 18, -1, 0, -1, 2, 8, 2, 0, 12, 8, PI_F / 5));                 // tail
        break; }

    case VE_SPIDER: {
        add_part(c, P(32, 4, -4, -4, -8, 8, 8, 8, 0, 9, -3, pitch));
        add_part(c, P(0, 0, -3, -3, -3, 6, 6, 6, 0, 9, 0));
        add_part(c, P(0, 12, -5, -4, -6, 10, 8, 12, 0, 9, 9));
        const float yaw8[4] = { PI_F / 4, PI_F / 8, -PI_F / 8, -PI_F / 4 };
        const float zr = PI_F / 4;
        const float zoff[4] = { 2, 1, 0, -1 };
        for (int i = 0; i < 4; i++) {
            float w = sinf(sw * 2 + i * PI_F / 2) * 0.4f * amp;
            add_part(c, P(18, 0, -15, -1, -1, 16, 2, 2, -4, 9, zoff[i], 0, yaw8[i] + w, -zr));
            add_part(c, P(18, 0, -1, -1, -1, 16, 2, 2,  4, 9, zoff[i], 0, -yaw8[i] - w, zr, true));
        }
        break; }
    default: return false;
    }
    return true;
}
