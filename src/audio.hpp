#pragma once
// Zero-heat voice engine: mic -> 8 kHz IMA ADPCM (40 ms, <=250 B) -> radio,
// and radio -> per-talker jitter buffers -> mixer -> speaker.
// Every node in range is mixed automatically (conference), up to kMaxTalkers at once.
#include <cstddef>
#include <cstdint>

#include "protocol.hpp"
#include "voice_link.hpp"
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
void set_prompt_volume(uint8_t percent);
uint8_t prompt_volume();

// Feedback beep, mixed into the speaker output.
void tone(uint16_t freq, uint16_t ms, uint16_t amp = 450);

// Human voice prompt playback
void prompt(wt::PromptId id);
void prompt_clear();
bool prompt_busy();

// From the radio task.
void on_audio(uint32_t sender, const wt::AudioPayload& a);
void on_fec(uint32_t sender, const wt::AudioFecPayload& f);

// Sends one encoded frame with its redundancy (cfg::kVoiceRedundancy). Returns true if the frame
// itself was queued. end_over() sends the resend copies still owed when an over ends.
bool send_voice(wt::VoiceSender& tx, const wt::AudioPayload& a);
void end_over(wt::VoiceSender& tx);
void clear_talker(uint32_t sender);

struct Stats {
    uint32_t frames_sent, frames_gated, frames_played, lost, late, mic_bytes,
             spk_underrun, fec_recovered;
    float agc_gain, noise_floor;
    int16_t mic_peak;   // largest raw mic sample in the last second (0 = digital silence)
    int talkers;
};
Stats stats();

}  // namespace audio
