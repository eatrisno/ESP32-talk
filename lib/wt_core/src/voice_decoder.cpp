#include "voice_decoder.hpp"

#include "adpcm.hpp"

namespace wt {

void FrameDecoder::reset() {
    plc_.reset();
    if (opus_) opus_->reset();
    last_codec_ = CODEC_ADPCM;
}

void FrameDecoder::decode(const CodedFrame& f, int16_t* out) {
    bool ok = false;
    if (f.codec == CODEC_ADPCM && f.len == kAdpcmCodedBytes && f.data[2] <= 88) {
        AdpcmState st;
        st.predictor = static_cast<int16_t>(f.data[0] | (f.data[1] << 8));
        st.index = static_cast<int8_t>(f.data[2]);
        adpcm_decode(f.data + 3, kAdpcmBytes, out, st);
        ok = true;
    } else if (f.codec == CODEC_OPUS && opus_ && f.len > 0) {
        ok = opus_->decode(f.data, f.len, out, kFrameSamples) == static_cast<int>(kFrameSamples);
    }
    if (!ok) {
        bad_++;
        conceal(out);
        return;
    }
    last_codec_ = f.codec;
    plc_.good(out);  // keeps the pitch history (and smooths out of a pitch concealment)
}

void FrameDecoder::conceal(int16_t* out) {
    // Opus conceals best itself (it also keeps its own state in step); otherwise pitch repetition.
    if (last_codec_ == CODEC_OPUS && opus_ &&
        opus_->decode(nullptr, 0, out, kFrameSamples) == static_cast<int>(kFrameSamples))
        return;
    plc_.conceal(out);
}

}  // namespace wt
