#pragma once
// Audio Voice Menu engine (driven by BOOT button or console).
#include <cstdint>

namespace menu {

bool active();
void enter();
void exit(bool play_tone = true);
void next();
void prev();
void action();
void tick(uint32_t now);

}  // namespace menu
