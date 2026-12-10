// Box-based mob models (classic biped / quadruped / creeper / spider / chicken layouts) built
// from the game's own skin images. Pure C++ (no GL) so it can be tested on the host.
#pragma once
#include <stdint.h>
#include <vector>
#include "mesh.h"        // MeshVert

struct MobSkin { const char* file; int w, h; };    // expected skin file (in mob/) and its usual size

// Vita entity type ids come from proxy/blockmap.json "entities".
enum VitaEntity : uint16_t { VE_CREEPER = 1, VE_SKELETON = 2, VE_SPIDER = 3, VE_ZOMBIE = 4, VE_SLIME = 5,
                             VE_PIGZOMBIE = 6, VE_ENDERMAN = 7, VE_PIG = 10, VE_SHEEP = 11, VE_COW = 12,
                             VE_CHICKEN = 13, VE_SQUID = 14, VE_WOLF = 15, VE_ITEM = 20, VE_PLAYER = 21,
                             VE_SHEEP_FUR = 30 /* pseudo type: the wool layer, drawn with sheep_fur.png */ };

// Returns the skin file name for a type that has a model, or nullptr (draw a plain box instead).
const char* mob_skin_file(uint16_t vita_type);

// Appends triangles for one mob. (x,y,z) = feet position, yaw/pitch in degrees (MC convention:
// yaw 0 faces +Z). `phase` is the walk-cycle angle in radians, `amp` 0..1 how fast it is walking.
// tex_w/tex_h = actual size of the loaded skin (UVs are normalised by them).
// Returns false if the type has no model.
bool build_mob(uint16_t vita_type, float x, float y, float z, float yaw_deg, float pitch_deg,
               float phase, float amp, int tex_w, int tex_h, std::vector<MeshVert>& out);
