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
    const int ox = cx * 16, oz = cz * 16;
    for (int y = 0; y < PY; y++)
    for (int z = 0; z < 16; z++)
    for (int x = 0; x < 16; x++) {
        uint8_t id = pad[pidx(x, y, z)];
        if (!id) continue;
        bool liquid = block_is_liquid(id);
        int r, g, b; block_rgb(id, r, g, b);
        uint32_t nh = ((uint32_t)(ox + x) * 73856093u) ^ ((uint32_t)y * 19349663u) ^ ((uint32_t)(oz + z) * 83492791u);
        float noise = 0.94f + (float)((nh >> 4) & 7) * 0.0171f;          // 0.94 .. 1.06

        for (const Face& f : FACES) {
            int ny = y + f.dy;
            uint8_t n = (ny < 0 || ny >= PY) ? (ny < 0 ? 1 : 0) : pad[pidx(x + f.dx, ny, z + f.dz)];
            bool show;
            if (n == 0) show = true;
            else if (liquid) show = false;                                // liquid next to anything solid or liquid: hidden
            else show = block_is_liquid(n);                               // solid seen through water
            if (!show) continue;
            float k = f.shade * noise;
            uint8_t cr = (uint8_t)(r * k > 255 ? 255 : r * k), cg = (uint8_t)(g * k > 255 ? 255 : g * k), cb = (uint8_t)(b * k > 255 ? 255 : b * k);
            uint8_t ca = (id == 8 || id == 9) ? 170 : 255;
            MeshVert q[4];
            for (int i = 0; i < 4; i++)
                q[i] = { (float)(ox + x + f.c[i][0]), (float)(y + f.c[i][1]), (float)(oz + z + f.c[i][2]), cr, cg, cb, ca };
            std::vector<MeshVert>& dst = (ca < 255) ? water : out.v;
            dst.push_back(q[0]); dst.push_back(q[1]); dst.push_back(q[2]);
            dst.push_back(q[0]); dst.push_back(q[2]); dst.push_back(q[3]);
        }
    }
    out.opaque_count = (uint32_t)out.v.size();
    out.v.insert(out.v.end(), water.begin(), water.end());
}
