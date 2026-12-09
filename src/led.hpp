#pragma once
// Status LED (WS2812). Shows the most important state; short flashes/blinks override it.
#include <cstdint>

namespace led {

enum class Color : uint8_t { Off, Red, Green, Blue, Amber, Cyan, White };

void start();
void set(Color steady);            // background state (dim, zero rail noise)
void flash(Color c, uint16_t ms);  // overrides the steady colour briefly (visible brightness)
void blink(Color c, uint8_t count = 2, uint16_t on_ms = 120, uint16_t off_ms = 80);

}  // namespace led
