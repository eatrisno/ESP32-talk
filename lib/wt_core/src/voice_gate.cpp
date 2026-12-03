#include "voice_gate.hpp"

#include <cmath>
#include <cstring>

#include "adpcm.hpp"
#include "dsp.hpp"
#include "jitter.hpp"

namespace wt {

bool VoiceGate::update(const int16_t* x, size_t n) {
    // Compute wideband energy + 1st-difference (high-frequency) energy + zero-crossings in O(N)
    // to reject sub-200 Hz wind buffeting / mic handling rumble before opening TX.
    float acc = 0.f;
    float hf_acc = 0.f;
    int zcr = 0;
    for (size_t i = 0; i < n; i++) {
        float cur = static_cast<float>(x[i]);
        acc += cur * cur;
        if (i > 0) {
            float prev = static_cast<float>(x[i - 1]);
            float diff = cur - prev;
            hf_acc += diff * diff;
            if ((x[i] >= 0 && x[i - 1] < 0) || (x[i] < 0 && x[i - 1] >= 0)) zcr++;
        }
    }
    rms_ = n ? sqrtf(acc / static_cast<float>(n)) : 0.f;
    if (frames_ < 25) {  // first second: take the quietest frame as the floor, send nothing
        floor_ = frames_ == 0 || rms_ < floor_ ? rms_ : floor_;
        if (floor_ < 35.f) floor_ = 35.f;
        frames_++;
        speech_now_ = false;
        wind_rejected_ = false;
        return false;
    }

    // Low-frequency wind / rumble signature: dominant energy below ~200 Hz
    // (for 300 Hz speech fundamental at 8 kHz, hf_acc/acc >= 0.055 and zcr >= 20;
    //  for <=140 Hz wind buffeting, hf_acc/acc <= 0.012 and zcr <= 11).
    bool is_low_wind = (acc > 1.f) && (hf_acc < 0.025f * acc) && (zcr < 15);
    wind_rejected_ = is_low_wind;

    // Noise floor: falls fast. Rises (~3 dB/s) while gate is closed or during low wind
    // so steady fan/wind adapts quickly without clipping sustained speech.
    if (rms_ < floor_) floor_ += (rms_ - floor_) * 0.3f;
    else if (hang_ == 0 || is_low_wind) floor_ *= 1.0139f;
    else if (open_frames_ > kMaxOpenFrames) floor_ *= 1.0139f;  // stuck open on noise
    if (floor_ < 35.f) floor_ = 35.f;

    const float kAbsMin = 160.f;              // ~ -46 dBFS: ignores quiet room/VBUS hiss
    float thr = floor_ * 2.4f;                // ~7.6 dB above learned noise floor
    if (thr < kAbsMin) thr = kAbsMin;
    speech_now_ = !is_low_wind && (rms_ > thr);
    if (speech_now_) hang_ = kHangFrames;
    else if (hang_ > 0) hang_--;
    open_frames_ = hang_ > 0 ? open_frames_ + 1 : 0;
    return hang_ > 0;
}

float pipeline_selftest(uint32_t mic_rate, uint32_t spk_rate) {
    // Streams one second of a 1 kHz tone through the path and fits the output on the fly.
    // Heap-allocated on demand so ~16 KB of buffers are freed immediately after the test.
    struct SelfTestBuf {
        int16_t mic[960], v8[400], pending[kFrameSamples], frame[kFrameSamples];
        int16_t up[kFrameSamples * 13];
        Resampler down, upr;
        JitterBuffer jb;
    };
    SelfTestBuf* buf = new SelfTestBuf();
    if (!buf) return -1.f;
    const double kHz = 1000.0, kAmp = 12000.0;
    buf->down.init(mic_rate, kVoiceRate);
    buf->upr.init(kVoiceRate, spk_rate);
    buf->jb.reset();
    AdpcmState enc;
    size_t acc = 0, out_i = 0;
    uint16_t fno = 0;
    uint64_t t = 0;
    const size_t skip = spk_rate / 5;  // 200 ms for the filters to settle
    double ss = 0, cc = 0, sc = 0, xs = 0, xc = 0, xx = 0;
    // 37-sample blocks on purpose: they never divide the rates evenly, like real USB
    // packets (44.1 kHz arrives as 44/45 samples per ms). Even 10 ms blocks would hide a
    // resampler that loses its phase between blocks.
    const size_t block = 37;
    for (uint64_t total = 0; total < mic_rate; total += block) {
        for (size_t i = 0; i < block; i++, t++)
            buf->mic[i] = static_cast<int16_t>(kAmp * sin(2 * M_PI * kHz * static_cast<double>(t % mic_rate) / mic_rate));
        size_t m = buf->down.process(buf->mic, block, buf->v8, 400);
        for (size_t i = 0; i < m; i++) {
            buf->pending[acc++] = buf->v8[i];
            if (acc < kFrameSamples) continue;
            acc = 0;
            AudioPayload a;
            uint8_t bytes[kAdpcmBytes];
            a.voice_id = 1;
            a.frame_no = fno++;
            a.adpcm_pred = enc.predictor;
            a.adpcm_index = static_cast<uint8_t>(enc.index);
            a.data_len = adpcm_encode(buf->pending, kFrameSamples, bytes, enc);
            a.data = bytes;
            buf->jb.put(a);
            if (!buf->jb.pop(buf->frame)) continue;
            size_t n = buf->upr.process(buf->frame, kFrameSamples, buf->up, sizeof(buf->up) / sizeof(buf->up[0]));
            for (size_t k = 0; k < n; k++, out_i++) {
                if (out_i < skip) continue;
                double w = 2 * M_PI * kHz * static_cast<double>(out_i) / spk_rate;
                double s = sin(w), c = cos(w), x = buf->up[k];
                ss += s * s; cc += c * c; sc += s * c;
                xs += x * s; xc += x * c; xx += x * x;
            }
        }
    }
    delete buf;
    if (out_i <= skip + spk_rate / 10) return -1.f;
    double det = ss * cc - sc * sc;
    double A = (xs * cc - xc * sc) / det, B = (xc * ss - xs * sc) / det;
    double sig = A * A * ss + 2 * A * B * sc + B * B * cc;   // energy of the fitted tone
    double err = xx - 2 * (A * xs + B * xc) + sig;          // energy of everything else
    double amp = sqrt(A * A + B * B);
    if (amp < kAmp * 0.85 || amp > kAmp * 1.15) return -2.f;
    return static_cast<float>(10 * log10(sig / (err + 1e-9)));
}

}  // namespace wt
