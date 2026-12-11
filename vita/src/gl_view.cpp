#include "gl_view.h"
#include <vitaGL.h>
#include <math.h>
#include <unordered_map>
#include "mesh.h"
#include "mobmodel.h"
#include "itemicon.h"
#include "container_ui.h"
#include "platform.h"
#include "stb_image.h"

namespace glview {
namespace {
const int W = 960, H = 544;
const float FAR_PLANE = 110.0f, NEAR_PLANE = 0.1f, FOV_DEG = 70.0f, EYE = 1.62f;
const uint64_t REBUILD_BUDGET_US = 8000;       // max mesh time per frame

struct GpuMesh { GLuint vbo = 0; uint32_t opaque = 0, total = 0; };
std::unordered_map<uint64_t, GpuMesh> g_mesh;
std::vector<uint64_t> g_pending;
ColumnMesh g_tmp;
GLuint g_atlas = 0;
int g_atlas_w = 256, g_atlas_h = 256;
bool g_textured = false, g_cull = true;

// Loads the user's own terrain.png from the Vita (never shipped in the VPK or the repo).
bool load_atlas() {
    int w = 0, h = 0, n = 0;
    unsigned char* px = stbi_load("ux0:data/vitabridge/terrain2.png", &w, &h, &n, 4);   // bigger atlas if present
    if (!px) px = stbi_load("ux0:data/vitabridge/terrain.png", &w, &h, &n, 4);
    if (!px) { plat::log("terrain.png not found/readable in ux0:data/vitabridge -> flat colours (%s)", stbi_failure_reason()); return false; }
    plat::log("terrain atlas loaded %dx%d", w, h);
    mesh_set_atlas_rows(h / 16);
    g_atlas_w = w; g_atlas_h = h;
    glGenTextures(1, &g_atlas);
    glBindTexture(GL_TEXTURE_2D, g_atlas);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    stbi_image_free(px);
    return true;
}

void drop(GpuMesh& m) { if (m.vbo) { glDeleteBuffers(1, &m.vbo); m.vbo = 0; } m.opaque = m.total = 0; }

void rebuild(const World& w, uint64_t key) {
    int cx = (int)(int32_t)(key >> 32), cz = (int)(int32_t)(uint32_t)key;
    build_column_mesh(w, cx, cz, g_tmp);
    GpuMesh& m = g_mesh[key];
    drop(m);
    if (g_tmp.v.empty()) { g_mesh.erase(key); return; }
    glGenBuffers(1, &m.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, m.vbo);
    glBufferData(GL_ARRAY_BUFFER, g_tmp.v.size() * sizeof(MeshVert), g_tmp.v.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    m.opaque = g_tmp.opaque_count; m.total = (uint32_t)g_tmp.v.size();
}

void perspective(float fov_deg, float aspect, float n, float f) {
    float t = 1.0f / tanf(fov_deg * 3.14159265f / 360.0f);
    float m[16] = { t / aspect, 0, 0, 0,   0, t, 0, 0,   0, 0, (f + n) / (n - f), -1,   0, 0, 2 * f * n / (n - f), 0 };
    glMatrixMode(GL_PROJECTION); glLoadMatrixf(m);
}

// Right-handed look-along matrix (column-major) for eye + forward vector.
void look(float ex, float ey, float ez, float fx, float fy, float fz, float yaw) {
    // right comes from yaw alone, so it stays valid when looking straight up or down
    float rx = -cosf(yaw), rz = -sinf(yaw);
    float ry = 0;
    float ux = ry * fz - rz * fy, uy = rz * fx - rx * fz, uz = rx * fy - ry * fx;   // up = right x forward
    float m[16] = {
        rx, ux, -fx, 0,
        ry, uy, -fy, 0,
        rz, uz, -fz, 0,
        -(rx * ex + ry * ey + rz * ez), -(ux * ex + uy * ey + uz * ez), (fx * ex + fy * ey + fz * ez), 1 };
    glMatrixMode(GL_MODELVIEW); glLoadMatrixf(m);
}

// A small textured cube centred on (cx, cy+hw, cz), spun about Y. Tiles index the terrain atlas.
void item_cube(std::vector<MeshVert>& out, float cx, float cy, float cz, float hw, float spin,
               int ttop, int tbot, int tside, int r, int g, int b) {
    const float c = cosf(spin), sn = sinf(spin);
    const int rows = mesh_atlas_rows();
    auto vert = [&](float lx, float ly, float lz, int tile, float u, float v, float shade) {
        float x = lx * c - lz * sn, z = lx * sn + lz * c;
        float u0 = (float)(tile % 16) / 16.0f, v0 = (float)(tile / 16) / (float)rows;
        uint8_t k = (uint8_t)(255 * shade);
        return MeshVert{ cx + x, cy + hw + ly, cz + z, (uint8_t)(r * k / 255), (uint8_t)(g * k / 255), (uint8_t)(b * k / 255), 255,
                         u0 + (0.0006f + u * (1 - 0.0012f)) / 16.0f, v0 + (0.0006f + v * (1 - 0.0012f)) / (float)rows };
    };
    struct F { int tile; float shade; float p[4][3]; };
    const F faces[6] = {
        { ttop,  1.00f, {{-1, 1,-1},{-1, 1, 1},{ 1, 1, 1},{ 1, 1,-1}} },
        { tbot,  0.50f, {{-1,-1,-1},{ 1,-1,-1},{ 1,-1, 1},{-1,-1, 1}} },
        { tside, 0.80f, {{ 1,-1,-1},{ 1, 1,-1},{ 1, 1, 1},{ 1,-1, 1}} },
        { tside, 0.80f, {{-1,-1, 1},{-1, 1, 1},{-1, 1,-1},{-1,-1,-1}} },
        { tside, 0.65f, {{ 1,-1, 1},{ 1, 1, 1},{-1, 1, 1},{-1,-1, 1}} },
        { tside, 0.65f, {{-1,-1,-1},{-1, 1,-1},{ 1, 1,-1},{ 1,-1,-1}} },
    };
    const float uv[4][2] = { {0, 1}, {0, 0}, {1, 0}, {1, 1} };            // side faces: bottom-left, top-left, top-right, bottom-right
    const float uvt[4][2] = { {0, 0}, {0, 1}, {1, 1}, {1, 0} };           // top/bottom
    for (int fi = 0; fi < 6; fi++) {
        MeshVert q[4];
        for (int i = 0; i < 4; i++) {
            const float* uvp = fi < 2 ? uvt[i] : uv[i];
            q[i] = vert(faces[fi].p[i][0] * hw, faces[fi].p[i][1] * hw, faces[fi].p[i][2] * hw, faces[fi].tile, uvp[0], uvp[1], faces[fi].shade);
        }
        out.push_back(q[0]); out.push_back(q[1]); out.push_back(q[2]);
        out.push_back(q[0]); out.push_back(q[2]); out.push_back(q[3]);
    }
}


// ---------------------------------------------------------------- HUD (hearts, food, hotbar, text)
struct Tex2D { GLuint id = 0; int w = 0, h = 0; bool tried = false; };
Tex2D g_icons, g_gui, g_font, g_items, g_sun, g_moon;
uint8_t g_gw[256];                       // glyph widths from the font sheet (23x20 grid of 8x8 cells)

bool load_tex2d(Tex2D& t, const char* path, bool font = false) {
    if (t.tried) return t.id != 0;
    t.tried = true;
    int w = 0, h = 0, n = 0;
    unsigned char* px = stbi_load(path, &w, &h, &n, 4);
    if (!px) { plat::log("HUD image missing: %s", path); return false; }
    if (font) {
        for (int c = 0; c < 256; c++) {
            int cx = (c % 23) * 8, cy = (c / 23) * 8, wid = 0;
            if (cx + 8 <= w && cy + 8 <= h)
                for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++)
                    if (px[((cy + y) * w + cx + x) * 4 + 3] > 40 && x + 1 > wid) wid = x + 1;
            g_gw[c] = (uint8_t)(wid ? wid : 3);       // blank cell (space) = 3 px
        }
    }
    glGenTextures(1, &t.id);
    glBindTexture(GL_TEXTURE_2D, t.id);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    stbi_image_free(px);
    t.w = w; t.h = h;
    plat::log("HUD image %s loaded %dx%d", path, w, h);
    return true;
}

// Source rect (sx,sy,sw,sh in texels) -> screen rect (dx,dy,dw,dh in pixels).
void spr(std::vector<MeshVert>& v, const Tex2D& t, float sx, float sy, float sw, float sh,
         float dx, float dy, float dw, float dh, uint8_t r = 255, uint8_t g = 255, uint8_t b = 255, uint8_t a = 255) {
    float u0 = sx / t.w, v0 = sy / t.h, u1 = (sx + sw) / t.w, v1 = (sy + sh) / t.h;
    MeshVert q[4] = { {dx, dy, 0, r, g, b, a, u0, v0}, {dx + dw, dy, 0, r, g, b, a, u1, v0},
                      {dx + dw, dy + dh, 0, r, g, b, a, u1, v1}, {dx, dy + dh, 0, r, g, b, a, u0, v1} };
    v.push_back(q[0]); v.push_back(q[1]); v.push_back(q[2]); v.push_back(q[0]); v.push_back(q[2]); v.push_back(q[3]);
}

float text_width(const char* s, float scale) {
    float x = 0;
    for (; *s; s++) x += (g_gw[(uint8_t)*s] + 1) * scale;
    return x;
}

void text(std::vector<MeshVert>& v, const char* s, float x, float y, float scale, uint8_t a = 255, uint8_t col = 255) {
    for (int pass = 0; pass < 2; pass++) {                         // pass 0 = drop shadow
        float cx = x + (pass == 0 ? scale : 0), cy = y + (pass == 0 ? scale : 0);
        uint8_t c = pass == 0 ? 50 : col;
        for (const char* p = s; *p; p++) {
            uint8_t ch = (uint8_t)*p;
            if (ch != ' ') spr(v, g_font, (float)((ch % 23) * 8), (float)((ch / 23) * 8), 8, 8, cx, cy, 8 * scale, 8 * scale, c, c, c, a);
            cx += (g_gw[ch] + 1) * scale;
        }
    }
}

void draw_hud(Game& g, uint64_t now_us, float W, float H) {
    static std::vector<MeshVert> vi, vg, vf;
    vi.clear(); vg.clear(); vf.clear();
    const bool have_icons = load_tex2d(g_icons, "ux0:data/vitabridge/icons.png");
    const bool have_gui   = load_tex2d(g_gui,   "ux0:data/vitabridge/gui.png");
    const bool have_font  = load_tex2d(g_font,  "ux0:data/vitabridge/font.png", true);
    const float S = 2.0f;
    const float x0 = floorf(W / 2 - 91 * S), y0 = H - 22 * S - 4;

    if (have_gui) {
        spr(vg, g_gui, 0, 0, 182, 22, x0, y0, 182 * S, 22 * S);
        spr(vg, g_gui, 0, 22, 24, 24, x0 + (g.slot * 20 - 1) * S, y0 - 1 * S, 24 * S, 24 * S);
    }
    if (have_icons) {
        int hp = g.world.last_state.health, food = g.world.last_state.food;
        if (hp > 20) hp = 20;
        if (food > 20) food = 20;
        const float hy = y0 - 11 * S;
        for (int i = 0; i < 10; i++) {
            float hx = x0 + i * 8 * S;
            spr(vi, g_icons, 16, 0, 9, 9, hx, hy, 9 * S, 9 * S);
            if (hp >= i * 2 + 2) spr(vi, g_icons, 52, 0, 9, 9, hx, hy, 9 * S, 9 * S);
            else if (hp == i * 2 + 1) spr(vi, g_icons, 61, 0, 9, 9, hx, hy, 9 * S, 9 * S);
            float fx = x0 + 182 * S - 9 * S - i * 8 * S;
            spr(vi, g_icons, 16, 27, 9, 9, fx, hy, 9 * S, 9 * S);
            if (food >= i * 2 + 2) spr(vi, g_icons, 52, 27, 9, 9, fx, hy, 9 * S, 9 * S);
            else if (food == i * 2 + 1) spr(vi, g_icons, 61, 27, 9, 9, fx, hy, 9 * S, 9 * S);
        }
    }
    load_tex2d(g_items, "ux0:data/vitabridge/items.png");
    static std::vector<MeshVert> va, vit, vd;
    va.clear(); vit.clear(); vd.clear();
    Tex2D at; at.id = g_atlas; at.w = g_atlas_w; at.h = g_atlas_h;
    const float ts_px = g_atlas_w / 16.0f;
    for (int i = 0; i < 9; i++) {
        const auto& hs = g.world.hotbar[i];
        if (!hs.id) continue;
        float ix = x0 + (i * 20 + 3) * S, iy = y0 + 3 * S;
        int tt, tb, ts, cr, cg, cb, row, col;
        if (hs.id < 256) {
            if (g_atlas && mesh_item_block((uint8_t)hs.id, tt, tb, ts, cr, cg, cb))
                spr(va, at, (ts % 16) * ts_px, (ts / 16) * ts_px, ts_px, ts_px, ix, iy, 16 * S, 16 * S, (uint8_t)cr, (uint8_t)cg, (uint8_t)cb);
        } else if (g_items.id && item_icon(hs.id, hs.dmg, row, col)) {
            spr(vit, g_items, col * 16.0f, row * 16.0f, 16, 16, ix, iy, 16 * S, 16 * S);
        }
    }
    if (g.dead()) {                                                           // red wash over the whole screen (colour only, no texture)
        MeshVert a{0, 0, 0, 150, 0, 0, 110, 0, 0}, b{(float)W, 0, 0, 150, 0, 0, 110, 0, 0},
                 c{(float)W, (float)H, 0, 150, 0, 0, 110, 0, 0}, d{0, (float)H, 0, 150, 0, 0, 110, 0, 0};
        vd.push_back(a); vd.push_back(b); vd.push_back(c); vd.push_back(a); vd.push_back(c); vd.push_back(d);
    }
    if (have_font) {
        for (int i = 0; i < 9; i++) {
            const auto& hs = g.world.hotbar[i];
            if (!hs.id || hs.count < 2) continue;
            char cb2[8]; snprintf(cb2, sizeof(cb2), "%d", hs.count);
            float tx = x0 + (i * 20 + 19) * S - text_width(cb2, S) + S, ty = y0 + 12 * S;
            text(vf, cb2, tx, ty, S);
        }
        if (g.dead()) {
            const char* t1 = "You died!"; const char* t2 = "Press X to respawn";
            text(vf, t1, (W - text_width(t1, 6)) / 2, H / 2 - 70, 6);
            text(vf, t2, (W - text_width(t2, 3)) / 2, H / 2 + 10, 3);
        }
    }
    if (have_font) {
        char buf[96];
        static uint64_t last_us = 0; static float fps = 0;
        if (last_us && now_us > last_us) fps = fps * 0.9f + (1e6f / (float)(now_us - last_us)) * 0.1f;
        last_us = now_us;
        snprintf(buf, sizeof(buf), "XYZ %.1f %.1f %.1f", g.me.x, g.me.y, g.me.z);
        text(vf, buf, 6, 6, 2);
        snprintf(buf, sizeof(buf), "%d fps  %u ms", (int)(fps + 0.5f), (unsigned)g.ping_ms);
        text(vf, buf, 6, 24, 2);
        float cy = y0 - 11 * S - 14 - 20;                                       // chat above the hearts, newest at the bottom
        for (int i = 0; i < 6; i++) {
            const auto& c = g.world.chat[i];
            if (!c.text[0] || now_us - c.at_us > 9000000ull) continue;
            float age = (float)(now_us - c.at_us) / 1e6f;
            uint8_t al = age < 7.0f ? 255 : (uint8_t)(255 * (9.0f - age) / 2.0f);
            text(vf, c.text, 6, cy, 2, al);
            cy -= 18;
        }
    }

    glEnable(GL_TEXTURE_2D); glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    auto flush = [&](std::vector<MeshVert>& v, const Tex2D& t) {
        if (v.empty() || !t.id) return;
        glBindTexture(GL_TEXTURE_2D, t.id);
        glVertexPointer(3, GL_FLOAT, sizeof(MeshVert), &v[0].x);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(MeshVert), &v[0].r);
        glTexCoordPointer(2, GL_FLOAT, sizeof(MeshVert), &v[0].u);
        glDrawArrays(GL_TRIANGLES, 0, (int)v.size());
    };
    flush(vg, g_gui); flush(vi, g_icons);
    { Tex2D at2; at2.id = g_atlas; at2.w = g_atlas_w; at2.h = g_atlas_h; flush(va, at2); }
    flush(vit, g_items);
    glDisable(GL_TEXTURE_2D);
    if (!vd.empty()) { glVertexPointer(3, GL_FLOAT, sizeof(MeshVert), &vd[0].x); glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(MeshVert), &vd[0].r); glDrawArrays(GL_TRIANGLES, 0, (int)vd.size()); }
    glEnable(GL_TEXTURE_2D);
    flush(vf, g_font);
    glDisable(GL_BLEND); glDisableClientState(GL_TEXTURE_COORD_ARRAY); glDisable(GL_TEXTURE_2D);
}

// Flat item icon standing in the world, spinning, visible from both sides. (row, col) in items.png.
void item_sprite(std::vector<MeshVert>& out, float cx, float cy, float cz, float hw, float spin, int row, int col) {
    const float c = cosf(spin), sn = sinf(spin);
    const float u0 = col / 16.0f, v0 = row / 16.0f, u1 = u0 + 1 / 16.0f, v1 = v0 + 1 / 16.0f;
    auto v = [&](float lx, float ly, float u, float vv) {
        return MeshVert{ cx + lx * c, cy + hw + ly, cz + lx * sn, 255, 255, 255, 255, u, vv };
    };
    MeshVert a = v(-hw, -hw, u0, v1), b = v(hw, -hw, u1, v1), cc = v(hw, hw, u1, v0), d = v(-hw, hw, u0, v0);
    out.push_back(a); out.push_back(b); out.push_back(cc); out.push_back(a); out.push_back(cc); out.push_back(d);
    out.push_back(b); out.push_back(a); out.push_back(d); out.push_back(b); out.push_back(d); out.push_back(cc);
}

// Sun and moon: flat squares far away along the sun's arc, drawn first with no depth writes.
void draw_sky_bodies(const Tex2D& tex, float ex, float ey, float ez, float angle, float size) {
    if (!tex.id) return;
    float dx = -sinf(angle), dy = cosf(angle);
    float ux = 0, uy = 0, uz = 1;                        // along the z axis
    float vx = dy, vy = -dx;                             // perpendicular to (dir, u)
    float cx = ex + dx * 90, cy = ey + dy * 90, cz = ez;
    MeshVert q[4] = {
        { cx - ux * size - vx * size, cy - vy * size, cz - uz * size, 255, 255, 255, 255, 0, 1 },
        { cx - ux * size + vx * size, cy + vy * size, cz - uz * size, 255, 255, 255, 255, 1, 1 },
        { cx + ux * size + vx * size, cy + vy * size, cz + uz * size, 255, 255, 255, 255, 1, 0 },
        { cx + ux * size - vx * size, cy - vy * size, cz + uz * size, 255, 255, 255, 255, 0, 0 } };
    MeshVert t[6] = { q[0], q[1], q[2], q[0], q[2], q[3] };
    glBindTexture(GL_TEXTURE_2D, tex.id);
    glVertexPointer(3, GL_FLOAT, sizeof(MeshVert), &t[0].x);
    glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(MeshVert), &t[0].r);
    glTexCoordPointer(2, GL_FLOAT, sizeof(MeshVert), &t[0].u);
    glDrawArrays(GL_TRIANGLES, 0, 6);
}

// Container screen (inventory, crafting table, furnace, chests): a plain panel with 18-unit slot cells.
void draw_container(Game& g, float W, float H) {
    const World::Container& c = g.world.container;
    if (!c.open) return;
    static std::vector<MeshVert> vr, va, vit, vf;
    vr.clear(); va.clear(); vit.clear(); vf.clear();
    UiSlot ls[255];
    const int ph = ui_layout(c.type, c.n, ls);
    const float S = 2.0f, pw = 176 * S, phh = ph * S;
    const float px = floorf((W - pw) / 2), py = floorf((H - phh) / 2);
    auto rect = [&](float x, float y, float w, float h, uint8_t r, uint8_t gg, uint8_t b, uint8_t a) {
        MeshVert q0{x, y, 0, r, gg, b, a, 0, 0}, q1{x + w, y, 0, r, gg, b, a, 0, 0}, q2{x + w, y + h, 0, r, gg, b, a, 0, 0}, q3{x, y + h, 0, r, gg, b, a, 0, 0};
        vr.push_back(q0); vr.push_back(q1); vr.push_back(q2); vr.push_back(q0); vr.push_back(q2); vr.push_back(q3);
    };
    Tex2D at; at.id = g_atlas; at.w = g_atlas_w; at.h = g_atlas_h;
    const float ts_px = g_atlas_w / 16.0f;
    auto icon = [&](const World::HotSlot& hs, float ix, float iy) {
        int tt, tb, ts, cr, cg, cb, row, col;
        if (hs.id < 256) {
            if (g_atlas && mesh_item_block((uint8_t)hs.id, tt, tb, ts, cr, cg, cb))
                spr(va, at, (ts % 16) * ts_px, (ts / 16) * ts_px, ts_px, ts_px, ix, iy, 16 * S, 16 * S, (uint8_t)cr, (uint8_t)cg, (uint8_t)cb);
        } else if (g_items.id && item_icon(hs.id, hs.dmg, row, col)) {
            spr(vit, g_items, col * 16.0f, row * 16.0f, 16, 16, ix, iy, 16 * S, 16 * S);
        }
    };
    rect(0, 0, W, H, 0, 0, 0, 120);
    rect(px - 2 * S, py - 2 * S, pw + 4 * S, phh + 4 * S, 30, 30, 30, 255);
    rect(px, py, pw, phh, 198, 198, 198, 255);
    for (int i = 0; i < c.n; i++) {
        float sx = px + ls[i].x * S, sy = py + ls[i].y * S;
        bool sel = (i == g.ui_sel);
        rect(sx - S, sy - S, 18 * S, 18 * S, 255, 255, 255, 255);
        rect(sx - S, sy - S, 17 * S, 17 * S, 55, 55, 55, 255);
        if (sel) rect(sx - S, sy - S, 18 * S, 18 * S, 255, 220, 60, 255);
        rect(sx, sy, 16 * S, 16 * S, sel ? 175 : 139, sel ? 175 : 139, sel ? 150 : 139, 255);
    }
    for (int i = 0; i < c.n; i++) {
        const auto& hs = c.slots[i];
        if (!hs.id) continue;
        float sx = px + ls[i].x * S, sy = py + ls[i].y * S;
        icon(hs, sx, sy);
        if (hs.count > 1) {
            char b[8]; snprintf(b, sizeof(b), "%d", hs.count);
            text(vf, b, sx + 17 * S - text_width(b, S), sy + 9 * S, S);
        }
    }
    if (c.cursor.id && g.ui_sel < c.n) {                                       // the stack being carried
        float sx = px + ls[g.ui_sel].x * S + 6 * S, sy = py + ls[g.ui_sel].y * S + 6 * S;
        icon(c.cursor, sx, sy);
        if (c.cursor.count > 1) {
            char b[8]; snprintf(b, sizeof(b), "%d", c.cursor.count);
            text(vf, b, sx + 17 * S - text_width(b, S), sy + 9 * S, S);
        }
    }
    if (c.type != 254) {
        const char* t = c.title[0] ? c.title : c.type == 1 ? "Crafting" : c.type == 2 ? "Furnace" : "Container";
        text(vf, t, px + 8 * S, py + 6 * S, S, 255, 70);
    }
    const char* hint = "X pick up   Square half   Triangle quick move   O close";
    text(vf, hint, (W - text_width(hint, 2)) / 2, py + phh + 8, 2);

    glDisable(GL_TEXTURE_2D); glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glVertexPointer(3, GL_FLOAT, sizeof(MeshVert), &vr[0].x);
    glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(MeshVert), &vr[0].r);
    glDrawArrays(GL_TRIANGLES, 0, (int)vr.size());
    glEnable(GL_TEXTURE_2D); glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    auto flush = [&](std::vector<MeshVert>& v, const Tex2D& t) {
        if (v.empty() || !t.id) return;
        glBindTexture(GL_TEXTURE_2D, t.id);
        glVertexPointer(3, GL_FLOAT, sizeof(MeshVert), &v[0].x);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(MeshVert), &v[0].r);
        glTexCoordPointer(2, GL_FLOAT, sizeof(MeshVert), &v[0].u);
        glDrawArrays(GL_TRIANGLES, 0, (int)v.size());
    };
    flush(va, at); flush(vit, g_items); flush(vf, g_font);
    glDisable(GL_BLEND); glDisableClientState(GL_TEXTURE_COORD_ARRAY); glDisable(GL_TEXTURE_2D);
}

void box(std::vector<MeshVert>& out, float cx, float y0, float cz, float hw, float h, uint8_t r, uint8_t g, uint8_t b) {
    static const int F[6][4][3] = {
        {{0,1,0},{0,1,1},{1,1,1},{1,1,0}}, {{0,0,0},{1,0,0},{1,0,1},{0,0,1}}, {{1,0,0},{1,1,0},{1,1,1},{1,0,1}},
        {{0,0,0},{0,0,1},{0,1,1},{0,1,0}}, {{0,0,1},{1,0,1},{1,1,1},{0,1,1}}, {{0,0,0},{0,1,0},{1,1,0},{1,0,0}} };
    static const float S[6] = {1.0f, 0.5f, 0.8f, 0.8f, 0.65f, 0.65f};
    for (int f = 0; f < 6; f++) {
        MeshVert q[4];
        for (int i = 0; i < 4; i++)
            q[i] = { cx - hw + F[f][i][0] * 2 * hw, y0 + F[f][i][1] * h, cz - hw + F[f][i][2] * 2 * hw,
                     (uint8_t)(r * S[f]), (uint8_t)(g * S[f]), (uint8_t)(b * S[f]), 255 };
        out.push_back(q[0]); out.push_back(q[1]); out.push_back(q[2]);
        out.push_back(q[0]); out.push_back(q[2]); out.push_back(q[3]);
    }
}

void draw_array(const MeshVert* v, int count) {
    glVertexPointer(3, GL_FLOAT, sizeof(MeshVert), &v[0].x);
    glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(MeshVert), &v[0].r);
    glDrawArrays(GL_TRIANGLES, 0, count);
}

// ---- mob skins: ux0:data/vitabridge/mob/<name>.png, loaded on first use, cached ----
struct MobTex { GLuint tex = 0; int w = 0, h = 0; bool tried = false; };
MobTex g_mob[32];

const MobTex* mob_tex(uint16_t type) {
    if (type >= 32) return nullptr;
    MobTex& m = g_mob[type];
    if (!m.tried) {
        m.tried = true;
        const char* file = mob_skin_file(type);
        if (file) {
            char path[128];
            snprintf(path, sizeof(path), "ux0:data/vitabridge/mob/%s", file);
            int w = 0, h = 0, n = 0;
            unsigned char* px = stbi_load(path, &w, &h, &n, 4);
            if (!px && type == VE_PLAYER) px = stbi_load("ux0:data/vitabridge/mob/char.png", &w, &h, &n, 4);
            if (px) {
                glGenTextures(1, &m.tex);
                glBindTexture(GL_TEXTURE_2D, m.tex);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                stbi_image_free(px);
                m.w = w; m.h = h;
                plat::log("mob skin %s loaded %dx%d", file, w, h);
            } else {
                plat::log("mob skin %s not found -> box", file);
            }
        }
    }
    return m.tex ? &m : nullptr;
}
} // namespace

bool init() {
    // Leave 16 MB of RAM for everything that isn't the GPU; vitaGL takes the rest as its pool.
    // NOTE: vitaGL returns GL_TRUE only when it had to LOWER the resolution, and GL_FALSE on a
    // normal successful init. So the return value is not an error flag; ignore it.
    vglInitExtended(0x800000, W, H, 0x1000000, SCE_GXM_MULTISAMPLE_NONE);
    glClearColor(0.55f, 0.72f, 1.0f, 1.0f);
    glEnable(GL_DEPTH_TEST);
    glFrontFace(GL_CCW);
    glCullFace(GL_BACK);
    g_textured = load_atlas();
    mesh_set_textured(g_textured);
    return true;
}

void toggle_cull() { g_cull = !g_cull; plat::log("back-face culling %s", g_cull ? "on" : "off"); }

void draw(Game& g, uint64_t now_us) {
    // 1) rebuild a few columns per frame, within a time budget
    std::vector<uint64_t>& d = g.world.dirty_chunks();
    for (uint64_t k : d) g_pending.push_back(k);
    d.clear();
    uint64_t t0 = plat::time_us();
    while (!g_pending.empty() && plat::time_us() - t0 < REBUILD_BUDGET_US) {
        rebuild(g.world, g_pending.back());
        g_pending.pop_back();
    }

    // 2) camera from the blended local player
    float a = g.step.alpha(); if (a > 1) a = 1;
    float ex = g.me.px + (g.me.x - g.me.px) * a, ey = g.me.py + (g.me.y - g.me.py) * a + EYE, ez = g.me.pz + (g.me.z - g.me.pz) * a;
    float yaw = g.me.yaw * 3.14159265f / 180.0f, pit = g.me.pitch * 3.14159265f / 180.0f;
    float fx = -sinf(yaw) * cosf(pit), fy = -sinf(pit), fz = cosf(yaw) * cosf(pit);

    // Sky: time of day (0 = dawn, 6000 = noon, 12000 = dusk, 18000 = midnight)
    uint32_t dt = g.world.day_time ? (uint32_t)(g.world.day_time % 24000u) : 6000u;
    float sun_a = ((float)dt - 6000.0f) / 24000.0f * 6.2831853f;       // 0 = overhead
    float bright = cosf(sun_a) * 2.0f + 0.5f; if (bright < 0) bright = 0; if (bright > 1) bright = 1;
    glViewport(0, 0, W, H);
    glClearColor(0.01f + 0.54f * bright, 0.02f + 0.70f * bright, 0.06f + 0.94f * bright, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    perspective(FOV_DEG, (float)W / H, NEAR_PLANE, FAR_PLANE);
    look(ex, ey, ez, fx, fy, fz, yaw);
    if (g_sun.tried == false) { load_tex2d(g_sun, "ux0:data/vitabridge/sun.png"); load_tex2d(g_moon, "ux0:data/vitabridge/moon.png"); }
    if (g_sun.id || g_moon.id) {
        glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
        glEnable(GL_TEXTURE_2D); glEnableClientState(GL_VERTEX_ARRAY); glEnableClientState(GL_COLOR_ARRAY); glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        draw_sky_bodies(g_sun, ex, ey, ez, sun_a, 14.0f);
        draw_sky_bodies(g_moon, ex, ey, ez, sun_a + 3.1415927f, 12.0f);
        glDisable(GL_BLEND); glDisableClientState(GL_TEXTURE_COORD_ARRAY); glDisable(GL_TEXTURE_2D);
        glEnable(GL_DEPTH_TEST);
    }

    // 3) visible columns, nearest-agnostic (depth buffer sorts opaque)
    std::vector<const GpuMesh*> vis;
    float hl = sqrtf(fx * fx + fz * fz); float hx = hl > 1e-4f ? fx / hl : 0, hz = hl > 1e-4f ? fz / hl : 1;
    for (auto& kv : g_mesh) {
        int cx = (int)(int32_t)(kv.first >> 32), cz = (int)(int32_t)(uint32_t)kv.first;
        float dx = cx * 16 + 8 - ex, dz = cz * 16 + 8 - ez, dist = sqrtf(dx * dx + dz * dz);
        if (dist > FAR_PLANE) continue;
        // Behind / far to the side. Skipped when looking steeply up or down: the horizontal
        // direction means nothing then (this is what made the ground vanish when looking at the sky).
        if (hl > 0.5f && dist > 24.0f && (dx * hx + dz * hz) / dist < 0.3f) continue;
        vis.push_back(&kv.second);
    }

    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    if (g_cull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (g_textured) {
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, g_atlas);
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    }
    // opaque pass (alpha test cuts out glass and similar)
    glDisable(GL_BLEND);
    if (g_textured) { glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GREATER, 0.5f); }
    for (const GpuMesh* m : vis) {
        if (!m->opaque) continue;
        glBindBuffer(GL_ARRAY_BUFFER, m->vbo);
        glVertexPointer(3, GL_FLOAT, sizeof(MeshVert), (const void*)0);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(MeshVert), (const void*)12);
        if (g_textured) glTexCoordPointer(2, GL_FLOAT, sizeof(MeshVert), (const void*)16);
        glDrawArrays(GL_TRIANGLES, 0, m->opaque);
    }
    if (g_textured) glDisable(GL_ALPHA_TEST);
    // translucent pass (water): no depth writes, drawn from both sides
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); glDepthMask(GL_FALSE);
    for (const GpuMesh* m : vis) {
        if (m->total <= m->opaque) continue;
        glBindBuffer(GL_ARRAY_BUFFER, m->vbo);
        glVertexPointer(3, GL_FLOAT, sizeof(MeshVert), (const void*)0);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(MeshVert), (const void*)12);
        if (g_textured) glTexCoordPointer(2, GL_FLOAT, sizeof(MeshVert), (const void*)16);
        glDrawArrays(GL_TRIANGLES, m->opaque, m->total - m->opaque);
    }
    glDepthMask(GL_TRUE); glDisable(GL_BLEND);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    if (g_textured) { glDisableClientState(GL_TEXTURE_COORD_ARRAY); glDisable(GL_TEXTURE_2D); }
    glDisable(GL_CULL_FACE);

    // 4) entities: textured models where a skin is available, coloured boxes otherwise
    static std::vector<MeshVert> eb, grp[32];
    static std::vector<MeshVert> ib, isb;
    ib.clear(); isb.clear();
    load_tex2d(g_items, "ux0:data/vitabridge/items.png");
    eb.clear(); for (auto& v : grp) v.clear();
    double t = g.world.clock.render_tick(now_us);
    double secs = (double)now_us / 1e6;
    for (auto& kv : g.world.entities) {
        const RemoteEntity& re = kv.second;
        Snapshot s = re.interp.sample(t), p = re.interp.sample(t - 1.0);
        float dx = s.x - p.x, dz = s.z - p.z;
        float speed = sqrtf(dx * dx + dz * dz);                         // blocks per tick
        float amp = speed * 6.0f; if (amp > 1.0f) amp = 1.0f;
        float phase = (float)(secs * 10.0) + (float)(re.eid & 15);
        const MobTex* mt = mob_tex(re.vita_type);
        const bool hurt = now_us < re.hurt_until_us;
        const size_t n0 = grp[re.vita_type < 32 ? re.vita_type : 0].size();
        const size_t n1 = grp[VE_SHEEP_FUR].size();
        auto tint_red = [&](std::vector<MeshVert>& v, size_t from) {
            for (size_t k = from; k < v.size(); k++) { v[k].g = 80; v[k].b = 80; }
        };
        if (mt && build_mob(re.vita_type, s.x, s.y, s.z, s.yaw, s.pitch, phase, amp, mt->w, mt->h, grp[re.vita_type])) {
            if (hurt) tint_red(grp[re.vita_type], n0);
            if (re.vita_type == VE_SHEEP) {                                   // wool layer over the skin
                const MobTex* ft = mob_tex(VE_SHEEP_FUR);
                if (ft) build_mob(VE_SHEEP_FUR, s.x, s.y, s.z, s.yaw, s.pitch, phase, amp, ft->w, ft->h, grp[VE_SHEEP_FUR]);
                if (ft && hurt) tint_red(grp[VE_SHEEP_FUR], n1);
            }
            continue;
        }
        if (re.vita_type == VE_ITEM) {                                    // dropped item: small spinning cube
            float bob = 0.18f + 0.06f * sinf((float)(secs * 2.5) + (float)(re.eid & 15));
            int tt, tb2, ts, cr, cg, cb, ir = 0, ic = 0;
            if (g_textured && re.item_id > 0 && re.item_id < 256 && mesh_item_block((uint8_t)re.item_id, tt, tb2, ts, cr, cg, cb)) {
                item_cube(ib, s.x, s.y + bob, s.z, 0.14f, (float)(secs * 1.6) + (float)(re.eid & 15), tt, tb2, ts, cr, cg, cb);
            } else if (re.item_id >= 256 && g_items.id && item_icon(re.item_id, re.item_dmg, ir, ic)) {
                item_sprite(isb, s.x, s.y + bob, s.z, 0.16f, (float)(secs * 1.6) + (float)(re.eid & 15), ir, ic);
            } else {
                uint32_t hh = (re.item_id ? re.item_id : 7) * 2654435761u;
                box(eb, s.x, s.y + bob, s.z, 0.12f, 0.24f, 140 + ((hh >> 8) & 100), 140 + ((hh >> 16) & 100), 140 + ((hh >> 24) & 100));
            }
            continue;
        }
        uint32_t h = re.vita_type * 2654435761u;
        box(eb, s.x, s.y, s.z, 0.3f, 1.7f, 120 + ((h >> 8) & 127), 120 + ((h >> 16) & 127), 120 + ((h >> 24) & 127));
    }
    if (!eb.empty()) draw_array(eb.data(), (int)eb.size());
    glEnable(GL_TEXTURE_2D);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GREATER, 0.5f);
    for (int ty = 0; ty < 32; ty++) {
        if (grp[ty].empty() || !g_mob[ty].tex) continue;
        glBindTexture(GL_TEXTURE_2D, g_mob[ty].tex);
        glVertexPointer(3, GL_FLOAT, sizeof(MeshVert), &grp[ty][0].x);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(MeshVert), &grp[ty][0].r);
        glTexCoordPointer(2, GL_FLOAT, sizeof(MeshVert), &grp[ty][0].u);
        glDrawArrays(GL_TRIANGLES, 0, (int)grp[ty].size());
    }
    if (!ib.empty() && g_atlas) {                                          // dropped-item cubes use the terrain atlas
        glBindTexture(GL_TEXTURE_2D, g_atlas);
        glVertexPointer(3, GL_FLOAT, sizeof(MeshVert), &ib[0].x);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(MeshVert), &ib[0].r);
        glTexCoordPointer(2, GL_FLOAT, sizeof(MeshVert), &ib[0].u);
        glDrawArrays(GL_TRIANGLES, 0, (int)ib.size());
    }
    if (!isb.empty() && g_items.id) {                                      // flat item icons (tools, food, ...)
        glEnable(GL_TEXTURE_2D); glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GREATER, 0.5f);
        glBindTexture(GL_TEXTURE_2D, g_items.id);
        glVertexPointer(3, GL_FLOAT, sizeof(MeshVert), &isb[0].x);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(MeshVert), &isb[0].r);
        glTexCoordPointer(2, GL_FLOAT, sizeof(MeshVert), &isb[0].u);
        glDrawArrays(GL_TRIANGLES, 0, (int)isb.size());
    }
    glDisable(GL_ALPHA_TEST);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glDisable(GL_TEXTURE_2D);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_VERTEX_ARRAY);

    // 5) crosshair (2D)
    glDisable(GL_DEPTH_TEST);
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, W, H, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    static const MeshVert ch[12] = {
        {W/2-9.f,H/2-1.f,0,255,255,255,255},{W/2+9.f,H/2-1.f,0,255,255,255,255},{W/2+9.f,H/2+1.f,0,255,255,255,255},
        {W/2-9.f,H/2-1.f,0,255,255,255,255},{W/2+9.f,H/2+1.f,0,255,255,255,255},{W/2-9.f,H/2+1.f,0,255,255,255,255},
        {W/2-1.f,H/2-9.f,0,255,255,255,255},{W/2+1.f,H/2-9.f,0,255,255,255,255},{W/2+1.f,H/2+9.f,0,255,255,255,255},
        {W/2-1.f,H/2-9.f,0,255,255,255,255},{W/2+1.f,H/2+9.f,0,255,255,255,255},{W/2-1.f,H/2+9.f,0,255,255,255,255} };
    glEnableClientState(GL_VERTEX_ARRAY); glEnableClientState(GL_COLOR_ARRAY);
    draw_array(ch, 12);
    glDisableClientState(GL_COLOR_ARRAY); glDisableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_VERTEX_ARRAY); glEnableClientState(GL_COLOR_ARRAY);
    draw_hud(g, now_us, (float)W, (float)H);
    draw_container(g, (float)W, (float)H);
    glDisableClientState(GL_COLOR_ARRAY); glDisableClientState(GL_VERTEX_ARRAY);
    glEnable(GL_DEPTH_TEST);

    vglSwapBuffers(GL_FALSE);
}
} // namespace glview
