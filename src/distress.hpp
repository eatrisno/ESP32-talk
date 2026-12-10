#pragma once
// Emergency SOS distress beacon and alert handling.
#include <cstddef>
#include <cstdint>

namespace distress {

bool active();
uint32_t peer_id();
uint32_t activated_ms();

void toggle();
// SOS by one long hold (gloves): the node sounds a local alarm for kArmMs first, and any button
// press in that time calls it off. Nothing is sent until the time is up.
constexpr uint32_t kArmMs = 3000;
void arm();
bool armed();
void cancel_arm();
void on_rx_packet(const uint8_t* plain, size_t len, int8_t rssi);
void tick(uint32_t now);

}  // namespace distress
