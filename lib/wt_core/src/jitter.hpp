#pragma once
// Per-talker jitter buffer. Frames are placed by frame number, so out-of-order and
// duplicate packets are handled. A missing frame is concealed (last frame faded out),
// and the play-out depth adapts slowly to keep the two nodes' clocks from drifting apart.
#include <cstddef>
#include <cstdint>

#include "adpcm.hpp"
#include "protocol.hpp"

#ifndef IRAM_ATTR
#define IRAM_ATTR
#endif

namespace wt {

class JitterBuffer {
public:
    static constexpr int kSlots = 16;          // 640 ms of capacity
    static constexpr int kMinTargetDepth = 1;  // 40 ms on clean links
    static constexpr int kTargetDepth = 2;     // 80 ms initial/default start-up delay
    static constexpr int kMaxTargetDepth = 4;  // 160 ms ceiling under jitter/loss

    using OpusDecodeFn = bool (*)(void* ctx, const uint8_t* data, size_t len, int16_t* out, size_t samples);
    void set_opus_decoder(OpusDecodeFn fn, void* ctx) { opus_dec_ = fn; opus_ctx_ = ctx; }

    void reset(bool keep_target = false);
    // Stores a received audio frame (decoded immediately with the state it carries).
    void put(const AudioPayload& a);
    void put_opus(const OpusPayload& a);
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
        bool      full = false;
        uint8_t   codec = 0;       // 0 = ADPCM, 1 = Opus
        uint8_t   data_len = 0;    // encoded bytes in adpcm[]
        uint16_t  frame_no = 0;
        // Store raw ADPCM (160 B) or Opus (<=160 B) rather than decoded PCM (640 B):
        // 4× smaller per slot → ~40 KB freed across all talker jitter buffers.
        // Decoding is deferred to pop_slot() so the radio RX path stays lean. (C2)
        uint8_t    adpcm[kAdpcmBytes];
        AdpcmState enc_state;  // predictor + step index at frame start
    };
    bool IRAM_ATTR pop_slot(Slot& s, int16_t* out);
    void IRAM_ATTR conceal(int16_t* out);
    Slot     slots_[kSlots];
    OpusDecodeFn opus_dec_ = nullptr;
    void*        opus_ctx_ = nullptr;
    bool     started_ = false;
    bool     have_any_ = false;
    uint16_t next_ = 0;        // next frame number to play
    uint16_t newest_ = 0;
    int      concealed_ = 0;   // consecutive concealed frames
    int      over_ = 0;        // consecutive pops with the buffer above target
    int      target_depth_ = kTargetDepth;
    int      clean_frames_ = 0;
    int16_t  last_[kFrameSamples] = {};
    int16_t  tail_ = 0;        // last sample sent to the output
    uint32_t lost_ = 0, late_ = 0, underruns_ = 0, drift_skips_ = 0;
    uint8_t  voice_id_ = 0;
};

}  // namespace wt
