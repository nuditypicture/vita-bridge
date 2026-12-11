#include "mesh.h"
#include <string.h>

void block_rgb(uint8_t id, int& r, int& g, int& b) {
    switch (id) {
        case 1:  r=125; g=125; b=125; return;   case 2:  r=95;  g=160; b=60;  return;
        case 3:  r=120; g=85;  b=55;  return;   case 4:  r=105; g=105; b=105; return;
        case 5:  r=160; g=130; b=80;  return;   case 7:  r=50;  g=50;  b=50;  return;
        case 8: case 9:   r=45;  g=80;  b=200; return;
        case 10: case 11: r=230; g=110; b=20;  return;
        case 12: r=215; g=205; b=150; return;   case 13: r=135; g=130; b=128; return;
        case 14: r=200; g=180; b=100; return;   case 15: r=160; g=130; b=110; return;
        case 16: r=60;  g=60;  b=60;  return;   case 17: r=95;  g=75;  b=45;  return;
        case 18: r=40;  g=115; b=35;  return;   case 24: r=205; g=195; b=140; return;
        case 78: case 80: r=245; g=245; b=250; return;
        case 79: r=150; g=180; b=240; return;   case 81: r=30;  g=120; b=40;  return;
        case 82: r=150; g=155; b=170; return;   case 110: r=110; g=95; b=110; return;
        default: { uint32_t h = id * 2654435761u;
                   r = 80 + ((h >> 8) & 127); g = 80 + ((h >> 16) & 127); b = 80 + ((h >> 24) & 127); return; }
    }
}
bool block_is_liquid(uint8_t id) { return id == 8 || id == 9 || id == 10 || id == 11; }


// ---- classic 16x16 terrain.png tile table -------------------------------------------------
namespace {
bool g_textured = false;

struct BT { uint8_t top, bot, side, tint; };           // tint: 0 none, 1 grass, 2 foliage
BT g_bt[256];
bool g_skip[256];                                       // not a full cube: draw nothing
bool g_tbl_ready = false;

void T(int id, int top, int bot, int side, int tint = 0) { g_bt[id] = { (uint8_t)top, (uint8_t)bot, (uint8_t)side, (uint8_t)tint }; }
void T1(int id, int all, int tint = 0) { T(id, all, all, all, tint); }

void init_tables() {
    if (g_tbl_ready) return;
    g_tbl_ready = true;
    for (int i = 0; i < 256; i++) { g_bt[i] = { 255, 255, 255, 0 }; g_skip[i] = false; }
    T1(1, 1);  T(2, 0, 2, 3, 1); T1(3, 2);  T1(4, 16); T1(5, 4);  T1(7, 17);
    T1(8, 205); T1(9, 205); T1(10, 237); T1(11, 237);
    T1(12, 18); T1(13, 19); T1(14, 32); T1(15, 33); T1(16, 34);
    T(17, 21, 21, 20); T1(18, 53, 2); T1(19, 48); T1(20, 49); T1(21, 160); T1(22, 144);
    T(23, 62, 62, 45); T(24, 176, 208, 192); T1(25, 74); T1(35, 64);
    T1(41, 23); T1(42, 22); T(43, 6, 6, 5); T(44, 6, 6, 5); T1(45, 7); T(46, 9, 10, 8);
    T(47, 4, 4, 35); T1(48, 36); T1(49, 37); T1(52, 65); T1(53, 4); T(54, 25, 25, 26);
    T1(56, 50); T1(57, 24); T(58, 43, 4, 59); T(60, 87, 2, 2); T(61, 62, 62, 45); T(62, 62, 62, 45);
    T1(67, 16); T1(73, 51); T1(74, 51); T1(78, 66); T1(79, 67); T1(80, 66); T(81, 69, 71, 70);
    T1(82, 72); T(84, 75, 74, 74); T(86, 102, 102, 118); T1(87, 103); T1(88, 104); T1(89, 105);
    T(91, 102, 102, 118); T1(97, 1); T1(108, 7); T1(125, 4); T1(126, 4); T(128, 176, 192, 192);
    // Block variants: the proxy folds metadata into ids 226..255 (see proxy/blockmap.py).
    T(226, 21, 21, 116); T(227, 21, 21, 117); T(228, 21, 21, 153); T(229, 329, 329, 328); T(230, 345, 345, 344);   // logs
    T1(231, 133, 3); T1(232, 53, 4); T1(233, 53, 2); T1(234, 53, 5); T1(235, 53, 6);                              // leaves
    T1(236, 198); T1(237, 214); T1(238, 199); T1(239, 330); T1(240, 346);                                          // planks
    { const int wool[15] = { 210, 194, 178, 162, 146, 130, 114, 225, 209, 193, 177, 161, 145, 129, 113 };      // meta 1..15
      for (int i = 0; i < 15; i++) T1(241 + i, wool[i]); }
    const int skip[] = { 6,26,27,28,29,30,31,32,33,34,36,37,38,39,40,50,51,55,59,63,64,65,66,68,69,70,71,72,75,76,77,83,
                         85,90,92,93,94,96,101,102,104,105,106,107,111,113,115,117,127,131,132,139,140,141,142,143,144,
                         145,147,148,149,150,157,160,171,175,176,178,183,184,185,186,187,188,189,190,191,192,193,194,
                         195,196,197,198,207 };
    for (int s : skip) g_skip[s] = true;
}

inline int face_tile(const BT& b, int face) { return face == 0 ? b.top : face == 1 ? b.bot : b.side; }
} // namespace

static int g_rows = 16;   // atlas height in 16px tile rows (16 = classic 256x256, 32 = 256x512)
void mesh_set_atlas_rows(int rows) { g_rows = rows < 16 ? 16 : rows; }
int mesh_atlas_rows() { return g_rows; }
bool mesh_item_block(uint8_t id, int& top, int& bot, int& side, int& r, int& g, int& b) {
    init_tables();
    if (g_skip[id]) return false;
    const BT& bt = g_bt[id];
    if (bt.side == 255) return false;
    top = bt.top; bot = bt.bot; side = bt.side;
    r = g = b = 255;
    if (bt.tint == 1) { r = 145; g = 189; b = 89; }
    else if (bt.tint == 2) { r = 100; g = 170; b = 60; }
    else if (bt.tint == 3) { r = 97; g = 153; b = 97; }
    else if (bt.tint == 4) { r = 128; g = 167; b = 85; }
    else if (bt.tint == 5) { r = 140; g = 175; b = 50; }
    else if (bt.tint == 6) { r = 75; g = 135; b = 45; }
    return true;
}
void mesh_set_textured(bool on) { g_textured = on; init_tables(); }

namespace {
const int PY = 256, PZ = 18, PX = 18;
inline int pidx(int x, int y, int z) { return (y * PZ + (z + 1)) * PX + (x + 1); }   // x,z in [-1,16]

// Face table: direction, shade, and 4 corners (counter-clockwise seen from outside).
struct Face { int dx, dy, dz; float shade; int c[4][3]; };
const Face FACES[6] = {
    { 0, 1, 0, 1.00f, {{0,1,0},{0,1,1},{1,1,1},{1,1,0}} },   // +Y
    { 0,-1, 0, 0.50f, {{0,0,0},{1,0,0},{1,0,1},{0,0,1}} },   // -Y
    { 1, 0, 0, 0.80f, {{1,0,0},{1,1,0},{1,1,1},{1,0,1}} },   // +X
    {-1, 0, 0, 0.80f, {{0,0,0},{0,0,1},{0,1,1},{0,1,0}} },   // -X
    { 0, 0, 1, 0.65f, {{0,0,1},{1,0,1},{1,1,1},{0,1,1}} },   // +Z
    { 0, 0,-1, 0.65f, {{0,0,0},{0,1,0},{1,1,0},{1,0,0}} },   // -Z
};
} // namespace

void build_column_mesh(const World& w, int cx, int cz, ColumnMesh& out) {
    static uint8_t pad[PY * PZ * PX];
    memset(pad, 0, sizeof(pad));

    bool any = false;
    for (int sy = 0; sy < 16; sy++) {
        const uint8_t* s  = w.section(cx, sy, cz);
        const uint8_t* sW = w.section(cx - 1, sy, cz), *sE = w.section(cx + 1, sy, cz);
        const uint8_t* sN = w.section(cx, sy, cz - 1), *sS = w.section(cx, sy, cz + 1);
        for (int ly = 0; ly < 16; ly++) {
            int y = sy * 16 + ly;
            for (int z = 0; z < 16; z++) {
                if (s) { memcpy(&pad[pidx(0, y, z)], &s[(ly * 16 + z) * 16], 16); any = true; }
                if (sW) pad[pidx(-1, y, z)] = sW[(ly * 16 + z) * 16 + 15];
                if (sE) pad[pidx(16, y, z)] = sE[(ly * 16 + z) * 16 + 0];
            }
            for (int x = 0; x < 16; x++) {
                if (sN) pad[pidx(x, y, -1)] = sN[(ly * 16 + 15) * 16 + x];
                if (sS) pad[pidx(x, y, 16)] = sS[(ly * 16 + 0) * 16 + x];
            }
        }
    }
    out.v.clear(); out.opaque_count = 0;
    if (!any) return;

    std::vector<MeshVert> water;
    init_tables();
    const int ox = cx * 16, oz = cz * 16;
    const float INSET = 0.0006f;
    for (int y = 0; y < PY; y++)
    for (int z = 0; z < 16; z++)
    for (int x = 0; x < 16; x++) {
        uint8_t id = pad[pidx(x, y, z)];
        if (!id || g_skip[id]) continue;
        bool liquid = block_is_liquid(id);
        const BT& bt = g_bt[id];
        int r, g, b; block_rgb(id, r, g, b);
        uint32_t nh = ((uint32_t)(ox + x) * 73856093u) ^ ((uint32_t)y * 19349663u) ^ ((uint32_t)(oz + z) * 83492791u);
        float noise = g_textured ? 0.97f + (float)((nh >> 4) & 7) * 0.0086f      // 0.97 .. 1.03
                                 : 0.94f + (float)((nh >> 4) & 7) * 0.0171f;     // 0.94 .. 1.06

        for (int fi = 0; fi < 6; fi++) {
            const Face& f = FACES[fi];
            int ny = y + f.dy;
            uint8_t n = (ny < 0 || ny >= PY) ? (ny < 0 ? 1 : 0) : pad[pidx(x + f.dx, ny, z + f.dz)];
            bool show;
            if (n == 0 || g_skip[n]) show = true;
            else if (liquid) show = false;                                // liquid next to anything solid or liquid: hidden
            else show = block_is_liquid(n);                               // solid seen through water
            if (!show) continue;

            // Colour: textured -> white/tint * shade; flat -> block colour * shade.
            float cr = (float)r, cg = (float)g, cb = (float)b;
            int tile = 0;
            float u0 = 0, v0 = 0;
            if (g_textured) {
                tile = face_tile(bt, fi);
                if (tile == 255) { tile = 1; cr = r * 255.0f / 125; cg = g * 255.0f / 125; cb = b * 255.0f / 125; }  // no tile: tinted stone
                else { cr = cg = cb = 255; }
                bool tint = (bt.tint == 1 && fi == 0) || bt.tint >= 2;     // grass: top only; leaves: all sides
                if (tint) { if (bt.tint == 1) { cr = 145; cg = 189; cb = 89; }
                    else if (bt.tint == 3) { cr = 97;  cg = 153; cb = 97; }       // spruce
                    else if (bt.tint == 4) { cr = 128; cg = 167; cb = 85; }       // birch
                    else if (bt.tint == 5) { cr = 140; cg = 175; cb = 50; }       // acacia
                    else if (bt.tint == 6) { cr = 75;  cg = 135; cb = 45; }       // dark oak
                    else { cr = 100; cg = 170; cb = 60; } }
                u0 = (float)(tile % 16) / 16.0f; v0 = (float)(tile / 16) / (float)g_rows;
            }
            float k = f.shade * noise;
            uint8_t pr = (uint8_t)(cr * k > 255 ? 255 : cr * k), pg = (uint8_t)(cg * k > 255 ? 255 : cg * k), pb = (uint8_t)(cb * k > 255 ? 255 : cb * k);
            uint8_t ca = (id == 8 || id == 9) ? 170 : 255;
            MeshVert q[4];
            // side faces: u runs left->right as seen from outside, v from the top (row 0) down
            float rxv = (float)f.dz, rzv = (float)(-f.dx);                  // right = (-n) x up = (nz, 0, -nx)
            for (int i = 0; i < 4; i++) {
                float px = (float)f.c[i][0], py = (float)f.c[i][1], pz = (float)f.c[i][2];
                float u, v;
                if (f.dy != 0) { u = px; v = (f.dy > 0) ? pz : 1.0f - pz; }
                else { float d = rxv * px + rzv * pz; u = (rxv + rzv) > 0 ? d : 1.0f + d; v = 1.0f - py; }
                q[i] = { (float)(ox + x) + px, (float)y + py, (float)(oz + z) + pz, pr, pg, pb, ca,
                         u0 + (INSET + u * (1 - 2 * INSET)) / 16.0f, v0 + (INSET + v * (1 - 2 * INSET)) / (float)g_rows };
            }
            std::vector<MeshVert>& dst = (ca < 255) ? water : out.v;
            dst.push_back(q[0]); dst.push_back(q[1]); dst.push_back(q[2]);
            dst.push_back(q[0]); dst.push_back(q[2]); dst.push_back(q[3]);
        }
    }
    out.opaque_count = (uint32_t)out.v.size();
    out.v.insert(out.v.end(), water.begin(), water.end());
}
