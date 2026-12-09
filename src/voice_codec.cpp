#include "voice_codec.hpp"

#include <cstring>

#include "adpcm.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "opus.h"

namespace voice_codec {
namespace {
const char* TAG = "codec";
constexpr int64_t kSlowUs = 30000;  // of a 40 ms frame
constexpr int kSlowFrames = 10;
}  // namespace

bool Encoder::init(bool want_opus) {
    if (!want_opus || enc_) return opus();
    int err = OPUS_OK;
    enc_ = opus_encoder_create(8000, 1, OPUS_APPLICATION_VOIP, &err);
    if (!enc_ || err != OPUS_OK) {
        ESP_LOGE(TAG, "Opus encoder unavailable (%d): sending ADPCM", err);
        enc_ = nullptr;
        return false;
    }
    opus_encoder_ctl(enc_, OPUS_SET_BITRATE(wt::kOpusBitrate));
    opus_encoder_ctl(enc_, OPUS_SET_VBR(0));  // constant size: frame + copy always pair in one packet
    opus_encoder_ctl(enc_, OPUS_SET_COMPLEXITY(0));  // measured 11 ms avg / 14 ms max per frame
    opus_encoder_ctl(enc_, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(enc_, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_NARROWBAND));
    opus_encoder_ctl(enc_, OPUS_SET_DTX(0));
    // Warm-up: Opus allocates this task's working memory on first use; do it now, not mid-over.
    int16_t silence[wt::kFrameSamples] = {};
    uint8_t tmp[wt::kMaxCodedBytes];
    int n = opus_encode(enc_, silence, wt::kFrameSamples, tmp, sizeof tmp);
    opus_encoder_ctl(enc_, OPUS_RESET_STATE);
    if (n <= 0) {
        ESP_LOGE(TAG, "Opus encoder test failed (%d): sending ADPCM", n);
        broken_ = true;
        return false;
    }
    ESP_LOGI(TAG, "Opus encoder ready: %d bit/s CBR, %u B per 40 ms", wt::kOpusBitrate, (unsigned)n);
    return true;
}

void Encoder::reset() {
    adpcm_ = wt::AdpcmState();
    disabled_ = false;  // a new over: try Opus again
    slow_ = 0;
    if (enc_) opus_encoder_ctl(enc_, OPUS_RESET_STATE);
}

wt::VoiceFrame Encoder::encode(const int16_t* pcm, uint8_t voice_id, uint16_t frame_no) {
    wt::VoiceFrame f;
    f.voice_id = voice_id;
    f.frame_no = frame_no;
    f.data = buf_;
    if (opus()) {
        int64_t t0 = esp_timer_get_time();
        int n = opus_encode(enc_, pcm, wt::kFrameSamples, buf_, sizeof buf_);
        int64_t dt = esp_timer_get_time() - t0;
        if (dt > max_us_) max_us_ = static_cast<uint32_t>(dt);
        slow_ = dt > kSlowUs ? slow_ + 1 : 0;
        if (slow_ >= kSlowFrames) {
            disabled_ = true;
            trips_++;
            ESP_LOGW(TAG, "Opus encode too slow (%lld us): ADPCM for the rest of this over", (long long)dt);
        }
        if (n > 0) {
            f.codec = wt::CODEC_OPUS;
            f.len = static_cast<uint8_t>(n);
            return f;
        }
        errors_++;
    }
    // ADPCM: the frame carries its own start state, so switching codecs mid-over is safe.
    buf_[0] = static_cast<uint16_t>(adpcm_.predictor);
    buf_[1] = static_cast<uint16_t>(adpcm_.predictor) >> 8;
    buf_[2] = static_cast<uint8_t>(adpcm_.index);
    wt::adpcm_encode(pcm, wt::kFrameSamples, buf_ + 3, adpcm_);
    f.codec = wt::CODEC_ADPCM;
    f.len = wt::kAdpcmCodedBytes;
    return f;
}

bool Decoder::init() {
    if (dec_) return true;
    int err = OPUS_OK;
    dec_ = opus_decoder_create(8000, 1, &err);
    if (!dec_ || err != OPUS_OK) {
        ESP_LOGE(TAG, "Opus decoder unavailable (%d): Opus voice from others will be silent", err);
        dec_ = nullptr;
        return false;
    }
    return true;
}

int Decoder::decode(const uint8_t* data, size_t len, int16_t* out, size_t samples) {
    if (!dec_) return -1;
    return opus_decode(dec_, data, static_cast<opus_int32>(data ? len : 0), out, static_cast<int>(samples), 0);
}

void Decoder::reset() {
    if (dec_) opus_decoder_ctl(dec_, OPUS_RESET_STATE);
}

}  // namespace voice_codec
