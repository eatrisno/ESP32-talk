#include "audio.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>

#include "adpcm.hpp"
#include "config.hpp"
#include "dsp.hpp"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "format.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "jitter.hpp"
#include "radio.hpp"
#include "usb_headset.hpp"
#include "voice_gate.hpp"

namespace audio {
namespace {

struct Talker {
    bool used = false;
    uint32_t sender = 0;
    uint32_t last_ms = 0;
    wt::JitterBuffer jb;
};

SemaphoreHandle_t s_mtx;           // guards talkers, tones, loopback buffer
Talker s_talkers[kMaxTalkers];
wt::ToneQueue s_tones;
wt::PromptQueue s_prompts;
wt::JitterBuffer s_loop;           // loopback path
std::atomic<bool> s_talking{false}, s_ptt_active{false}, s_sending{false}, s_receiving{false}, s_loopback{false};
std::atomic<bool> s_recording_vm{false};
VoicemailRecordCb s_vm_cb = nullptr;
std::atomic<uint8_t> s_volume{cfg::kDefaultVolume};
std::atomic<uint8_t> s_prompt_volume{cfg::kDefaultPromptVolume};
std::atomic<float> s_cached_gain{0.49f};  // precomputed gain for default volume 70
Stats s_stats;

uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

// --- mic -> radio (1 x 40 ms IMA ADPCM frame per packet, <=250 B OTA) ------------------

void mic_task(void*) {
    static uint8_t raw[4096];
    static int16_t mono[1024];
    static int16_t v8[512];
    static int16_t frame[wt::kFrameSamples];
    // FEC encoder state: accumulates pairs of ADPCM frames, emits XOR parity
    static uint8_t fec_buf[wt::kAdpcmBytes];
    static int16_t fec_pred = 0;
    static uint8_t fec_idx = 0;
    static uint16_t fec_frame = 0;
    static bool fec_have = false;
    size_t fill = 0;
    wt::Resampler rs;
    wt::DcBlocker dc;
    wt::Biquad hp;
    wt::Agc agc;
    wt::VoiceGate gate;
    wt::StereoPick pick;
    int16_t peak_acc = 0;
    int peak_blocks = 0;
    wt::AdpcmState enc;
    uint32_t cur_rate = 0;
    uint8_t voice_id = static_cast<uint8_t>(esp_random());
    uint16_t frame_no = 0;
    bool was_sending = false;
    constexpr int kTailFrames = 2;    // silent frames sent after TX ends (80 ms)
    int tail_frames_left = 0;
    bool was_ptt_active = false;
    int ptt_lead_mute_frames = 0;
    for (;;) {
        if (!usb_headset::mic_ready()) {
            cur_rate = 0;
            if (was_sending) {
                was_sending = false;
                s_sending = false;
                voice_id++;
                enc = wt::AdpcmState();
                fec_have = false;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        wt::StreamFormat f = usb_headset::mic_format();
        if (f.rate != cur_rate) {
            rs.init(f.rate, wt::kVoiceRate);
            cur_rate = f.rate;
            fill = 0;
            pick = wt::StereoPick();
            gate = wt::VoiceGate();
            dc = wt::DcBlocker();
            hp.highpass(wt::kVoiceRate, 175.f);  // strip sub-180 Hz wind buffeting & rumble before VoiceGate/AGC
        }
        size_t want = f.frame_bytes() * (f.rate / 100);
        if (want > sizeof raw) want = sizeof raw - sizeof raw % f.frame_bytes();
        size_t got = usb_headset::mic_read(raw, want, 50);
        if (!got) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        s_stats.mic_bytes += got;
        size_t n = wt::pcm_to_mono(raw, got, f, mono, 1024, &pick);
        for (size_t i = 0; i < n; i++) {
            int16_t a = static_cast<int16_t>(std::abs(static_cast<int32_t>(mono[i])));
            if (a > peak_acc) peak_acc = a;
        }
        if (++peak_blocks >= 100) {
            s_stats.mic_peak = peak_acc;
            peak_acc = 0;
            peak_blocks = 0;
        }
        size_t m = rs.process(mono, n, v8, 512);
        bool ptt = s_ptt_active;
        bool active = s_talking || ptt || s_loopback || s_recording_vm;
        if (ptt && !was_ptt_active) {
            ptt_lead_mute_frames = 1;  // Discard first 40ms frame to eliminate mechanical click
        }
        was_ptt_active = ptt;
        for (size_t i = 0; i < m; i++) {
            frame[fill++] = v8[i];
            if (fill < wt::kFrameSamples) continue;
            fill = 0;
            for (auto& s : frame) s = wt::clip16(hp.run(dc.run(s)));
            bool voice = gate.update(frame, wt::kFrameSamples);
            agc.process(frame, wt::kFrameSamples, gate.speech_now());
            bool flushing = false;
            if (!active) {
                if (!was_sending || tail_frames_left <= 0) continue;
                flushing = true;
                tail_frames_left--;
                memset(frame, 0, sizeof frame);
            }
            if (!flushing && ptt && ptt_lead_mute_frames > 0) {
                ptt_lead_mute_frames--;
                continue;
            }
            if (s_recording_vm) {
                wt::AudioPayload a;
                uint8_t bytes[wt::kAdpcmBytes];
                a.voice_id = voice_id;
                a.frame_no = frame_no++;
                a.adpcm_pred = enc.predictor;
                a.adpcm_index = static_cast<uint8_t>(enc.index);
                a.data_len = wt::adpcm_encode(frame, wt::kFrameSamples, bytes, enc);
                a.data = bytes;
                if (s_vm_cb) s_vm_cb(a);
                continue;
            }
            // Always gate silence and low wind (even when PTT/mic is toggled OPEN) unless
            // kContinuousStream is explicitly enabled. Flush 2 silent tail frames when the gate
            // closes so the receiver's jitter buffer settles cleanly to 0 without a 25 Hz buzz.
            bool should_gate = !cfg::kContinuousStream;
            if (!flushing && should_gate && (!voice || s_prompts.busy()) && !s_loopback) {
                if (was_sending && tail_frames_left > 0) {
                    flushing = true;
                    tail_frames_left--;
                    memset(frame, 0, sizeof frame);
                } else {
                    s_stats.frames_gated++;
                    if (was_sending) {
                        was_sending = false;
                        s_sending = false;
                        fec_have = false;
                    }
                    continue;
                }
            }
            was_sending = true;
            s_sending = true;
            if (!flushing) tail_frames_left = kTailFrames;

            wt::AudioPayload a;
            uint8_t bytes[wt::kAdpcmBytes];
            a.voice_id = voice_id;
            a.frame_no = frame_no++;
            a.adpcm_pred = enc.predictor;
            a.adpcm_index = static_cast<uint8_t>(enc.index);
            a.data_len = wt::adpcm_encode(frame, wt::kFrameSamples, bytes, enc);
            a.data = bytes;
            if (s_loopback) {
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                s_loop.put(a);
                xSemaphoreGive(s_mtx);
                continue;
            }
            uint8_t pkt[wt::kMaxPlainV1];
            size_t len = wt::write_audio(a, pkt, sizeof pkt);
            if (radio::send(wt::MSG_AUDIO, pkt, len)) s_stats.frames_sent++;

            // Adaptive XOR FEC: emit parity frames only when a peer link is weak (<-78 dBm) or relayed.
            // FEC is always on: while walking, peer RSSI is only refreshed by sparse beacons, so
            // gating FEC on "weak peer" reacted too late and single lost frames became noise.
            if (cfg::kUseFEC) {
                if (fec_have) {
                    uint8_t fec_parity[wt::kAdpcmBytes];
                    for (size_t fi = 0; fi < a.data_len && fi < wt::kAdpcmBytes; fi++)
                        fec_parity[fi] = fec_buf[fi] ^ bytes[fi];
                    wt::AudioFecPayload fp;
                    fp.voice_id = voice_id;
                    fp.frame_a = fec_frame;
                    fp.frame_b = a.frame_no;
                    fp.pred_a = fec_pred;
                    fp.index_a = fec_idx;
                    fp.pred_b = a.adpcm_pred;
                    fp.index_b = static_cast<uint8_t>(a.adpcm_index);
                    fp.parity = fec_parity;
                    fp.parity_len = a.data_len;
                    uint8_t fpkt[wt::kMaxPlainV1];
                    size_t flen = wt::write_audio_fec(fp, fpkt, sizeof fpkt);
                    if (flen > 0) radio::send(wt::MSG_AUDIO_FEC, fpkt, flen);
                    fec_have = false;
                } else {
                    memcpy(fec_buf, bytes, a.data_len > wt::kAdpcmBytes ? wt::kAdpcmBytes : a.data_len);
                    fec_pred = a.adpcm_pred;
                    fec_idx = static_cast<uint8_t>(a.adpcm_index);
                    fec_frame = a.frame_no;
                    fec_have = true;
                }
            } else {
                fec_have = false;
            }
        }
        if (!active && was_sending && tail_frames_left <= 0) {
            was_sending = false;
            s_sending = false;
            tail_frames_left = 0;
            voice_id++;
            enc = wt::AdpcmState();
            fec_have = false;
        }
        s_stats.agc_gain = agc.gain();
        s_stats.noise_floor = gate.noise_floor();
        if (m > 0 && fill == 0) {
            vTaskDelay(1);
        }
    }
}

// --- radio -> speaker ------------------------------------------------------------------

void spk_task(void*) {
    static float bus[wt::kFrameSamples];
    static int16_t mix[wt::kFrameSamples], one[wt::kFrameSamples];
    static int16_t up[wt::kFrameSamples * 13];
    static uint8_t raw[wt::kFrameSamples * 13 * 8];
    wt::Resampler rs;
    uint32_t cur_rate = 0;
    for (;;) {
        if (!usb_headset::spk_ready()) {
            cur_rate = 0;
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        wt::StreamFormat f = usb_headset::spk_format();
        if (f.rate != cur_rate) {
            rs.init(wt::kVoiceRate, f.rate);
            cur_rate = f.rate;
        }
        for (auto& b : bus) b = 0.f;
        bool any = false;
        int talkers = 0;
        uint32_t now = now_ms();
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        for (auto& t : s_talkers) {
            if (!t.used) continue;
            if (t.jb.pop(one)) {
                wt::mix_into(bus, one, wt::kFrameSamples);
                any = true;
                talkers++;
            } else if (!t.jb.active() && now - t.last_ms > 2000) {
                s_stats.lost += t.jb.lost();
                s_stats.late += t.jb.late();
                t.jb.reset();
                t.used = false;
            }
        }
        if (s_loopback && s_loop.pop(one)) {
            wt::mix_into(bus, one, wt::kFrameSamples);
            any = true;
        }
        float g = s_cached_gain.load(std::memory_order_relaxed);
        for (size_t i = 0; i < wt::kFrameSamples; i++) mix[i] = wt::clip16(wt::soft_limit(bus[i] * g));
        if (any) s_stats.frames_played++;
        float tone_vol = (g > 0.001f) ? (0.15f + 0.45f * g) : 0.f;
        float pvol = s_prompt_volume.load(std::memory_order_relaxed) / 100.f;
        float prompt_vol = (g > 0.001f) ? (pvol * (0.25f + 0.75f * g)) : 0.f;
        s_tones.render(mix, wt::kFrameSamples, tone_vol);
        s_prompts.render(mix, wt::kFrameSamples, prompt_vol);
        xSemaphoreGive(s_mtx);
        s_receiving = talkers > 0;
        s_stats.talkers = talkers;
        size_t n = rs.process(mix, wt::kFrameSamples, up, sizeof up / 2);
        size_t bytes = wt::mono_to_pcm(up, n, f, raw, sizeof raw);
        // Feed USB speaker in 4 x ~10 ms frame-aligned slices instead of one 40 ms burst
        // to eliminate 25 Hz (40 ms) isochronous FIFO micro-starvation ("helicopter" flutter).
        int64_t t0 = esp_timer_get_time();
        size_t fb = f.frame_bytes() ? f.frame_bytes() : 2;
        size_t total_frames = bytes / fb;
        size_t sent_bytes = 0;
        bool write_ok = true;
        for (int slice = 0; slice < 4 && sent_bytes < bytes; slice++) {
            size_t slice_frames = (slice == 3) ? (total_frames - (sent_bytes / fb)) : (total_frames / 4);
            size_t chunk = slice_frames * fb;
            if (chunk == 0) continue;
            if (!usb_headset::spk_write(raw + sent_bytes, chunk, 30)) {
                write_ok = false;
                break;
            }
            sent_bytes += chunk;
        }
        if (!write_ok) {
            s_stats.spk_underrun++;
            vTaskDelay(pdMS_TO_TICKS(10));
        } else if (esp_timer_get_time() - t0 < 2000) {
            vTaskDelay(1);
        }
    }
}

}  // namespace

void start() {
    s_mtx = xSemaphoreCreateMutex();
    // Core 1: zero-heat IMA ADPCM audio only (8 KB stacks, no Opus pseudostack needed).
    xTaskCreatePinnedToCore(mic_task, "mic", 8192, nullptr, 8, nullptr, 1);
    xTaskCreatePinnedToCore(spk_task, "spk", 8192, nullptr, 9, nullptr, 1);
}

void set_talking(bool on) { s_talking.store(on, std::memory_order_relaxed); }
bool talking() { return s_talking.load(std::memory_order_relaxed); }
void set_ptt_active(bool on) { s_ptt_active.store(on, std::memory_order_relaxed); }
bool ptt_active() { return s_ptt_active.load(std::memory_order_relaxed); }
bool sending() { return s_sending.load(std::memory_order_relaxed); }
bool receiving() { return s_receiving.load(std::memory_order_relaxed); }

void set_loopback(bool on) {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_loop.reset();
    s_loopback.store(on, std::memory_order_relaxed);
    xSemaphoreGive(s_mtx);
}
bool loopback() { return s_loopback.load(std::memory_order_relaxed); }

void set_volume(uint8_t p) {
    p = p > 100 ? 100 : p;
    s_volume.store(p, std::memory_order_relaxed);
    s_cached_gain.store(wt::volume_gain(p), std::memory_order_relaxed);
}
uint8_t volume() { return s_volume.load(std::memory_order_relaxed); }

void set_prompt_volume(uint8_t p) {
    p = p > 100 ? 100 : p;
    s_prompt_volume.store(p, std::memory_order_relaxed);
}
uint8_t prompt_volume() { return s_prompt_volume.load(std::memory_order_relaxed); }

void set_recording_vm(bool on) { s_recording_vm.store(on, std::memory_order_relaxed); }
bool recording_vm() { return s_recording_vm.load(std::memory_order_relaxed); }
void set_voicemail_cb(VoicemailRecordCb cb) { s_vm_cb = cb; }

void tone(uint16_t freq, uint16_t ms, uint16_t amp) {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_tones.push(freq, ms, amp);
    xSemaphoreGive(s_mtx);
}

void prompt(wt::PromptId id) {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_prompts.push(id);
    xSemaphoreGive(s_mtx);
}

void prompt_clear() {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_prompts.clear();
    xSemaphoreGive(s_mtx);
}

bool prompt_busy() {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool b = s_prompts.busy();
    xSemaphoreGive(s_mtx);
    return b;
}

namespace {
Talker* find_or_alloc_talker(uint32_t sender) {
    Talker* t = nullptr;
    for (auto& x : s_talkers)
        if (x.used && x.sender == sender) return &x;
    for (auto& x : s_talkers)
        if (!x.used) { t = &x; break; }
    if (t) {
        t->used = true;
        t->sender = sender;
        t->jb.reset();
    }
    return t;
}
}  // namespace

void on_audio(uint32_t sender, const wt::AudioPayload& a) {
    uint32_t now = now_ms();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (Talker* t = find_or_alloc_talker(sender)) {
        t->last_ms = now;
        t->jb.put(a);
    }
    xSemaphoreGive(s_mtx);
}

void on_fec(uint32_t sender, const wt::AudioFecPayload& f) {
    if (!f.parity || f.parity_len != wt::kAdpcmBytes) return;
    uint32_t now = now_ms();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    Talker* t = nullptr;
    for (auto& x : s_talkers)
        if (x.used && x.sender == sender) { t = &x; break; }
    if (!t) {
        xSemaphoreGive(s_mtx);
        return;
    }
    bool have_a = t->jb.has_frame(f.frame_a);
    bool have_b = t->jb.has_frame(f.frame_b);
    if (have_a != have_b) {
        const uint16_t src_frame = have_a ? f.frame_a : f.frame_b;
        const uint16_t dst_frame = have_a ? f.frame_b : f.frame_a;
        const int16_t  dst_pred  = have_a ? f.pred_b  : f.pred_a;
        const uint8_t  dst_index = have_a ? f.index_b : f.index_a;
        const uint8_t* src_data  = t->jb.frame_data(src_frame);
        if (src_data) {
            uint8_t recovered[wt::kAdpcmBytes];
            for (size_t i = 0; i < wt::kAdpcmBytes; i++)
                recovered[i] = src_data[i] ^ f.parity[i];
            wt::AudioPayload rec;
            rec.voice_id = f.voice_id;
            rec.frame_no = dst_frame;
            rec.adpcm_pred = dst_pred;
            rec.adpcm_index = dst_index;
            rec.data = recovered;
            rec.data_len = wt::kAdpcmBytes;
            t->jb.put(rec);
            t->last_ms = now;
            s_stats.fec_recovered++;
        }
    }
    xSemaphoreGive(s_mtx);
}

void clear_talker(uint32_t sender) {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (auto& x : s_talkers) {
        if (x.used && x.sender == sender) {
            x.jb.reset();
            x.used = false;
        }
    }
    xSemaphoreGive(s_mtx);
}

Stats stats() { return s_stats; }

}  // namespace audio
