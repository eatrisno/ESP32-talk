#pragma once
// Voice engine: mic -> 8 kHz -> Opus 12 kbit/s (ADPCM fallback), 40 ms frames, one packet per
// frame carrying a copy of the frame 120 ms older -> radio; and radio -> per-talker jitter
// buffers -> decoders -> mixer -> speaker.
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
void on_voice(uint32_t sender, const wt::VoicePacket& p);
// Legacy ADPCM payload (MSG_AUDIO from older firmware; local voicemail playback).
void on_audio(uint32_t sender, const wt::AudioPayload& a);

// Sends one encoded frame (with the copy of the frame 120 ms older). Returns true if the frame
// itself was queued. end_over() sends the copies still owed when an over ends.
bool send_voice(wt::VoiceSender& tx, const wt::VoiceFrame& f);
void end_over(wt::VoiceSender& tx);
void clear_talker(uint32_t sender);
// The sender released PTT: plays the roger beep once its buffered voice has played out.
void over_ended(uint32_t sender);

// Last-message replay: the voice received in the last kReplaySeconds (pauses between overs
// left out) is kept in PSRAM and can be played again. Live voice stops a replay.
constexpr int kReplaySeconds = 30;
bool replay_last();      // false: nothing has been received yet
void replay_stop();
bool replaying();

// Voice delivery per talker since the previous call (for the flight recorder).
struct RxStat {
    uint32_t sender;
    uint16_t played;     // frames played (40 ms each)
    uint16_t concealed;  // frames that never arrived
    uint8_t  gap;        // longest run of concealed frames
};
int rx_snapshot(RxStat* out, int max);

struct Stats {
    uint32_t frames_sent, frames_gated, frames_played, lost, late, mic_bytes,
             spk_underrun;
    uint32_t enc_max_us;  // slowest voice encode so far (budget: 40000 per frame)
    uint32_t enc_slow_trips;  // overs that fell back to ADPCM because the core was too busy
    uint32_t holds;           // playback waited for a frame's copy instead of losing the frame
    uint32_t delay_ms;        // current playout delay (deepest talker), 80 clean .. 200 protected
    bool opus_tx, opus_rx;  // sending Opus / all Opus decoders ready
    float agc_gain, noise_floor;
    int16_t mic_peak;   // largest raw mic sample in the last second (0 = digital silence)
    int talkers;
};
Stats stats();

}  // namespace audio
