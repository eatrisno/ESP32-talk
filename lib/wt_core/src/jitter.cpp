#include "jitter.hpp"

#include <cstring>

// IRAM_ATTR is defined by ESP-IDF; on host (native tests) it is a no-op.
#ifndef IRAM_ATTR
#define IRAM_ATTR
#endif

namespace wt {
namespace {

// Signed distance a - b for wrapping 16-bit frame numbers.
int16_t dist(uint16_t a, uint16_t b) { return static_cast<int16_t>(a - b); }

}  // namespace

void JitterBuffer::reset(bool keep_target) {
    for (auto& s : slots_) s.full = false;
    started_ = false;
    have_any_ = false;
    concealed_ = 0;
    over_ = 0;
    clean_frames_ = 0;
    if (!keep_target) target_depth_ = kTargetDepth;
    tail_ = 0;
    memset(last_, 0, sizeof(last_));
}

void JitterBuffer::put(const AudioPayload& a) {
    if (a.data_len != kAdpcmBytes) return;
    if (have_any_ && a.voice_id != voice_id_) reset(true);  // talker started a new over; keep adapted depth
    if (!have_any_) {
        have_any_ = true;
        voice_id_ = a.voice_id;
        next_ = a.frame_no;
        newest_ = a.frame_no;
    }
    if (started_ && dist(a.frame_no, next_) < 0) {
        late_++;
        return;
    }
    if (dist(a.frame_no, next_) >= kSlots) {
        // Far ahead (long gap or clock drift): drop the backlog and resync.
        reset();
        have_any_ = true;
        voice_id_ = a.voice_id;
        next_ = a.frame_no;
        newest_ = a.frame_no;
    }
    Slot& s = slots_[a.frame_no % kSlots];
    if (s.full && s.frame_no == a.frame_no) return;  // duplicate
    // Store raw ADPCM bytes and encoder state; decoding is deferred to pop_slot()
    // so the radio RX path (ISR context) does no floating-point work. (C2)
    s.codec = 0;
    s.data_len = static_cast<uint8_t>(a.data_len);
    s.enc_state.predictor = a.adpcm_pred;
    s.enc_state.index = static_cast<int8_t>(a.adpcm_index);
    memcpy(s.adpcm, a.data, a.data_len);
    s.frame_no = a.frame_no;
    s.full = true;
    if (dist(a.frame_no, newest_) > 0) newest_ = a.frame_no;
}

void JitterBuffer::put_opus(const OpusPayload& a) {
    if (a.data_len == 0 || a.data_len > kAdpcmBytes || !a.data) return;
    if (have_any_ && a.voice_id != voice_id_) reset(true);
    if (!have_any_) {
        have_any_ = true;
        voice_id_ = a.voice_id;
        next_ = a.frame_no;
        newest_ = a.frame_no;
    }
    if (started_ && dist(a.frame_no, next_) < 0) {
        late_++;
        return;
    }
    if (dist(a.frame_no, next_) >= kSlots) {
        reset();
        have_any_ = true;
        voice_id_ = a.voice_id;
        next_ = a.frame_no;
        newest_ = a.frame_no;
    }
    Slot& s = slots_[a.frame_no % kSlots];
    if (s.full && s.frame_no == a.frame_no) return;
    s.codec = 1;
    s.data_len = static_cast<uint8_t>(a.data_len);
    memcpy(s.adpcm, a.data, a.data_len);
    s.frame_no = a.frame_no;
    s.full = true;
    if (dist(a.frame_no, newest_) > 0) newest_ = a.frame_no;
}

int JitterBuffer::depth() const {
    if (!have_any_) return 0;
    int d = dist(newest_, next_) + 1;
    return d < 0 ? 0 : d;
}

bool IRAM_ATTR JitterBuffer::pop(int16_t* out) {
    if (!have_any_) return false;
    int depth = dist(newest_, next_) + 1;
    if (!started_) {
        if (depth < target_depth_) return false;
        started_ = true;
    }
    Slot& s = slots_[next_ % kSlots];
    bool have = s.full && s.frame_no == next_;
    if (!have && depth <= 0) {
        // Underrun: the next frame is not overdue yet (sender slightly slower than us, or
        // late network). Play concealment and step target_depth_ up to absorb jitter.
        conceal(out);
        underruns_++;
        clean_frames_ = 0;
        if (target_depth_ < kMaxTargetDepth) target_depth_++;
        if (concealed_ > 6) {  // 240 ms of nothing: the talker has gone
            reset(true);
            return false;
        }
        return true;
    }
    // Sender faster than us, or a stall that left extra delay behind: once the buffer has
    // been above target for 10 consecutive pops, drop one frame, then measure again.
    if (depth > target_depth_ + 1) over_++;
    else over_ = 0;
    if (over_ >= 10 && have) {
        over_ = 0;
        s.full = false;
        next_++;
        drift_skips_++;
        Slot& n = slots_[next_ % kSlots];
        if (!(n.full && n.frame_no == next_)) {
            conceal(out);
            lost_++;
            clean_frames_ = 0;
            next_++;
            return true;
        }
        return pop_slot(n, out);
    }
    if (have) {
        // 50 consecutive clean frames (2 s) -> step target_depth_ down toward 40 ms.
        if (++clean_frames_ >= 50) {
            clean_frames_ = 0;
            if (target_depth_ > kMinTargetDepth) target_depth_--;
        }
        return pop_slot(s, out);
    }
    conceal(out);  // frame really lost: newer ones are already here
    lost_++;
    clean_frames_ = 0;
    if (target_depth_ < kMaxTargetDepth) target_depth_++;
    next_++;
    if (concealed_ > 6) {
        reset(true);
        return false;
    }
    return true;
}

bool IRAM_ATTR JitterBuffer::pop_slot(Slot& s, int16_t* out) {
    // Decode ADPCM/Opus now (deferred from put) — radio RX path stays lean. (C2)
    if (s.codec == 1 && opus_dec_) {
        if (!opus_dec_(opus_ctx_, s.adpcm, s.data_len, out, kFrameSamples)) {
            memset(out, 0, kFrameSamples * sizeof(int16_t));
        }
    } else {
        AdpcmState st = s.enc_state;
        adpcm_decode(s.adpcm, kAdpcmBytes, out, st);
    }
    if (concealed_ > 0) {
        // Coming back from concealment: cross-fade over the first 5 ms (40 samples)
        // to avoid a step discontinuity. Precompute reciprocal to avoid per-sample division. (B1)
        const size_t kFade = kFrameSamples / 8;
        const float inv = 1.f / static_cast<float>(kFade + 1);
        for (size_t i = 0; i < kFade; i++) {
            float a = static_cast<float>(i + 1) * inv;
            out[i] = static_cast<int16_t>(out[i] * a + tail_ * (1.f - a));
        }
    }
    memcpy(last_, out, kFrameSamples * sizeof(int16_t));
    tail_ = out[kFrameSamples - 1];
    s.full = false;
    concealed_ = 0;
    next_++;
    return true;
}

void IRAM_ATTR JitterBuffer::conceal(int16_t* out) {
    // First lost frame: repeat the last one, fading from its end level to 0 so neither edge
    // steps. Further lost frames: silence.
    // Precompute reciprocals to replace per-sample division with multiply. (B2)
    concealed_++;
    if (concealed_ == 1) {
        const float inv_n = 1.f / static_cast<float>(kFrameSamples);       // fade-out gain step
        const float inv_8 = 8.f / static_cast<float>(kFrameSamples);       // = 1 / (kFrameSamples/8) lead-in blend
        const size_t kBlend = kFrameSamples / 8;
        for (size_t i = 0; i < kFrameSamples; i++) {
            float g = 1.f - static_cast<float>(i + 1) * inv_n;
            // Start from where playback stopped (tail_), then follow the repeated frame.
            float x = i < kBlend
                          ? tail_ + (last_[i] - tail_) * (static_cast<float>(i + 1) * inv_8)
                          : last_[i];
            out[i] = static_cast<int16_t>(x * g);
        }
    } else {
        memset(out, 0, kFrameSamples * sizeof(int16_t));
    }
    tail_ = out[kFrameSamples - 1];
}

bool JitterBuffer::has_frame(uint16_t frame_no) const {
    const Slot& s = slots_[frame_no % kSlots];
    return s.full && s.frame_no == frame_no;
}

const uint8_t* JitterBuffer::frame_data(uint16_t frame_no) const {
    const Slot& s = slots_[frame_no % kSlots];
    if (s.full && s.frame_no == frame_no) return s.adpcm;
    return nullptr;
}

}  // namespace wt

