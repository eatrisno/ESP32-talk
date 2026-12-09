#pragma once
// Voice-link field test. `vtest <s>` streams a synthetic 400 Hz tone through the real voice
// path (40 ms IMA ADPCM frames + XOR parity, same sizes, queue and PHY as live talk), so voice
// delivery can be measured without a headset. Every node counts the voice frames it receives
// (live talk included); `vstat` prints and `vstat reset` clears those counters.
#include <cstdint>

#include "protocol.hpp"

namespace voice_test {

// Sender side.
bool start(uint32_t seconds);
void stop();
bool running();

// Receiver side: called from the radio task for every authenticated audio/parity frame.
void on_audio(uint32_t sender, uint16_t frame_no);
void on_fec(uint32_t sender, uint16_t frame_a, uint16_t frame_b);

void print_stats();
void reset_stats();

}  // namespace voice_test
