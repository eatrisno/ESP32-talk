#pragma once
// Emergency SOS distress beacon and alert handling.
#include <cstddef>
#include <cstdint>

namespace distress {

bool active();
uint32_t peer_id();
uint32_t activated_ms();

void toggle();
void on_rx_packet(const uint8_t* plain, size_t len, int8_t rssi);
void tick(uint32_t now);

}  // namespace distress
