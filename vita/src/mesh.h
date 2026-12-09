// Turns one 16x256x16 chunk column into coloured triangles. Pure C++ (no GL) so it
// can be unit-tested on the host. Hidden faces are culled; faces next to unloaded
// space count as exposed (harmless: they're never seen).
#pragma once
#include <stdint.h>
#include <vector>
#include "world.h"

struct MeshVert { float x, y, z; uint8_t r, g, b, a; };   // 16 bytes

struct ColumnMesh {
    std::vector<MeshVert> v;     // opaque triangles first, then translucent (water)
    uint32_t opaque_count = 0;   // vertices [0, opaque_count) are opaque
};

void block_rgb(uint8_t id, int& r, int& g, int& b);
bool block_is_liquid(uint8_t id);
void build_column_mesh(const World& w, int cx, int cz, ColumnMesh& out);
