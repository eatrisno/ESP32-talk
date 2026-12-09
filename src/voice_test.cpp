#include "voice_test.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>

#include "adpcm.hpp"
#include "config.hpp"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "radio.hpp"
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

    wt::AdpcmState enc;
    wt::FecPairer fec;
    uint8_t voice_id = static_cast<uint8_t>(esp_random());
    uint16_t frame_no = static_cast<uint16_t>(esp_random());
    uint32_t sent = 0, rejected = 0, parity = 0;
    const uint32_t t_start = now_ms();
    TickType_t wake = xTaskGetTickCount();

    while (s_running && static_cast<int32_t>(now_ms() - s_stop_at_ms) < 0) {
        wt::AudioPayload a;
        uint8_t bytes[wt::kAdpcmBytes];
        a.voice_id = voice_id;
        a.frame_no = frame_no++;
        a.adpcm_pred = enc.predictor;
        a.adpcm_index = static_cast<uint8_t>(enc.index);
        a.data_len = wt::adpcm_encode(pcm, wt::kFrameSamples, bytes, enc);
        a.data = bytes;

        uint8_t pkt[wt::kMaxPlainV1];
        size_t len = wt::write_audio(a, pkt, sizeof pkt);
        if (radio::send(wt::MSG_AUDIO, pkt, len)) sent++;
        else rejected++;

        wt::AudioFecPayload fp;
        if (cfg::kUseFEC && fec.push(a, fp)) {
            uint8_t fpkt[wt::kMaxPlainV1];
            size_t flen = wt::write_audio_fec(fp, fpkt, sizeof fpkt);
            if (flen > 0 && radio::send(wt::MSG_AUDIO_FEC, fpkt, flen)) parity++;
        }
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(wt::kFrameMs));
    }

    printf("vtest done: %lu ms, %lu voice frames queued, %lu rejected (TX backlog), %lu parity frames\n",
           (unsigned long)(now_ms() - t_start), (unsigned long)sent, (unsigned long)rejected,
           (unsigned long)parity);
    s_running = false;
    vTaskDelete(nullptr);
}

}  // namespace

bool start(uint32_t seconds) {
    if (seconds == 0) seconds = 30;
    if (seconds > 3600) seconds = 3600;
    s_stop_at_ms = now_ms() + seconds * 1000;
    if (s_running.exchange(true)) return true;  // already running: only the end time moves
    if (xTaskCreatePinnedToCore(gen_task, "vtest", 4096, nullptr, 8, nullptr, 1) != pdPASS) {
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

void on_fec(uint32_t sender, uint16_t frame_a, uint16_t frame_b) {
    portENTER_CRITICAL(&s_mux);
    if (sender == s_rx_sender) s_rx.on_fec(frame_a, frame_b);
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
    printf("vstat from %08lx: expected %lu  received %lu  parity-recovered %lu  lost %lu  dup %lu\n"
           "       delivery %.1f%% raw, %.1f%% after parity  (longest gap %u frames = %u ms)\n",
           (unsigned long)sender, (unsigned long)st.expected(), (unsigned long)st.received(),
           (unsigned long)st.recovered(), (unsigned long)st.lost(), (unsigned long)st.duplicates(),
           st.pdr_raw(), st.pdr_fec(), st.max_gap(),
           static_cast<unsigned>(st.max_gap() * wt::kFrameMs));
}

}  // namespace voice_test
