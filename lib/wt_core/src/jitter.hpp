#pragma once
// Per-talker jitter buffer. Frames are placed by frame number, so out-of-order and
// duplicate packets are handled. A missing frame is concealed by wt::Plc (pitch-synchronous
// repetition), and the play-out depth adapts slowly to keep the two nodes' clocks from drifting
// apart. The depth never drops below kResendDelayFrames + 1, so a frame's delayed resend copy
// still arrives before its playout turn.
#include <cstddef>
#include <cstdint>

#include "adpcm.hpp"
#include "plc.hpp"
#include "protocol.hpp"

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#elif !defined(IRAM_ATTR)
#define IRAM_ATTR
#endif

namespace wt {

class JitterBuffer {
public:
    static constexpr int kSlots = 16;          // 640 ms of capacity
    static constexpr int kMinTargetDepth = kResendDelayFrames + 1;  // 160 ms: resend copies in time
    static constexpr int kTargetDepth = kMinTargetDepth;            // start-up delay
    static constexpr int kMaxTargetDepth = kMinTargetDepth + 2;     // 240 ms ceiling under jitter

    void reset(bool keep_target = false);
    // Stores a received ADPCM audio frame (decoded lazily on pop_slot).
    void put(const AudioPayload& a);
    // Pops one kFrameSamples frame. Returns false while idle/pre-buffering
    // (out is not touched then).
    bool pop(int16_t* out);
    bool active() const { return started_; }
    uint32_t lost() const { return lost_; }          // frames that never arrived
    uint32_t late() const { return late_; }          // frames that arrived after their turn
    uint32_t underruns() const { return underruns_; }  // waited for a not-yet-due frame
    uint32_t drift_skips() const { return drift_skips_; }
    int target_depth() const { return target_depth_; }
    // Frames buffered ahead of the play position (latency = depth * 40 ms).
    int depth() const;
    // FEC helpers: check if a specific frame_no exists in a slot, and get its raw ADPCM data.
    bool has_frame(uint16_t frame_no) const;
    const uint8_t* frame_data(uint16_t frame_no) const;

private:
    struct Slot {
        bool       full = false;
        uint16_t   frame_no = 0;
        uint8_t    adpcm[kAdpcmBytes];
        AdpcmState enc_state;  // predictor + step index at frame start
    };
    bool pop_slot(Slot& s, int16_t* out);
    void conceal(int16_t* out);
    Slot     slots_[kSlots];
    bool     started_ = false;
    bool     have_any_ = false;
    uint16_t next_ = 0;        // next frame number to play
    uint16_t newest_ = 0;
    int      concealed_ = 0;   // consecutive concealed frames
    int      over_ = 0;        // consecutive pops with the buffer above target
    int      target_depth_ = kTargetDepth;
    int      clean_frames_ = 0;
    Plc      plc_;
    uint32_t lost_ = 0, late_ = 0, underruns_ = 0, drift_skips_ = 0;
    uint8_t  voice_id_ = 0;
};

}  // namespace wt
