#pragma once
// Static group pairing and Zero-Scan whitelist management.
#include <cstddef>
#include <cstdint>

namespace pairing {

void load();
void apply_to_radio();
void start(uint8_t target_group_size = 3);
void clear();
void tick(uint32_t now);

void on_rx_beacon(const uint8_t* plain, size_t len);
void on_rx_ack(const uint8_t* plain, size_t len);

uint8_t count();
bool is_paired_peer(uint32_t id);
bool all_paired_healthy(uint32_t now);
bool any_paired_alive(uint32_t now, uint32_t max_age_ms);

void print_status();
void print_summary_line();

}  // namespace pairing
