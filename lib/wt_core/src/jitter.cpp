#include "jitter.hpp"

#include <cstring>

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
    gen_++;
}

void JitterBuffer::put(const AudioPayload& a) {
    uint8_t coded[kAdpcmCodedBytes];
    put(adpcm_frame(a, coded));
}

void JitterBuffer::put(const VoiceFrame& a, bool copy) {
    if (!a.data || a.len == 0 || a.len > kMaxCodedBytes) return;
    if (have_any_ && a.voice_id != voice_id_) reset(true);  // talker started a new over; keep adapted depth
    if (!have_any_) {
        have_any_ = true;
        voice_id_ = a.voice_id;
        next_ = a.frame_no;
        newest_ = a.frame_no;
    }
    if (started_ && dist(a.frame_no, next_) < 0) {
        if (!copy) late_++;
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
    if (s.full && s.frame_no == a.frame_no) return;  // duplicate
    s.f.codec = a.codec;
    s.f.len = a.len;
    memcpy(s.f.data, a.data, a.len);
    s.frame_no = a.frame_no;
    s.full = true;
    if (dist(a.frame_no, newest_) > 0) newest_ = a.frame_no;
}

int JitterBuffer::depth() const {
    if (!have_any_) return 0;
    int d = dist(newest_, next_) + 1;
    return d < 0 ? 0 : d;
}

bool JitterBuffer::pop(int16_t* out) {
    CodedFrame f;
    Next n = next(f);
    if (n == Next::Idle) return false;
    if (dec_gen_ != gen_) {  // new stream since the last frame we decoded
        dec_.reset();
        dec_gen_ = gen_;
    }
    if (n == Next::Frame) dec_.decode(f, out);
    else dec_.conceal(out);
    return true;
}

JitterBuffer::Next JitterBuffer::next(CodedFrame& f) {
    if (!have_any_) return Next::Idle;
    int depth = dist(newest_, next_) + 1;
    if (!started_) {
        if (depth < target_depth_) return Next::Idle;
        started_ = true;
    }
    Slot& s = slots_[next_ % kSlots];
    bool have = s.full && s.frame_no == next_;
    if (!have && depth <= 0) {
        // Waiting for a frame not even sent yet (sender slower / stream ending): conceal, no skip.
        underruns_++;
        clean_frames_ = 0;
        if (target_depth_ < kMaxTargetDepth) target_depth_++;
        return missing();
    }
    // Persistently deeper than wanted (sender clock faster, or holds stacked up under heavy loss):
    // trim. Never above kMaxTargetDepth, so the delay stays <= 200 ms.
    int trim_above = target_depth_ + 1 < kMaxTargetDepth ? target_depth_ + 1 : kMaxTargetDepth;
    if (depth > trim_above) over_++;
    else over_ = 0;
    if (over_ >= 10 && have) {
        // Persistently too deep (sender clock faster): drop one frame to catch up.
        over_ = 0;
        s.full = false;
        next_++;
        drift_skips_++;
        Slot& n = slots_[next_ % kSlots];
        if (!(n.full && n.frame_no == next_)) {
            lost_++;
            clean_frames_ = 0;
            next_++;
            return missing();
        }
        return take(n, f);
    }
    if (have) {
        if (protect_left_ > 0) protect_left_--;
        int floor = protect_left_ > 0 ? kProtectDepth : kMinTargetDepth;
        if (++clean_frames_ >= 50) {
            clean_frames_ = 0;
            if (target_depth_ > floor) target_depth_--;
        }
        return take(s, f);
    }
    clean_frames_ = 0;
    protect();
    if (dist(newest_, next_) < kMaxCopyAge) {
        // A copy of this frame can still arrive (it rides in the packets kCopyDelayFrames and
        // kMaxCopyAge later): hold one frame instead of skipping it. The delay grows by 40 ms.
        holds_++;
        return missing();
    }
    lost_++;
    next_++;
    return missing();
}

void JitterBuffer::protect() {
    protect_left_ = kProtectFrames;
    if (target_depth_ < kProtectDepth) target_depth_ = kProtectDepth;
}

JitterBuffer::Next JitterBuffer::take(Slot& s, CodedFrame& f) {
    f = s.f;
    s.full = false;
    concealed_ = 0;
    next_++;
    return Next::Frame;
}

JitterBuffer::Next JitterBuffer::missing() {
    if (++concealed_ > 6) {
        if (dist(newest_, next_) >= 0) {
            // A fade has just ended: newer frames are already waiting. This used to be taken
            // for "the over has ended", which threw those frames away and added the start-up
            // delay again, so a 240 ms fade cost about 440 ms of speech. Jump to the oldest
            // frame held instead and carry on.
            while (dist(newest_, next_) >= 0) {
                const Slot& s = slots_[next_ % kSlots];
                if (s.full && s.frame_no == next_) break;
                next_++;
                lost_++;
            }
            concealed_ = 0;
            return Next::Missing;
        }
        reset(true);  // 7 frames (280 ms) with nothing at all: the over has ended
        return Next::Idle;
    }
    return Next::Missing;
}

bool JitterBuffer::has_frame(uint16_t frame_no) const {
    const Slot& s = slots_[frame_no % kSlots];
    return s.full && s.frame_no == frame_no;
}

}  // namespace wt
