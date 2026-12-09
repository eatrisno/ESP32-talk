#pragma once
// Voice-stream helpers shared by the mic path and the field-test generator:
//   FecPairer   - sender side: pairs consecutive ADPCM frames and produces their XOR parity.
//   StreamStats - receiver side: delivery accounting for one voice stream (frames expected,
//                 received, recovered by parity, lost, longest gap) over a 64-frame window.
#include <cstddef>
#include <cstdint>

#include "protocol.hpp"

namespace wt {

class FecPairer {
public:
    void reset() { have_ = false; }
    // Feed every audio frame as it is sent. Returns true when `out` holds the parity of the
    // previous frame and this one (out.parity points into this object until the next push).
    bool push(const AudioPayload& a, AudioFecPayload& out);

private:
    bool     have_ = false;
    uint8_t  voice_ = 0;
    uint16_t frame_ = 0;
    int16_t  pred_ = 0;
    uint8_t  index_ = 0;
    uint8_t  data_[kAdpcmBytes] = {};
    uint8_t  parity_[kAdpcmBytes] = {};
};

class StreamStats {
public:
    void reset() { *this = StreamStats(); }
    // A primary audio frame arrived.
    void on_frame(uint16_t frame_no);
    // A parity frame for (a, b) arrived: recovers the one of them that is missing, if exactly one is.
    void on_fec(uint16_t frame_a, uint16_t frame_b);

    uint32_t expected() const { return expected_; }
    uint32_t received() const { return received_; }
    uint32_t recovered() const { return recovered_; }
    uint32_t duplicates() const { return dups_; }
    uint32_t lost() const {
        uint32_t got = received_ + recovered_;
        return expected_ > got ? expected_ - got : 0;
    }
    uint16_t max_gap() const { return max_gap_; }  // longest run of frames missing on arrival
    // Delivery ratio in percent, before and after parity recovery (100 when nothing expected).
    float pdr_raw() const { return expected_ ? 100.f * received_ / expected_ : 100.f; }
    float pdr_fec() const { return expected_ ? 100.f * (received_ + recovered_) / expected_ : 100.f; }

private:
    static constexpr int kWindow = 64;
    // Moves the window so `frame_no` is the newest position (counting the frames skipped).
    void advance_to(uint16_t frame_no);
    bool has(int back) const { return back >= 0 && back < kWindow && (bits_ >> back) & 1u; }
    void set(int back) { bits_ |= (uint64_t{1} << back); }
    int  back_of(uint16_t frame_no) const { return static_cast<int16_t>(newest_ - frame_no); }

    bool     started_ = false;
    uint16_t newest_ = 0;
    uint64_t bits_ = 0;  // bit i: frame (newest_ - i) received or recovered
    uint32_t expected_ = 0, received_ = 0, recovered_ = 0, dups_ = 0;
    uint16_t max_gap_ = 0;
};

}  // namespace wt
