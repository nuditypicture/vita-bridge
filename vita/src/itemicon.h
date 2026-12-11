#pragma once
// Which cell of the user's items.png holds the icon for a given item id (ids >= 256).
// Pure C++ so it can be unit-tested on the PC. Returns false when the icon isn't known.
bool item_icon(int item_id, int damage, int& row, int& col);
