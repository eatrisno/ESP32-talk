#pragma once
// Additive & multi-node group pairing with full-roster gossip, trusted teammate sync,
// and unmistakable LED + voice completion feedback.
#include <cstddef>
#include <cstdint>

namespace pairing {

void load();
void apply_to_radio();

// target_group_size = 0: additive join/add mode (merges new nodes into existing group, 25s window).
// reset_existing = true: wipes existing group first and pairs fresh.
void start(uint8_t target_group_size = 0, bool reset_existing = false);
void clear();
void tick(uint32_t now);

bool active();

void on_rx_beacon(const uint8_t* plain, size_t len);
void on_rx_ack(const uint8_t* plain, size_t len);
void on_rx_sync(uint32_t auth_sender, const uint8_t* plain, size_t len);

uint8_t count();
bool is_paired_peer(uint32_t id);
bool all_paired_healthy(uint32_t now);
bool any_paired_alive(uint32_t now, uint32_t max_age_ms);

void print_status();
void print_summary_line();

}  // namespace pairing
