#pragma once
// Voice engine: mic -> 8 kHz frames -> radio, and radio -> per-talker jitter buffers ->
// mixer -> speaker. Every node in range is mixed automatically (conference), up to
// kMaxTalkers at once.
#include <cstddef>
#include <cstdint>

#include "protocol.hpp"
#include "voice_prompts.hpp"

namespace audio {

constexpr int kMaxTalkers = 4;

void start();

// Talk on/off (open mic). The voice gate still keeps silence off the air.
void set_talking(bool on);
bool talking();
void set_ptt_active(bool on);
bool ptt_active();
bool sending();          // mic open and voice detected right now
bool receiving();        // somebody is being played

// Voice mail recording hook
typedef void (*VoicemailRecordCb)(const wt::AudioPayload& a);
void set_recording_vm(bool on);
bool recording_vm();
void set_voicemail_cb(VoicemailRecordCb cb);

// Local test: mic goes through the codec and jitter buffer straight back to the speaker.
void set_loopback(bool on);
bool loopback();

void set_volume(uint8_t percent);
uint8_t volume();

// Feedback beep, mixed into the speaker output.
void tone(uint16_t freq, uint16_t ms, uint16_t amp = 450);

// Human voice prompt playback
void prompt(wt::PromptId id);
void prompt_clear();
bool prompt_busy();

enum CodecMode : uint8_t {
    CODEC_ADPCM = 1,  // Mode 1: IMA ADPCM 32 kbps (low CPU, 186 B/pkt)
    CODEC_OPUS  = 2,  // Mode 2: Opus 12 kbps (compact ~80 B/pkt, best range & wind clarity)
};
void set_codec_mode(uint8_t mode);
uint8_t codec_mode();
// Opus encoder tuning (sender side). Applied on the next frame. bps 5000..24000, complexity 0..10.
constexpr uint16_t kOpusMinBps = 5000, kOpusMaxBps = 24000, kOpusDefaultBps = 9600;
void set_opus_params(uint16_t bps, uint8_t complexity);
uint16_t opus_bps();
uint8_t opus_complexity();

// From the radio task.
void on_audio(uint32_t sender, const wt::AudioPayload& a);
void on_opus_audio(uint32_t sender, const wt::OpusPayload& a);
void on_fec(uint32_t sender, const wt::AudioFecPayload& f);
void clear_talker(uint32_t sender);

struct Stats {
    uint32_t frames_sent, frames_gated, frames_played, lost, late, mic_bytes,
             spk_underrun, fec_recovered;  // speaker writes that timed out (stream stalled)
    float agc_gain, noise_floor;
    int16_t mic_peak;   // largest raw mic sample in the last second (0 = digital silence)
    int talkers;
    uint16_t opus_last_bytes;   // size of the last Opus frame sent
    float opus_avg_bytes;       // moving average of Opus frame size (VBR)
};
Stats stats();

}  // namespace audio
