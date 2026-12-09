#include "map_view.h"
#include <psp2/display.h>
#include <psp2/kernel/sysmem.h>
#include <math.h>
#include <string.h>
#include <unordered_map>

namespace mapview {
namespace {
const int W = 960, H = 544, PX = 4;          // 4 px per block -> 240x136 blocks visible
SceUID g_mem = -1;
uint32_t* g_fb[2];
int g_cur = 0;

struct ChunkImg { uint32_t c[256]; bool valid; };
std::unordered_map<uint64_t, ChunkImg> g_img;
std::vector<uint64_t> g_pending;

inline uint32_t rgb(int r, int g, int b) {
    if (r > 255) r = 255; if (g > 255) g = 255; if (b > 255) b = 255;
    if (r < 0) r = 0; if (g < 0) g = 0; if (b < 0) b = 0;
    return 0xFF000000u | (b << 16) | (g << 8) | r;     // A8B8G8R8
}

uint32_t base_color(uint8_t id) {
    switch (id) {
        case 1: return rgb(125,125,125);   case 2: return rgb(95,160,60);
        case 3: return rgb(120,85,55);     case 4: return rgb(105,105,105);
        case 5: return rgb(160,130,80);    case 7: return rgb(50,50,50);
        case 8: case 9: return rgb(45,80,200);
        case 10: case 11: return rgb(230,110,20);
        case 12: return rgb(215,205,150);  case 13: return rgb(135,130,128);
        case 14: return rgb(200,180,100);  case 15: return rgb(160,130,110);
        case 16: return rgb(60,60,60);     case 17: return rgb(95,75,45);
        case 18: return rgb(40,115,35);    case 24: return rgb(205,195,140);
        case 78: case 80: return rgb(245,245,250);
        case 79: return rgb(150,180,240);  case 81: return rgb(30,120,40);
        case 82: return rgb(150,155,170);  case 110: return rgb(110,95,110);
        default: {
            uint32_t h = id * 2654435761u;               // stable pseudo-colour per id
            return rgb(80 + ((h >> 8) & 127), 80 + ((h >> 16) & 127), 80 + ((h >> 24) & 127));
        }
    }
}

void rebuild(const World& w, uint64_t key) {
    int cx = (int)(int32_t)(key >> 32), cz = (int)(int32_t)(uint32_t)key;
    ChunkImg& im = g_img[key];
    bool any = false;
    for (int z = 0; z < 16; z++)
        for (int x = 0; x < 16; x++) {
            int wx = cx * 16 + x, wz = cz * 16 + z, y = 255;
            uint8_t id = 0;
            for (; y >= 0; y--) { id = w.block(wx, y, wz); if (id) break; }
            if (!id) { im.c[z * 16 + x] = rgb(12, 12, 16); continue; }
            any = true;
            uint32_t c = base_color(id);
            int shade = (y - 64) / 2;                    // relief: higher = lighter
            int r = (int)(c & 255) + shade, g = (int)((c >> 8) & 255) + shade, b = (int)((c >> 16) & 255) + shade;
            if (id == 8 || id == 9) { r = 45; g = 80; b = 200; }   // water: flat colour
            im.c[z * 16 + x] = rgb(r, g, b);
        }
    im.valid = any;
}

void fill(uint32_t* fb, int x, int y, int w, int h, uint32_t c) {
    if (x < 0) { w += x; x = 0; }  if (y < 0) { h += y; y = 0; }
    if (x + w > W) w = W - x;      if (y + h > H) h = H - y;
    for (int j = 0; j < h; j++) { uint32_t* row = fb + (y + j) * W + x; for (int i = 0; i < w; i++) row[i] = c; }
}
} // namespace

bool init() {
    const uint32_t sz = 5 * 1024 * 1024;               // 2 x 2.0MB, rounded to 1MB
    g_mem = sceKernelAllocMemBlock("fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, sz, NULL);
    if (g_mem < 0) return false;
    void* base = NULL;
    if (sceKernelGetMemBlockBase(g_mem, &base) < 0) return false;
    g_fb[0] = (uint32_t*)base;
    g_fb[1] = (uint32_t*)((uint8_t*)base + W * H * 4);
    memset(base, 0, sz);
    return true;
}

void draw(Game& g, uint64_t now_us) {
    // 1) take dirty chunks from the world, rebuild a few per frame (budgeted)
    std::vector<uint64_t>& d = g.world.dirty_chunks();
    g_pending.insert(g_pending.end(), d.begin(), d.end());
    d.clear();
    int budget = 6;
    while (budget-- > 0 && !g_pending.empty()) { rebuild(g.world, g_pending.back()); g_pending.pop_back(); }

    uint32_t* fb = g_fb[g_cur];
    fill(fb, 0, 0, W, H, rgb(12, 12, 16));

    // 2) chunks around the player; north (-z) is up
    float px = g.me.x, pz = g.me.z;
    int ccx = (int)floorf(px / 16.0f), ccz = (int)floorf(pz / 16.0f);
    int rx = W / (16 * PX) / 2 + 2, rz = H / (16 * PX) / 2 + 2;
    for (int cz = ccz - rz; cz <= ccz + rz; cz++)
        for (int cx = ccx - rx; cx <= ccx + rx; cx++) {
            auto it = g_img.find(World::chunk_key(cx, cz));
            if (it == g_img.end() || !it->second.valid) continue;
            int ox = (int)((cx * 16 - px) * PX) + W / 2, oz = (int)((cz * 16 - pz) * PX) + H / 2;
            for (int z = 0; z < 16; z++)
                for (int x = 0; x < 16; x++)
                    fill(fb, ox + x * PX, oz + z * PX, PX, PX, it->second.c[z * 16 + x]);
        }

    // 3) other entities (yellow dots) and the player (red cross)
    double t = g.world.clock.render_tick(now_us);
    for (auto& kv : g.world.entities) {
        Snapshot s = kv.second.interp.sample(t);
        fill(fb, (int)((s.x - px) * PX) + W / 2 - 2, (int)((s.z - pz) * PX) + H / 2 - 2, 5, 5, rgb(255, 230, 40));
    }
    fill(fb, W / 2 - 6, H / 2 - 1, 13, 3, rgb(255, 40, 40));
    fill(fb, W / 2 - 1, H / 2 - 6, 3, 13, rgb(255, 40, 40));
    // facing tick (yaw 0 = +z south in MC; draw a short white line toward look dir)
    float yr = g.me.yaw * 3.14159265f / 180.0f;
    fill(fb, W / 2 + (int)(-sinf(yr) * 14) - 1, H / 2 + (int)(cosf(yr) * 14) - 1, 3, 3, rgb(255, 255, 255));

    SceDisplayFrameBuf f; memset(&f, 0, sizeof(f));
    f.size = sizeof(f); f.base = fb; f.pitch = W; f.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    f.width = W; f.height = H;
    sceDisplaySetFrameBuf(&f, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();
    g_cur ^= 1;
}
} // namespace mapview
