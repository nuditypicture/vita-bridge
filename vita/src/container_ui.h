#pragma once
// Slot layout and d-pad navigation for container screens (crafting table, furnace, chests, inventory).
// Pure C++ so it can be tested on the PC. Coordinates are in "panel units": the classic 176-wide panel,
// each slot 16x16 drawn on an 18-unit grid.
struct UiSlot { short x, y; };

// Fills out[0..n) and returns the panel height in units. type: ContainerOpenPacket type (254 = player inventory).
int ui_layout(int type, int n, UiSlot* out);

// Next slot when moving in dir (1 up, 2 down, 3 left, 4 right) from cur; returns cur if nothing lies that way.
int ui_nav(const UiSlot* s, int n, int cur, int dir);
