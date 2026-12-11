#include "container_ui.h"
#include <stdlib.h>

namespace {
void grid(UiSlot* out, int first, int count, int x0, int y0, int cols) {
    for (int i = 0; i < count; i++) { out[first + i].x = (short)(x0 + (i % cols) * 18); out[first + i].y = (short)(y0 + (i / cols) * 18); }
}
// Player's own 27 + 9 slots at the bottom of every panel.
void player_slots(UiSlot* out, int first, int inv_y) {
    grid(out, first, 27, 8, inv_y, 9);
    grid(out, first + 27, 9, 8, inv_y + 58, 9);
}
}  // namespace

int ui_layout(int type, int n, UiSlot* out) {
    for (int i = 0; i < n; i++) out[i] = UiSlot{0, 0};
    if (type == 254 && n >= 45) {                          // player inventory: result, 2x2 grid, armour, 27 + 9
        out[0] = UiSlot{144, 36};
        grid(out, 1, 4, 88, 26, 2);
        for (int i = 0; i < 4; i++) out[5 + i] = UiSlot{8, (short)(8 + i * 18)};
        player_slots(out, 9, 84);
        return 166;
    }
    if (type == 1 && n >= 46) {                            // crafting table: result, 3x3 grid, 27 + 9
        out[0] = UiSlot{124, 35};
        grid(out, 1, 9, 30, 17, 3);
        player_slots(out, 10, 84);
        return 166;
    }
    if (type == 2 && n >= 39) {                            // furnace: input, fuel, output
        out[0] = UiSlot{56, 17}; out[1] = UiSlot{56, 53}; out[2] = UiSlot{116, 35};
        player_slots(out, 3, 84);
        return 166;
    }
    int top = n > 36 ? n - 36 : 0;                         // chests and anything else: a grid, then the player's slots
    int rows = (top + 8) / 9;
    grid(out, 0, top, 8, 18, 9);
    int inv_y = 18 + rows * 18 + 14;
    if (n >= 36) player_slots(out, top, inv_y);
    return inv_y + 58 + 18 + 8;
}

int ui_nav(const UiSlot* s, int n, int cur, int dir) {
    if (n <= 0) return 0;
    if (cur < 0 || cur >= n) return 0;
    int best = cur, best_score = 1 << 30;
    for (int i = 0; i < n; i++) {
        if (i == cur) continue;
        int dx = s[i].x - s[cur].x, dy = s[i].y - s[cur].y, along, across;
        switch (dir) {
            case 1: along = -dy; across = abs(dx); break;
            case 2: along =  dy; across = abs(dx); break;
            case 3: along = -dx; across = abs(dy); break;
            case 4: along =  dx; across = abs(dy); break;
            default: return cur;
        }
        if (along <= 0) continue;
        int score = along + across * 3;
        if (score < best_score) { best_score = score; best = i; }
    }
    return best;
}
