#include "audio.hpp"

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
#include "opus.h"
#include <atomic>

namespace audio {
namespace {

const char* TAG = "audio";

static SemaphoreHandle_t s_opus_mtx = nullptr;

bool opus_decode_cb(void* ctx, const uint8_t* data, size_t len, int16_t* out, size_t samples) {
    OpusDecoder* dec = static_cast<OpusDecoder*>(ctx);
    if (!dec) return false;
    if (s_opus_mtx) xSemaphoreTake(s_opus_mtx, portMAX_DELAY);
    int got = opus_decode(dec, data, static_cast<opus_int32>(len), out, static_cast<int>(samples), 0);
    if (s_opus_mtx) xSemaphoreGive(s_opus_mtx);
    return got == static_cast<int>(samples);
}

struct Talker {
    bool used = false;
    uint32_t sender = 0;
    uint32_t last_ms = 0;
    OpusDecoder* opus_dec = nullptr;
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
std::atomic<uint8_t> s_volume{70};
std::atomic<uint8_t> s_codec_mode{CODEC_ADPCM};
std::atomic<uint16_t> s_opus_bps{kOpusDefaultBps};
std::atomic<uint8_t> s_opus_cx{0};
std::atomic<float> s_cached_gain{0.49f};  // precomputed gain for default volume 70
Stats s_stats;

uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

// --- mic -> radio ----------------------------------------------------------------------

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
    bool was_ptt_active = false;      // task-local: resets on task restart (B4)
    int ptt_lead_mute_frames = 0;     // task-local: resets on task restart (B4)
    for (;;) {
        if (!usb_headset::mic_ready()) {
            cur_rate = 0;
            if (was_sending) {  // headset gone mid-sentence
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
        if (f.rate != cur_rate) {  // new headset (or first one): fresh state for its stream
            rs.init(f.rate, wt::kVoiceRate);
            cur_rate = f.rate;
            fill = 0;
            pick = wt::StereoPick();
            gate = wt::VoiceGate();
            dc = wt::DcBlocker();
            hp.highpass(wt::kVoiceRate, 110.f);  // strip wind/engine rumble without cutting speech fundamentals
        }
        // About 10 ms per read, whole frames only.
        size_t want = f.frame_bytes() * (f.rate / 100);
        if (want > sizeof raw) want = sizeof raw - sizeof raw % f.frame_bytes();
        size_t got = usb_headset::mic_read(raw, want, 50);
        if (!got) {
            vTaskDelay(pdMS_TO_TICKS(5));  // read can fail at once (stream stopping): never spin
            continue;
        }
        s_stats.mic_bytes += got;
        size_t n = wt::pcm_to_mono(raw, got, f, mono, 1024, &pick);
        for (size_t i = 0; i < n; i++) {
            // Use int32_t abs to avoid UB: negating INT16_MIN as int16_t overflows. (B3)
            int16_t a = static_cast<int16_t>(std::abs(static_cast<int32_t>(mono[i])));
            if (a > peak_acc) peak_acc = a;
        }
        if (++peak_blocks >= 100) {  // ~1 s
            s_stats.mic_peak = peak_acc;
            peak_acc = 0;
            peak_blocks = 0;
        }
        size_t m = rs.process(mono, n, v8, 512);
        bool ptt = s_ptt_active;
        bool active = s_talking || ptt || s_loopback || s_recording_vm;
        // Task-local (not static): resets correctly if the task were ever restarted. (B4)
        if (ptt && !was_ptt_active) {
            ptt_lead_mute_frames = 1;  // Discard first 1 frame (~40ms) to eliminate mechanical button click sound without extra lag
        }
        was_ptt_active = ptt;
        for (size_t i = 0; i < m; i++) {
            frame[fill++] = v8[i];
            if (fill < wt::kFrameSamples) continue;
            fill = 0;
            for (auto& s : frame) s = wt::clip16(hp.run(dc.run(s)));
            // Gate first, on the frame before gain, so a gain change never opens or closes it.
            bool voice = gate.update(frame, wt::kFrameSamples);  // learns the noise floor even when muted
            agc.process(frame, wt::kFrameSamples, gate.speech_now());
            bool flushing = false;
            if (!active) {
                // TX just ended: instead of cutting the stream mid-signal (the receiver would
                // then conceal by replaying the last 40 ms of speech, heard as a buzz at the
                // end of every over), send a few silent frames so the decoder settles to zero.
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
            // In PTT mode, stream continuously while PTT is active so syllables are never clipped;
            // in VOX mode, gate silence to save airtime and battery.
            bool should_gate = !cfg::kContinuousStream && !ptt;
            if (!flushing && should_gate && (!voice || s_prompts.busy()) && !s_loopback) {
                s_stats.frames_gated++;
                if (was_sending) {
                    was_sending = false;
                    s_sending = false;
                    // Keep voice_id and enc intact across brief VOX pauses so the receiver's
                    // jitter buffer doesn't wipe and re-prebuffer 80 ms on every word.
                    fec_have = false;
                }
                continue;
            }
            was_sending = true;
            s_sending = true;
            if (!flushing) tail_frames_left = kTailFrames;
            uint8_t mode = s_codec_mode.load(std::memory_order_relaxed);
            if (mode == CODEC_OPUS && !s_loopback) {
                static OpusEncoder* s_opus_enc = nullptr;
                if (!s_opus_enc) {
                    int err = OPUS_OK;
                    s_opus_enc = opus_encoder_create(wt::kVoiceRate, 1, OPUS_APPLICATION_VOIP, &err);
                    if (s_opus_enc && err == OPUS_OK) {
                        opus_encoder_ctl(s_opus_enc, OPUS_SET_BITRATE(9600));
                        opus_encoder_ctl(s_opus_enc, OPUS_SET_COMPLEXITY(0));
                        opus_encoder_ctl(s_opus_enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
                    } else {
                        if (s_opus_enc) { opus_encoder_destroy(s_opus_enc); s_opus_enc = nullptr; }
                    }
                }
                if (s_opus_enc) {
                    uint8_t obuf[wt::kAdpcmBytes];
                    static uint16_t applied_bps = kOpusDefaultBps;
                    static uint8_t applied_cx = 0;
                    if (s_opus_mtx) xSemaphoreTake(s_opus_mtx, portMAX_DELAY);
                    uint16_t want_bps = s_opus_bps.load(std::memory_order_relaxed);
                    uint8_t want_cx = s_opus_cx.load(std::memory_order_relaxed);
                    if (want_bps != applied_bps) { opus_encoder_ctl(s_opus_enc, OPUS_SET_BITRATE(want_bps)); applied_bps = want_bps; }
                    if (want_cx != applied_cx) { opus_encoder_ctl(s_opus_enc, OPUS_SET_COMPLEXITY(want_cx)); applied_cx = want_cx; }
                    int olen = opus_encode(s_opus_enc, frame, wt::kFrameSamples, obuf, sizeof(obuf));
                    if (s_opus_mtx) xSemaphoreGive(s_opus_mtx);
                    if (olen > 0) {
                        s_stats.opus_last_bytes = static_cast<uint16_t>(olen);
                        s_stats.opus_avg_bytes += (static_cast<float>(olen) - s_stats.opus_avg_bytes) * 0.05f;
                    }
                    if (olen > 0 && olen <= static_cast<int>(wt::kAdpcmBytes)) {
                        wt::OpusPayload op;
                        op.voice_id = voice_id;
                        op.frame_no = frame_no++;
                        op.data = obuf;
                        op.data_len = static_cast<size_t>(olen);
                        uint8_t pkt[wt::kMaxPlain];
                        size_t len = wt::write_opus(op, pkt, sizeof(pkt));
                        if (len > 0 && radio::send(wt::MSG_AUDIO_OPUS, pkt, len)) s_stats.frames_sent++;
                        fec_have = false;
                        continue;
                    }
                }
            }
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
            uint8_t pkt[wt::kMaxPlain];
            size_t len = wt::write_audio(a, pkt, sizeof pkt);
            if (radio::send(wt::MSG_AUDIO, pkt, len)) s_stats.frames_sent++;
            // Adaptive XOR FEC: only emit parity frames when a peer link is weak (<-78 dBm) or relayed;
            // when all peers are strong & direct, skip parity to save 33% airtime and battery.
            if (cfg::kUseFEC && radio::has_weak_or_remote_peer()) {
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
                    uint8_t fpkt[wt::kMaxPlain];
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
            // Yield 1 ms after a full 40 ms frame so IDLE1 on Core 1 resets the Task Watchdog.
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
                // Keep t.opus_dec allocated to avoid internal SRAM fragmentation; just reset its state.
                if (t.opus_dec) {
                    if (s_opus_mtx) xSemaphoreTake(s_opus_mtx, portMAX_DELAY);
                    opus_decoder_ctl(t.opus_dec, OPUS_RESET_STATE);
                    if (s_opus_mtx) xSemaphoreGive(s_opus_mtx);
                }
                t.used = false;  // not `t = Talker()`: that builds an 11 KB temporary on this stack
            }
        }
        if (s_loopback && s_loop.pop(one)) {
            wt::mix_into(bus, one, wt::kFrameSamples);
            any = true;
        }
        // Sum in float, then volume, then one soft limiter: several loud talkers compress
        // smoothly instead of clipping.
        float g = s_cached_gain.load(std::memory_order_relaxed);
        for (size_t i = 0; i < wt::kFrameSamples; i++) mix[i] = wt::clip16(wt::soft_limit(bus[i] * g));
        if (any) s_stats.frames_played++;
        float tone_vol = 0.3f + 0.7f * g;  // scales with volume, but stays softly audible
        s_tones.render(mix, wt::kFrameSamples, tone_vol);
        s_prompts.render(mix, wt::kFrameSamples, tone_vol);
        xSemaphoreGive(s_mtx);
        s_receiving = talkers > 0;
        s_stats.talkers = talkers;
        // Always feed the speaker (silence when idle): keeps the USB stream clock steady
        // and avoids the pop some headsets make when the stream restarts.
        size_t n = rs.process(mix, wt::kFrameSamples, up, sizeof up / 2);
        size_t bytes = wt::mono_to_pcm(up, n, f, raw, sizeof raw);
        // Blocks until the 100 ms speaker buffer has room, so the USB frame clock (1 kHz SOF
        // from the ESP32) paces playback and latency stays bounded. ponytail: no feedback
        // endpoint support in the driver, so an asynchronous headset whose DAC clock differs
        // from USB timing will slip a sample now and then (a faint click every few minutes).
        int64_t t0 = esp_timer_get_time();
        if (!usb_headset::spk_write(raw, bytes, 80)) {
            s_stats.spk_underrun++;
            vTaskDelay(pdMS_TO_TICKS(10));
        } else if (esp_timer_get_time() - t0 < 2000) {
            // Buffer wasn't full so spk_write didn't block: yield 1 ms to keep IDLE1 fed.
            vTaskDelay(1);
        }
    }
}

}  // namespace

void start() {
    s_mtx = xSemaphoreCreateMutex();
    s_opus_mtx = xSemaphoreCreateMutex();
    // Core 1: audio only. Radio and USB host run on core 0.
    // Opus encode/decode requires ~20+ KB stack headroom even with pseudostack.
    xTaskCreatePinnedToCore(mic_task, "mic", 32768, nullptr, 8, nullptr, 1);
    xTaskCreatePinnedToCore(spk_task, "spk", 24576, nullptr, 9, nullptr, 1);
}

void set_codec_mode(uint8_t mode) {
    s_codec_mode.store(mode == CODEC_OPUS ? CODEC_OPUS : CODEC_ADPCM, std::memory_order_relaxed);
}
uint8_t codec_mode() { return s_codec_mode.load(std::memory_order_relaxed); }
void set_opus_params(uint16_t bps, uint8_t complexity) {
    if (bps < kOpusMinBps) bps = kOpusMinBps;
    if (bps > kOpusMaxBps) bps = kOpusMaxBps;
    if (complexity > 10) complexity = 10;
    s_opus_bps.store(bps, std::memory_order_relaxed);
    s_opus_cx.store(complexity, std::memory_order_relaxed);
}
uint16_t opus_bps() { return s_opus_bps.load(std::memory_order_relaxed); }
uint8_t opus_complexity() { return s_opus_cx.load(std::memory_order_relaxed); }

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
    // ponytail: a 5th simultaneous talker is dropped. Add priority by RSSI if groups grow.
    xSemaphoreGive(s_mtx);
}

void on_opus_audio(uint32_t sender, const wt::OpusPayload& a) {
    uint32_t now = now_ms();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (Talker* t = find_or_alloc_talker(sender)) {
        if (!t->opus_dec) {
            int err = OPUS_OK;
            t->opus_dec = opus_decoder_create(wt::kVoiceRate, 1, &err);
            if (t->opus_dec && err == OPUS_OK) {
                t->jb.set_opus_decoder(opus_decode_cb, t->opus_dec);
            } else if (t->opus_dec) {
                opus_decoder_destroy(t->opus_dec);
                t->opus_dec = nullptr;
            }
        }
        t->last_ms = now;
        t->jb.put_opus(a);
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
        return;  // no active talker for this sender; FEC is useless without data frames
    }
    // Check if either frame of the pair is missing from the jitter buffer.
    // If one is present and the other is missing, reconstruct via XOR.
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
    // If both present: no recovery needed. If both missing: can't recover (need at least one).
    xSemaphoreGive(s_mtx);
}

void clear_talker(uint32_t sender) {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (auto& x : s_talkers) {
        if (x.used && x.sender == sender) {
            x.jb.reset();
            if (x.opus_dec) {
                if (s_opus_mtx) xSemaphoreTake(s_opus_mtx, portMAX_DELAY);
                opus_decoder_ctl(x.opus_dec, OPUS_RESET_STATE);
                if (s_opus_mtx) xSemaphoreGive(s_opus_mtx);
            }
            x.used = false;
        }
    }
    xSemaphoreGive(s_mtx);
}

Stats stats() { return s_stats; }

}  // namespace audio
