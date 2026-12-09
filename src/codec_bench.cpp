#include "codec_bench.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "opus.h"
#include "protocol.hpp"

namespace codec_bench {
namespace {

constexpr int kFrames = 100;
constexpr uint32_t kStack = 12288;  // 4 s of audio per configuration

// Speech-like test signal: glottal-ish harmonics with gliding pitch, formant weighting, noise bursts.
void make_frame(int16_t* out, int frame) {
    static float phase = 0;
    static uint32_t rng = 12345;
    for (size_t i = 0; i < wt::kFrameSamples; i++) {
        float t = (frame * wt::kFrameSamples + i) / 8000.0f;
        float f0 = 120 + 60 * sinf(2 * 3.14159f * 0.7f * t);
        phase += 2 * 3.14159f * f0 / 8000.0f;
        if (phase > 2 * 3.14159f) phase -= 2 * 3.14159f;
        float v = 0;
        for (int h = 1; h <= 20; h++) {
            float fh = f0 * h;
            if (fh > 3600) break;
            float formant = expf(-powf((fh - 700) / 300, 2)) + 0.6f * expf(-powf((fh - 1200) / 400, 2)) +
                            0.3f * expf(-powf((fh - 2500) / 500, 2));
            v += (0.2f + formant) * sinf(h * phase) / h;
        }
        rng = rng * 1664525 + 1013904223;
        float noise = ((rng >> 16) / 32768.0f - 1.0f);
        bool unvoiced = (frame % 12) == 5;
        float s = unvoiced ? 0.3f * noise : 0.5f * v + 0.02f * noise;
        int x = static_cast<int>(s * 12000);
        out[i] = static_cast<int16_t>(x > 32767 ? 32767 : (x < -32768 ? -32768 : x));
    }
}

void print_heap(const char* when) {
    printf("  heap %-14s internal free %6u (min %6u, largest %6u)  psram free %7u\n", when,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

void run(int bitrate, int complexity) {
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(8000, 1, OPUS_APPLICATION_VOIP, &err);
    OpusDecoder* dec = opus_decoder_create(8000, 1, &err);
    if (!enc || !dec) {
        printf("  create failed (%d)\n", err);
        if (enc) opus_encoder_destroy(enc);
        if (dec) opus_decoder_destroy(dec);
        return;
    }
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(bitrate));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(complexity));
    opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(enc, OPUS_SET_VBR(0));  // constant size: predictable airtime
    opus_encoder_ctl(enc, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_NARROWBAND));

    static int16_t pcm[wt::kFrameSamples], outpcm[wt::kFrameSamples];
    uint8_t pkt[200];
    int64_t enc_sum = 0, dec_sum = 0, plc_sum = 0, enc_max = 0, dec_max = 0;
    int bytes_min = 999, bytes_max = 0;
    for (int f = 0; f < kFrames; f++) {
        make_frame(pcm, f);
        int64_t t0 = esp_timer_get_time();
        int n = opus_encode(enc, pcm, wt::kFrameSamples, pkt, sizeof pkt);
        int64_t t1 = esp_timer_get_time();
        int got = opus_decode(dec, pkt, n, outpcm, wt::kFrameSamples, 0);
        int64_t t2 = esp_timer_get_time();
        int plc = opus_decode(dec, nullptr, 0, outpcm, wt::kFrameSamples, 0);  // concealment cost
        int64_t t3 = esp_timer_get_time();
        if (n < 0 || got != (int)wt::kFrameSamples || plc != (int)wt::kFrameSamples) {
            printf("  frame %d: enc %d dec %d plc %d FAILED\n", f, n, got, plc);
            break;
        }
        enc_sum += t1 - t0; dec_sum += t2 - t1; plc_sum += t3 - t2;
        if (t1 - t0 > enc_max) enc_max = t1 - t0;
        if (t2 - t1 > dec_max) dec_max = t2 - t1;
        if (n < bytes_min) bytes_min = n;
        if (n > bytes_max) bytes_max = n;
        if (f % 10 == 9) vTaskDelay(1);  // let the idle task feed the watchdog
    }
    printf("  %5d bit/s cx %d: %3d..%3d B/frame  enc avg %5lld max %5lld us  dec avg %4lld max %4lld us  plc %4lld us"
           "  => %.1f%% of a core per talker\n",
           bitrate, complexity, bytes_min, bytes_max, enc_sum / kFrames, enc_max, dec_sum / kFrames, dec_max,
           plc_sum / kFrames, (enc_sum + dec_sum) / kFrames / 400.0);
    printf("    stack used so far %u B\n", (unsigned)(kStack - uxTaskGetStackHighWaterMark(nullptr)));
    opus_encoder_destroy(enc);
    opus_decoder_destroy(dec);
}

void task(void*) {
    printf("codecbench: Opus 8 kHz mono, 40 ms frames, CBR, narrowband; encoder sizes %d B, decoder %d B\n",
           opus_encoder_get_size(1), opus_decoder_get_size(1));
    print_heap("before");
    run(wt::kOpusBitrate, 0);  // the live setting (voice_codec.cpp)
    run(wt::kOpusBitrate, 2);
    print_heap("after");
    printf("  bench task stack: %u B used of %u\n", (unsigned)(kStack - uxTaskGetStackHighWaterMark(nullptr)), (unsigned)kStack);
    printf("codecbench done\n");
    vTaskDelete(nullptr);
}

}  // namespace

bool start() {
    return xTaskCreatePinnedToCore(task, "cbench", kStack, nullptr, 8, nullptr, 1) == pdPASS;
}

}  // namespace codec_bench
