#pragma once
// Physical GPIO and USB HID button handling.
#include <cstdint>

namespace input {

void init();
void on_hid_buttons(uint8_t down);
void tick(uint32_t now);

// Button lock (against gloves and pockets): the menu button, pairing clicks and ping are
// ignored. Talk, volume and the SOS hold still work. Locked from the menu; unlocked by holding
// the menu button 0.8 s. Not saved: a restart unlocks.
void set_locked(bool on);
bool locked();

}  // namespace input
