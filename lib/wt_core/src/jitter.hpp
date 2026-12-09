#pragma once
// Per-talker jitter buffer of coded frames (any codec). Frames are placed by frame number, so
// out-of-order and duplicate packets are handled. next() hands out the frame due now, or says it
// is missing (to be concealed); decoding is separate (FrameDecoder), so the firmware can decode
// outside the lock the radio task needs. The play-out depth adapts slowly to keep the two nodes'
// clocks from drifting apart.
//
// Adaptive delay: on a clean link frames play 80 ms after arrival. When a frame is missing but a
// copy of it can still come (copies ride kCopyDelayFrames and 2x that later), playback holds (one
// concealed frame, no skip) until the copy arrives, so even the first loss is recovered; the delay
// then stays up to 200 ms ("protected") until the link has been clean for kProtectFrames.
#include <cstddef>
#include <cstdint>

#include "protocol.hpp"
#include "voice_decoder.hpp"

namespace wt {

class JitterBuffer {
public:
    static constexpr int kSlots = 16;          // 640 ms of capacity
    static constexpr int kMinTargetDepth = 2;                    // 80 ms on a clean link
    static constexpr int kTargetDepth = kMinTargetDepth;         // start-up delay
    static constexpr int kProtectDepth = kMaxCopyAge + 1;        // 200 ms: every copy arrives in time
    static constexpr int kMaxTargetDepth = kProtectDepth;        // 200 ms ceiling: deeper is trimmed
    static constexpr int kProtectFrames = 250;                   // stay protected 10 s after a loss

    enum class Next : uint8_t { Idle, Frame, Missing };

    void reset(bool keep_target = false);
    // Stores a received coded frame (rejected if its length is invalid). copy: it rode in a later
    // packet; one for a frame already played is expected and not counted as late.
    void put(const VoiceFrame& f, bool copy = false);
    // Legacy ADPCM payload (MSG_AUDIO: local voicemail playback).
    void put(const AudioPayload& a);
    // The frame due now: Frame (f filled), Missing (conceal one frame), or Idle (nothing to play:
    // pre-buffering, or the stream ended).
    Next next(CodedFrame& f);
    // Incremented on every reset: a decoder for this stream must reset when it changes.
    uint32_t stream_gen() const { return gen_; }
    // next() + decode with the built-in decoder (ADPCM / pitch concealment; tests and loopback).
    // Returns false while idle (out is not touched then).
    bool pop(int16_t* out);
    bool active() const { return started_; }
    uint32_t lost() const { return lost_; }          // frames that never arrived
    uint32_t late() const { return late_; }          // frames that arrived after their turn
    uint32_t underruns() const { return underruns_; }  // waited for a not-yet-due frame
    uint32_t drift_skips() const { return drift_skips_; }
    uint32_t holds() const { return holds_; }        // waited for a copy instead of losing a frame
    bool protected_mode() const { return protect_left_ > 0; }
    int target_depth() const { return target_depth_; }
    // Frames buffered ahead of the play position (latency = depth * 40 ms).
    int depth() const;
    bool has_frame(uint16_t frame_no) const;
    FrameDecoder& decoder() { return dec_; }

private:
    struct Slot {
        bool       full = false;
        uint16_t   frame_no = 0;
        CodedFrame f;
    };
    Next take(Slot& s, CodedFrame& f);
    Next missing();
    void protect();
    Slot     slots_[kSlots];
    bool     started_ = false;
    bool     have_any_ = false;
    uint16_t next_ = 0;        // next frame number to play
    uint16_t newest_ = 0;
    int      concealed_ = 0;   // consecutive concealed frames
    int      over_ = 0;        // consecutive pops with the buffer above target
    int      target_depth_ = kTargetDepth;
    int      clean_frames_ = 0;
    int      protect_left_ = 0;  // frames until the delay may drop back below kProtectDepth
    uint32_t gen_ = 0;
    FrameDecoder dec_;         // for pop()
    uint32_t dec_gen_ = ~0u;
    uint32_t lost_ = 0, late_ = 0, underruns_ = 0, drift_skips_ = 0, holds_ = 0;
    uint8_t  voice_id_ = 0;
};

}  // namespace wt
