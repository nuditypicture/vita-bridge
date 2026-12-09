// Top-down map renderer drawing straight into the Vita framebuffer (no GPU, no shader
// compiler needed). A stepping stone: proves chunks, block ids and positions are right.
#pragma once
#include "game.h"

namespace mapview {
bool init();                                   // allocate framebuffers
void draw(Game& g, uint64_t now_us);           // consume dirty chunks, draw, flip, wait vblank
}
