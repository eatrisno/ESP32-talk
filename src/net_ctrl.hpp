#pragma once
// Network/talk control: PTT/VOX state, adaptive PHY rate, beacons, and radio RX routing.
#include <cstdint>

#include "radio.hpp"

namespace net_ctrl {

void init(uint8_t primary_ch, uint8_t backup_ch);
void tick(uint32_t now);
void on_rx(const radio::Rx& rx);

bool ptt_mode();
bool ptt_active();
void set_ptt_active(bool on);
bool repeater_mode();
void set_repeater_mode(bool on);
bool debug_audio();
void set_debug_audio(bool on);
bool adaptive_rate();
void set_adaptive_rate(bool on);
// Call after changing codec or PHY rate locally: bumps the version stamp and shares the
// settings with the rest of the group (re-sent a few times, then every 30 s).
void config_changed();
uint8_t primary_channel();
uint8_t backup_channel();
void set_backup_channel(uint8_t ch);

void broadcast_state();
void toggle_talk();
void toggle_ptt();
void send_ping();
void request_remote_stats();   // every node in range prints one `rstat` line here
void volume_step(int delta);
void sync_channel_to_mesh(uint8_t primary_ch, uint8_t backup_ch, bool quiet = false);

void notify_connected(bool force_voice = false);
// alone: that was the last node in range (the falling pair plays twice).
void notify_disconnected(bool force_voice = false, bool alone = false);
// Talk was pressed while somebody else is being heard: two short low notes ("channel busy").
// The press still goes through. Returns true if it played, so the caller skips its own beep.
bool busy_blip();

}  // namespace net_ctrl
