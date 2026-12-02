#pragma once
// Physical GPIO and USB HID button handling.
#include <cstdint>

namespace input {

void init();
void on_hid_buttons(uint8_t down);
void tick(uint32_t now);

}  // namespace input
