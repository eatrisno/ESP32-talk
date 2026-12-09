#pragma once
// Voice menu (no screen): BOOT click = next, hold = select; each list ends with "Exit".
// Headset volume up/down = previous/next. Navigation is wt::MenuNav.
#include <cstdint>

namespace menu {

bool active();
void enter();
void exit(bool play_tone = true);
void next();
void prev();
void select();  // hold
void back();    // console only (the "Exit" items do this from the button)
void tick(uint32_t now);

}  // namespace menu
