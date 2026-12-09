// First-person 3D view using vitaGL (needs ur0:data/libshacccg.suprx on the Vita).
#pragma once
#include "game.h"

namespace glview {
bool init();                                   // vglInit + GL state
void toggle_cull();                            // SELECT in-game: back-face culling on/off
void draw(Game& g, uint64_t now_us);           // rebuild a few dirty columns, draw, swap
}
