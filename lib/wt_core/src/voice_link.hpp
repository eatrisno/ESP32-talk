#pragma once
// Voice-stream helpers shared by the mic path and the field-test generator:
//   VoiceSender - sender side: one MSG_VOICE packet per frame, carrying the new frame and
//                 unchanged copies of the frames kCopyDelayFrames and 2x that older (80, 160 ms).
//   StreamStats - receiver side: delivery accounting for one voice stream (frames expected,
//                 received, filled by a late copy, lost, longest gap) over a 64-frame window.
#include <cstddef>
#include <cstdint>

#include "protocol.hpp"

namespace wt {

// One packet to put on air.
struct VoicePkt {
    MsgType type = MSG_VOICE;
    bool    redundant = false;  // only a copy (end of an over, or frames too large to pair)
    uint8_t len = 0;
    uint8_t data[kMaxPlainV1] = {};
};

class VoiceSender {
public:
    void reset() { count_ = 0; head_ = 0; }
    // Packets for this frame, in send order: 1, or 2 when frame + copies do not fit one packet
    // (ADPCM): then only the oldest copy is sent, in its own packet, first.
    int on_frame(const VoiceFrame& f, VoicePkt out[2]);
    // After the last frame of an over: the copies still owed, oldest first (0 when none left).
    int flush(VoicePkt& out);

private:
    struct Stored {
        VoiceFrame f;
        uint8_t    bytes[kMaxCodedBytes];
    };
    const VoiceFrame* stored(uint16_t frame_no);
    Stored ring_[kMaxCopyAge];
    int count_ = 0;  // frames stored (<= kMaxCopyAge)
    int head_ = 0;   // slot of the oldest stored frame
    uint8_t voice_ = 0;
};

class StreamStats {
public:
    void reset() { *this = StreamStats(); }
    // A voice frame arrived (the new frame or a copy).
    void on_frame(uint16_t frame_no);

    uint32_t expected() const { return expected_; }
    uint32_t received() const { return received_; }
    uint32_t duplicates() const { return dups_; }
    uint32_t filled_late() const { return late_; }  // arrived after newer frames (resend copy / reorder)
    uint32_t lost() const {
        return expected_ > received_ ? expected_ - received_ : 0;
    }
    uint16_t max_gap() const { return max_gap_; }  // longest run of frames missing on arrival
    // Delivery ratio in percent, copies included (100 when nothing expected).
    float pdr() const { return expected_ ? 100.f * received_ / expected_ : 100.f; }

private:
    static constexpr int kWindow = 64;
    // Moves the window so `frame_no` is the newest position (counting the frames skipped).
    void advance_to(uint16_t frame_no);
    bool has(int back) const { return back >= 0 && back < kWindow && (bits_ >> back) & 1u; }
    void set(int back) { bits_ |= (uint64_t{1} << back); }
    int  back_of(uint16_t frame_no) const { return static_cast<int16_t>(newest_ - frame_no); }

    bool     started_ = false;
    uint16_t newest_ = 0;
    uint64_t bits_ = 0;  // bit i: frame (newest_ - i) received
    uint32_t expected_ = 0, received_ = 0, dups_ = 0, late_ = 0;
    uint16_t max_gap_ = 0;
};

}  // namespace wt
