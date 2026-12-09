#include "plc.hpp"

#include <cmath>
#include <cstring>

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#elif !defined(IRAM_ATTR)
#define IRAM_ATTR
#endif

namespace wt {

void Plc::reset() { *this = Plc(); }

int Plc::find_pitch(const int16_t* x, size_t n) {
    // Correlate the last 20 ms with itself shifted by each candidate period.
    constexpr int kWin = 160;
    if (n < static_cast<size_t>(kWin + kMaxPitch)) return kMaxPitch;
    const int16_t* cur = x + n - kWin;
    float e_cur = 0.f;
    for (int i = 0; i < kWin; i++) e_cur += static_cast<float>(cur[i]) * cur[i];
    if (e_cur < 1.f) return kMaxPitch;

    float score[kMaxPitch + 1] = {};
    float best_score = -1.f;
    for (int lag = kMinPitch; lag <= kMaxPitch; lag++) {
        const int16_t* old = cur - lag;
        float c = 0.f, e_old = 0.f;
        for (int i = 0; i < kWin; i++) {
            c += static_cast<float>(cur[i]) * old[i];
            e_old += static_cast<float>(old[i]) * old[i];
        }
        score[lag] = e_old < 1.f ? -1.f : c / sqrtf(e_cur * e_old);
        if (score[lag] > best_score) best_score = score[lag];
    }
    // The shortest correlation peak scoring within 10% of the best: a multiple of the true period
    // scores about as well, and repeating it would put a sub-harmonic into the concealment.
    int best = kMaxPitch;
    for (int lag = kMinPitch; lag <= kMaxPitch; lag++) {
        bool peak = (lag == kMinPitch || score[lag] >= score[lag - 1]) &&
                    (lag == kMaxPitch || score[lag] >= score[lag + 1]);
        if (peak && best_score > 0.f && score[lag] >= 0.9f * best_score) {
            best = lag;
            break;
        }
    }
    return best;
}

float IRAM_ATTR Plc::next_sample() {
    float s = hist_[kFrameSamples - pitch_ + phase_];
    if (++phase_ >= pitch_) phase_ = 0;
    float g;
    if (gap_samples_ < kHoldSamples) g = 1.f;
    else if (gap_samples_ < kHoldSamples + kFadeSamples)
        g = 1.f - static_cast<float>(gap_samples_ - kHoldSamples) / kFadeSamples;
    else g = 0.f;
    gap_samples_++;
    return s * g;
}

bool IRAM_ATTR Plc::conceal(int16_t* out) {
    if (!have_hist_ || gap_samples_ >= kHoldSamples + kFadeSamples) {
        memset(out, 0, kFrameSamples * sizeof(int16_t));
        tail_ = 0;
        concealed_++;
        return false;
    }
    if (concealed_ == 0) {
        pitch_ = find_pitch(hist_, kFrameSamples);
        phase_ = 0;
        gap_samples_ = 0;
    }
    concealed_++;
    for (size_t i = 0; i < kFrameSamples; i++) {
        float s = next_sample();
        if (concealed_ == 1 && i < 8) {
            // Start exactly from the last played sample: the period copy is only approximately
            // continuous with it.
            float w = static_cast<float>(i + 1) / 9.f;
            s = tail_ * (1.f - w) + s * w;
        }
        out[i] = static_cast<int16_t>(s);
    }
    tail_ = out[kFrameSamples - 1];
    return true;
}

void IRAM_ATTR Plc::good(int16_t* frame) {
    if (concealed_ > 0) {
        // Cross-fade from the continuing repetition (or from the last sample if it has faded).
        for (int i = 0; i < kOlaSamples; i++) {
            float w = static_cast<float>(i + 1) / (kOlaSamples + 1);
            float from = have_hist_ ? next_sample() : 0.f;
            frame[i] = static_cast<int16_t>(from * (1.f - w) + frame[i] * w);
        }
    }
    memcpy(hist_, frame, sizeof(hist_));
    have_hist_ = true;
    concealed_ = 0;
    gap_samples_ = 0;
    tail_ = frame[kFrameSamples - 1];
}

}  // namespace wt
