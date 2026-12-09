#pragma once
// Live-voice codec for the firmware: Opus 12 kbit/s narrowband (fixed-point build), with IMA
// ADPCM as the automatic fallback. Robustness rules:
//   * all codec memory is allocated once, at start-up (PSRAM only, see sdkconfig.defaults), never
//     while talking;
//   * if Opus cannot be created (no PSRAM, out of memory) the node talks ADPCM and still decodes
//     ADPCM from others;
//   * if encoding runs too slow for real time (10 frames in a row over 30 ms of a 40 ms frame,
//     e.g. the core is overloaded) the encoder switches to ADPCM for the rest of that over instead
//     of falling behind, and tries Opus again at the next over.
#include <cstdint>

#include "adpcm.hpp"
#include "protocol.hpp"
#include "voice_decoder.hpp"

struct OpusEncoder;
struct OpusDecoder;

namespace voice_codec {

// One per sending task (Opus encoders are not shared between tasks).
class Encoder {
public:
    // Call once, from the task that will encode (allocates that task's Opus working memory too).
    // Returns true if Opus is active.
    bool init(bool want_opus);
    // Encodes one kFrameSamples frame. data points into this object until the next call.
    wt::VoiceFrame encode(const int16_t* pcm, uint8_t voice_id, uint16_t frame_no);
    // Start of a new over.
    void reset();
    bool opus() const { return enc_ && !disabled_ && !broken_; }
    uint32_t max_us() const { return max_us_; }      // slowest encode so far
    uint32_t errors() const { return errors_; }      // frames Opus failed on (sent as ADPCM)
    uint32_t slow_trips() const { return trips_; }   // overs switched to ADPCM for being too slow

private:
    OpusEncoder* enc_ = nullptr;
    wt::AdpcmState adpcm_;
    uint8_t buf_[wt::kMaxCodedBytes];
    bool disabled_ = false;  // ADPCM for the rest of this over (too slow)
    bool broken_ = false;    // ADPCM until reboot (Opus failed its start-up test)
    int slow_ = 0;
    uint32_t max_us_ = 0, errors_ = 0, trips_ = 0;
};

// Opus decoder for one stream (plugs into wt::FrameDecoder).
class Decoder : public wt::OpusBackend {
public:
    bool init();
    int decode(const uint8_t* data, size_t len, int16_t* out, size_t samples) override;
    void reset() override;
    bool ready() const { return dec_ != nullptr; }

private:
    OpusDecoder* dec_ = nullptr;
};

}  // namespace voice_codec
