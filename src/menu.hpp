#pragma once
// Voice menu (no screen): BOOT click = next, hold 0.8 s = select (at once). Back is the
// talk button (headset or GPIO 4); the menu also closes by itself when left alone. Headset volume up/down = previous/next.
// Navigation is wt::MenuNav.
#include <cstdint>

namespace menu {

bool active();
void enter();
void exit(bool play_tone = true);
void next();
void prev();
void select();
void back();    // up one level; closes the menu at the top
void tick(uint32_t now);

}  // namespace menu
