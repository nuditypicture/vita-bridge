// Turns one 16x256x16 chunk column into coloured triangles. Pure C++ (no GL) so it
// can be unit-tested on the host. Hidden faces are culled; faces next to unloaded
// space count as exposed (harmless: they're never seen).
#pragma once
#include <stdint.h>
#include <vector>
#include "world.h"

struct MeshVert { float x, y, z; uint8_t r, g, b, a; float u = 0, v = 0; };   // 24 bytes: pos @0, colour @12, uv @16

struct ColumnMesh {
    std::vector<MeshVert> v;     // opaque triangles first, then translucent (water)
    uint32_t opaque_count = 0;   // vertices [0, opaque_count) are opaque
};

// Call once before building meshes. true = vertices carry atlas UVs and a tint colour;
// false = flat per-block colours (used when terrain.png is missing).
void mesh_set_textured(bool on);
void mesh_set_atlas_rows(int rows);
int  mesh_atlas_rows();
// Tiles for drawing a block as a small dropped-item cube. false = no tile (draw a plain box).
bool mesh_item_block(uint8_t id, int& top, int& bot, int& side, int& r, int& g, int& b);   // call before building meshes; default 16
void block_rgb(uint8_t id, int& r, int& g, int& b);
bool block_is_liquid(uint8_t id);
void build_column_mesh(const World& w, int cx, int cz, ColumnMesh& out);
