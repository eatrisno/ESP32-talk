#pragma once
// Walk range mode (1 Hz acoustic probe) and interactive range test.
#include <cstdint>

#include "radio.hpp"

namespace range_walk {

void init(bool walk_enabled);
bool walk_mode();
bool range_active();
void toggle_walk_mode();
void run_range_test(int count);

void on_rx_req(const radio::Rx& rx);
void on_rx_resp(const radio::Rx& rx);
void tick(uint32_t now, bool active_voice);

}  // namespace range_walk
