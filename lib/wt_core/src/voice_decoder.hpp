#pragma once
// Turns the jitter buffer's coded frames into PCM, for one stream. Never fails: a frame that
// cannot be decoded is concealed instead. Opus itself is supplied by the firmware (OpusBackend),
// so this stays host-testable; ADPCM and the pitch concealment (wt::Plc) are built in.
#include <cstddef>
#include <cstdint>

#include "plc.hpp"
#include "protocol.hpp"

namespace wt {

struct CodedFrame {
    uint8_t codec = CODEC_ADPCM;
    uint8_t len = 0;
    uint8_t data[kMaxCodedBytes] = {};
};

class OpusBackend {
public:
    virtual ~OpusBackend() = default;
    // Decodes one packet (data == nullptr: Opus's own concealment). Returns samples written
    // (kFrameSamples on success) or < 0.
    virtual int decode(const uint8_t* data, size_t len, int16_t* out, size_t samples) = 0;
    virtual void reset() = 0;
};

class FrameDecoder {
public:
    explicit FrameDecoder(OpusBackend* opus = nullptr) : opus_(opus) {}
    void set_opus(OpusBackend* opus) { opus_ = opus; }
    // New stream: forget history.
    void reset();
    void decode(const CodedFrame& f, int16_t* out);
    void conceal(int16_t* out);
    uint32_t bad_frames() const { return bad_; }  // frames that failed to decode (concealed)

private:
    OpusBackend* opus_;
    Plc plc_;
    uint8_t last_codec_ = CODEC_ADPCM;
    uint32_t bad_ = 0;
};

}  // namespace wt
