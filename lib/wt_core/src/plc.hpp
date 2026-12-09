#pragma once
// Packet-loss concealment for 8 kHz voice frames (after ITU-T G.711 Appendix I).
// A lost frame is replaced by repeating the last pitch period of the audio that was played,
// phase-continuously, so voiced speech keeps its pitch instead of warbling. The repetition holds
// full level briefly, then fades out; a good frame after a loss is cross-faded in from the
// still-running repetition, so neither edge clicks.
#include <cstddef>
#include <cstdint>

#include "protocol.hpp"

namespace wt {

class Plc {
public:
    static constexpr int kMinPitch = 20;    // 2.5 ms = 400 Hz
    static constexpr int kMaxPitch = 120;   // 15 ms = 67 Hz
    static constexpr int kHoldSamples = 160;  // full level for the first 20 ms of a gap
    static constexpr int kFadeSamples = 480;  // then fade to silence over 60 ms (gap > 80 ms is silent)
    static constexpr int kOlaSamples = 40;    // 5 ms cross-fade back into real audio

    void reset();
    // Call with every decoded (real) frame, in place: blends it in after a concealed gap.
    void good(int16_t* frame);
    // Writes one concealment frame. Returns false (and writes silence) once the gap is fully faded.
    bool conceal(int16_t* out);
    int concealed_frames() const { return concealed_; }
    int pitch() const { return pitch_; }

    // Best pitch period (samples) of the last kFrameSamples of `x`, by normalized autocorrelation.
    static int find_pitch(const int16_t* x, size_t n);

private:
    float next_sample();  // next sample of the pitch repetition at the current gap gain

    int16_t hist_[kFrameSamples] = {};
    bool    have_hist_ = false;
    int     pitch_ = kMaxPitch;
    int     phase_ = 0;        // position inside the repeated period
    int     gap_samples_ = 0;  // samples concealed so far in this gap
    int     concealed_ = 0;    // frames concealed in this gap
    int16_t tail_ = 0;         // last sample output
};

}  // namespace wt
