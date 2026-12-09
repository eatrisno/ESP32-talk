#include "voice_test.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>

#include "audio.hpp"
#include "config.hpp"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "radio.hpp"
#include "voice_codec.hpp"
#include "voice_link.hpp"

namespace voice_test {
namespace {

std::atomic<bool> s_running{false};
std::atomic<uint32_t> s_stop_at_ms{0};

portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
wt::StreamStats s_rx;     // guarded by s_mux
uint32_t s_rx_sender = 0;  // stream being counted (the last sender heard)

uint32_t now_ms() { return static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS); }

void gen_task(void*) {
    // 400 Hz at 8 kHz: exactly 16 periods per 40 ms frame, so every frame is the same tone.
    static int16_t pcm[wt::kFrameSamples];
    for (size_t i = 0; i < wt::kFrameSamples; i++)
        pcm[i] = static_cast<int16_t>(3000.f * sinf(2.f * 3.14159265f * 400.f * i / 8000.f));

    static voice_codec::Encoder enc;  // created once; its working memory is per task run
    bool opus = enc.init(cfg::kVoiceOpus);
    enc.reset();
    wt::VoiceSender tx;
    uint8_t voice_id = static_cast<uint8_t>(esp_random());
    uint16_t frame_no = static_cast<uint16_t>(esp_random());
    uint32_t sent = 0, rejected = 0;
    const uint32_t t_start = now_ms();
    TickType_t wake = xTaskGetTickCount();

    while (s_running && static_cast<int32_t>(now_ms() - s_stop_at_ms) < 0) {
        wt::VoiceFrame f = enc.encode(pcm, voice_id, frame_no++);
        if (audio::send_voice(tx, f)) sent++;  // same packets as live talk
        else rejected++;
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(wt::kFrameMs));
    }

    audio::end_over(tx);
    printf("vtest done: %lu ms, %lu voice frames queued, %lu rejected (TX backlog), codec %s, "
           "copies +%d/+%d frames, slowest encode %.1f ms\n",
           (unsigned long)(now_ms() - t_start), (unsigned long)sent, (unsigned long)rejected,
           opus && enc.opus() ? "Opus 12k" : "ADPCM", wt::kCopyDelayFrames, wt::kMaxCopyAge,
           enc.max_us() / 1000.f);
    s_running = false;
    vTaskDelete(nullptr);
}

}  // namespace

bool start(uint32_t seconds) {
    if (seconds == 0) seconds = 30;
    if (seconds > 3600) seconds = 3600;
    s_stop_at_ms = now_ms() + seconds * 1000;
    if (s_running.exchange(true)) return true;  // already running: only the end time moves
    if (xTaskCreatePinnedToCore(gen_task, "vtest", 8192, nullptr, 8, nullptr, 1) != pdPASS) {
        s_running = false;
        return false;
    }
    return true;
}

void stop() { s_running = false; }
bool running() { return s_running; }

void on_audio(uint32_t sender, uint16_t frame_no) {
    portENTER_CRITICAL(&s_mux);
    if (sender != s_rx_sender) {
        s_rx.reset();
        s_rx_sender = sender;
    }
    s_rx.on_frame(frame_no);
    portEXIT_CRITICAL(&s_mux);
}

void reset_stats() {
    portENTER_CRITICAL(&s_mux);
    s_rx.reset();
    s_rx_sender = 0;
    portEXIT_CRITICAL(&s_mux);
}

void print_stats() {
    portENTER_CRITICAL(&s_mux);
    wt::StreamStats st = s_rx;
    uint32_t sender = s_rx_sender;
    portEXIT_CRITICAL(&s_mux);
    if (!sender || !st.expected()) {
        printf("vstat: no voice frames received yet (run 'vtest <s>' on the other node)\n");
        return;
    }
    printf("vstat from %08lx: expected %lu  received %lu (only via copy %lu)  lost %lu  dup %lu\n"
           "       delivery %.1f%%  (longest gap on arrival %u frames = %u ms)\n",
           (unsigned long)sender, (unsigned long)st.expected(), (unsigned long)st.received(),
           (unsigned long)st.filled_late(), (unsigned long)st.lost(), (unsigned long)st.duplicates(),
           st.pdr(), st.max_gap(),
           static_cast<unsigned>(st.max_gap() * wt::kFrameMs));
}

}  // namespace voice_test
