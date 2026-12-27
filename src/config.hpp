#pragma once
// Board pins and tunables. Everything a builder may want to change is here.
#include "driver/gpio.h"

namespace cfg {

// Buttons (active low, internal pull-up). Any of them can be left unconnected.
constexpr gpio_num_t kPinBoot = GPIO_NUM_0;     // on-board BOOT: talk / long = ping
constexpr gpio_num_t kPinTalk = GPIO_NUM_4;     // optional external talk button
constexpr gpio_num_t kPinVolUp = GPIO_NUM_1;
constexpr gpio_num_t kPinVolDown = GPIO_NUM_2;

constexpr gpio_num_t kPinLed = GPIO_NUM_48;     // WS2812 on ESP32-S3-DevKitC-1 (v1.0: 48, v1.1: 38)
constexpr uint8_t kLedBrightness = 1;           // of 255; dim to absolute minimum (1 LSB) to eliminate 3V3 rail noise and save power

// Optional supply/battery voltage sense via external resistor divider (e.g. 100k + 100k to GPIO5)
constexpr gpio_num_t kPinVoltAdc = GPIO_NUM_5;  // ADC1_CH4
constexpr float      kVoltDividerRatio = 2.0f;  // 2:1 divider (reports 0 / N/A until wired)

// Radio: Hard-locked to Channel 13 (2472 MHz), Pure LR 250k, 20 dBm TX power, -108 dBm sensitivity.
constexpr uint8_t kDefaultChannel = 13;          // Static Lock: Ch 13 (2472 MHz)
constexpr uint8_t kDefaultBackupChannel = 13;   // Static Lock: Zero Channel Hopping
constexpr int8_t  kTxPowerQdBm = 84;            // 21 dBm (clamped to 20 dBm / 100 mW max hardware power)
// Send at Espressif LR 250 kbit/s instead of 6 Mbit/s OFDM. Gives up to ~108 dBm sensitivity
// (vs -90 dBm on OFDM) for dramatically improved range through obstacles and distance.
constexpr bool    kLongRange = true;
// Live voice codec: Opus 12 kbit/s (60 B per 40 ms frame). Each packet carries the frame and two
// earlier frames again (80 and 160 ms old), so a frame survives unless three packets in a row
// are lost: 204 B of ESP-NOW payload, about 9.6 ms on air at LR 250k, 25 times a second = ~24% of
// the air per talker. false = ADPCM 32 kbit/s (two packets per frame, ~45%). Opus also falls back
// to ADPCM by itself if it cannot start or runs too slow (voice_codec.hpp); every node decodes both.
constexpr bool    kVoiceOpus = true;
// Default for the adaptive PHY rate. Off = stay on robust LR 250k (voice is broadcast with no
// ACK/retry, so the controller cannot see voice loss and promoted to faster, shorter-range rates).
constexpr bool    kAdaptiveRateDefault = false;
constexpr bool    kTxPowerBackoff = false;     // always full TX power (backoff lagged when walking away, hurting range)
// Wi-Fi country code: where the radios are USED. Set WT_COUNTRY (two letters) in secrets.ini,
// see README. It is announced as the regulatory domain; channels are limited to 1-13 (channel 14
// is legal in Japan only, and only for 802.11b). Check that channel 13 and 20 dBm are allowed
// where you operate, and the EIRP limit before adding antenna gain.
#ifdef WT_COUNTRY
constexpr const char kCountryCode[3] = WT_COUNTRY;
#else
#warning "WT_COUNTRY not set: building with country code JP (see README)"
constexpr const char kCountryCode[3] = "JP";
#endif
constexpr uint8_t kMaxChannel = 13;
constexpr uint32_t kBeaconMs = 5000;

// Talk
// Time-out timer: the mic closes after this long of sending without a pause (0 = never).
// Counts air time, not how long the mic is open: an open mic that is silent sends nothing.
constexpr uint32_t kMaxTalkMs = 60000;
constexpr uint32_t kTalkWarnMs = 10000;         // warning beeps this long before the mic closes
constexpr uint32_t kTalkPauseMs = 1500;         // a pause this long starts the count again
// Voice-gate power saving:
// When false: stops transmitting RF packets during silence, saving ~150mA current and dramatically
// reducing heat. Resumes transmitting instantly when speech is detected.
// When true: stream audio continuously while ON even during complete silence.
constexpr bool     kContinuousStream = false;
constexpr uint8_t  kDefaultVolume = 70;
constexpr uint8_t  kDefaultPromptVolume = 28;   // softer narrative voice prompts (~ -14 dB below full scale)

// Network key: 16 bytes, same on every node. Set WT_NETWORK_KEY_HEX (32 hex chars) in
// secrets.ini (not in git), see README. The fallback key is public: anyone can join a group
// using it. Pairing only selects who is listened to; the key is what keeps others out.
#ifdef WT_NETWORK_KEY_HEX
constexpr const char* kNetworkKeyHex = WT_NETWORK_KEY_HEX;
constexpr bool kDefaultKey = false;
#else
#warning "WT_NETWORK_KEY_HEX not set: building with the public default key (see README)"
constexpr bool kDefaultKey = true;
constexpr const char* kNetworkKeyHex = "57616c6b6965546f6b65725f53332121";
#endif

}  // namespace cfg
