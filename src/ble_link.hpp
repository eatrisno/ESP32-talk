#pragma once
// Bluetooth LE link to the phone app (ios/). The phone is the screen, the GPS and, when no USB
// headset is plugged in, the microphone and speaker. Wire format: lib/wt_core/src/phone_link.hpp.
//
//   phone --BLE--> this node --ESP-NOW LR--> other nodes --BLE--> their phones
//
// Up to three phones per node, each its own member of the group (own name, position, SOS and
// messages); one of them at a time holds the node's microphone. The links are encrypted (LE
// Secure Connections bonding). A new phone can bond only while the pairing window is open:
// always when no phone is bonded yet, otherwise for two minutes after three quick BOOT clicks
// (or the console command `ble pair`).
//
// Built only with CONFIG_BT_NIMBLE_ENABLED (sdkconfig.defaults); without it every function here
// is an empty stub and the firmware is the headset-only walkie-talkie.
#include <cstddef>
#include <cstdint>

#include "format.hpp"
#include "radio.hpp"

namespace ble_link {

// Bluetooth is started FIRST, before Wi-Fi, audio and USB: its controller needs one 30 KB block
// of internal RAM, which is no longer free once the others have taken theirs.
void start();               // early in app_main, after board_io::init()
void open();                // once everything else is up: start advertising, accept phones
void tick(uint32_t now);    // main loop: events to the phone, position broadcasts

// A phone holds this node's microphone (its talk button, or its SOS).
bool phone_talking();
// Voice frames from phones (and how many were malformed) and to phones (and how many the
// Bluetooth stack refused), since boot.
// mic_gaps: how often the phone's voice ran dry in the middle of talking.
void audio_counts(uint32_t& mic, uint32_t& bad, uint32_t& spk, uint32_t& fail, uint32_t& mic_gaps);
bool connected();           // at least one bonded phone is connected and its link is encrypted
void open_pairing();        // let a new phone bond for the next two minutes
void forget_phones();       // delete all bonds and drop the connection
void print_status();

// From the radio task.
void on_member(const radio::Rx& rx);
void on_text(const radio::Rx& rx);
void on_pong(uint32_t id, uint32_t rtt_ms, int8_t rssi, uint8_t hops);
// Something the phones show has changed (a node started or stopped talking): tell them now
// instead of at the next periodic refresh.
void refresh();

// The phone as microphone and speaker (audio.cpp uses it while no USB headset stream is up).
bool mic_ready();
wt::StreamFormat mic_format();   // 8 kHz mono 16-bit
// Paced like a real microphone: returns 10 ms of audio every 10 ms, silence when the phone
// sends nothing.
size_t mic_read(uint8_t* buf, size_t max, uint32_t timeout_ms);
bool spk_ready();
// One mixed 40 ms frame (wt::kFrameSamples at 8 kHz). Blocks until the frame's time has passed,
// as a sound card would. Silence is not sent.
// With `pace` the call also waits out the frame (the phone is the only speaker and sets the
// tempo); without it the caller is paced by something else (a USB headset playing the same frame).
void spk_frame(const int16_t* pcm, bool pace = true);
// One 40 ms frame of what the node's own USB headset is sending, so linked phones hear it too.
void monitor(const int16_t* frame);

}  // namespace ble_link
