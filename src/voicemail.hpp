#pragma once
// Voice note recording, outbox auto-delivery, and 3-slot inbox playback.
#include <cstddef>
#include <cstdint>

namespace voicemail {

constexpr uint8_t kMaxInboxMsgs = 3;

void start_recording();
void send();
void flush_to_mesh();
void play_inbox(uint8_t idx = 0, bool clear_prompts = true);
void stop_playback();
void delete_inbox(uint8_t idx);
void clear_all_inbox();
void dismiss_inbox();

void on_rx_packet(const uint8_t* plain, size_t len);
void tick(uint32_t now);
void radar_check();

bool recording();
bool sending();
bool outbox_pending();
uint32_t outbox_frames();
bool inbox_has_message();
uint8_t inbox_count();
bool playback_active();

uint8_t inbox_idx();
void set_inbox_idx(uint8_t idx);

}  // namespace voicemail
