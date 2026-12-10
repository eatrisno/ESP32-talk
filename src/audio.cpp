#include "audio.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>

#include "adpcm.hpp"
#include "config.hpp"
#include "dsp.hpp"
#include "esp_heap_caps.h"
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
#include "voice_codec.hpp"
#include "voice_gate.hpp"
#include "voice_link.hpp"

namespace audio {

// Puts one frame's packet(s) on air: the frame, with the copy of the frame 120 ms older.
bool send_voice(wt::VoiceSender& tx, const wt::VoiceFrame& f) {
    wt::VoicePkt pkts[2];
    int n = tx.on_frame(f, pkts);
    bool frame_ok = false;
    for (int i = 0; i < n; i++) {
        bool ok = radio::send(pkts[i].type, pkts[i].data, pkts[i].len);
        if (!pkts[i].redundant) frame_ok = ok;
    }
    return frame_ok;
}

// End of an over: send the resend copies still owed, then forget them.
void end_over(wt::VoiceSender& tx) {
    wt::VoicePkt p;
    while (tx.flush(p)) radio::send(p.type, p.data, p.len);
    tx.reset();
}

namespace {

struct Talker {
    bool used = false;
    uint32_t sender = 0;
    uint32_t last_ms = 0;
    bool roger = false;  // talker released PTT: beep once its buffered voice has played out
    wt::JitterBuffer jb;
};

// Decoders, owned by the speaker task (index kMaxTalkers = loopback). They run outside s_mtx, so
// the radio task never waits for a decode.
struct Stream {
    voice_codec::Decoder opus;
    wt::FrameDecoder dec;
    uint32_t gen = ~0u;  // JitterBuffer::stream_gen() this decoder state belongs to
};
constexpr int kLoopStream = kMaxTalkers;
Stream s_streams[kMaxTalkers + 1];

SemaphoreHandle_t s_mtx;           // guards talkers, tones, loopback buffer
Talker s_talkers[kMaxTalkers];
wt::ToneQueue s_tones;
// Over-ended beep (falling two-tone). Caller holds s_mtx.
void push_roger_locked() {
    s_tones.push(880, 25, 250);
    s_tones.push(0, 15);
    s_tones.push(587, 35, 250);
}
wt::PromptQueue s_prompts;
wt::JitterBuffer s_loop;           // loopback path
std::atomic<bool> s_talking{false}, s_ptt_active{false}, s_sending{false}, s_receiving{false}, s_loopback{false};
std::atomic<bool> s_recording_vm{false};
VoicemailRecordCb s_vm_cb = nullptr;
std::atomic<uint8_t> s_volume{cfg::kDefaultVolume};
std::atomic<uint8_t> s_prompt_volume{cfg::kDefaultPromptVolume};
std::atomic<float> s_cached_gain{0.49f};  // precomputed gain for default volume 70
Stats s_stats;
uint32_t s_holds_done = 0;  // holds of talker streams already closed (spk task only)

// Last-message replay ring (8 kHz mono, PSRAM). Written and read by the speaker task only;
// other tasks ask through the two flags.
constexpr size_t kReplaySamples = static_cast<size_t>(kReplaySeconds) * wt::kVoiceRate;
int16_t* s_replay = nullptr;
size_t s_replay_head = 0, s_replay_fill = 0;
std::atomic<bool> s_replay_req{false}, s_replay_stop{false}, s_replaying{false};

// Per-talker delivery since the last rx_snapshot(). Guarded by s_mtx.
RxStat s_rx[kMaxTalkers] = {};

void rx_count_locked(uint32_t sender, uint16_t played, uint16_t concealed, uint8_t gap) {
    RxStat* slot = nullptr;
    for (auto& r : s_rx)
        if (r.sender == sender) { slot = &r; break; }
    if (!slot)
        for (auto& r : s_rx)
            if (r.sender == 0 || (r.played == 0 && r.concealed == 0)) { slot = &r; break; }
    if (!slot) return;
    if (slot->sender != sender) *slot = RxStat{sender, 0, 0, 0};
    slot->played += played;
    slot->concealed += concealed;
    if (gap > slot->gap) slot->gap = gap;
}

uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }


// --- mic -> radio (1 packet per 40 ms: Opus frame + copy of the frame 120 ms older) -----

voice_codec::Encoder s_enc;  // mic task only

void mic_task(void*) {
    s_stats.opus_tx = s_enc.init(cfg::kVoiceOpus);
    static uint8_t raw[4096];
    static int16_t mono[1024];
    static int16_t v8[512];
    static int16_t frame[wt::kFrameSamples];
    static wt::VoiceSender tx;
    size_t fill = 0;
    wt::Resampler rs;
    wt::DcBlocker dc;
    wt::Biquad hp;
    wt::Agc agc;
    wt::VoiceGate gate;
    wt::StereoPick pick;
    int16_t peak_acc = 0;
    int peak_blocks = 0;
    wt::AdpcmState enc;  // voicemail recording (stored as ADPCM)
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
                s_enc.reset();
                end_over(tx);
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
                        end_over(tx);
                    }
                    continue;
                }
            }
            was_sending = true;
            s_sending = true;
            if (!flushing) tail_frames_left = kTailFrames;

            wt::VoiceFrame vf = s_enc.encode(frame, voice_id, frame_no++);
            s_stats.enc_max_us = s_enc.max_us();
            s_stats.enc_slow_trips = s_enc.slow_trips();
            s_stats.opus_tx = s_enc.opus();
            if (s_loopback) {  // hear yourself through the real codec
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                s_loop.put(vf);
                xSemaphoreGive(s_mtx);
                continue;
            }
            // Redundancy is always on: while walking, peer RSSI is only refreshed by sparse
            // beacons, so switching it on for "weak peers" only reacted too late.
            if (send_voice(tx, vf)) s_stats.frames_sent++;
        }
        if (!active && was_sending && tail_frames_left <= 0) {
            was_sending = false;
            s_sending = false;
            tail_frames_left = 0;
            voice_id++;
            enc = wt::AdpcmState();
            s_enc.reset();
            end_over(tx);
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
    static wt::CodedFrame coded[kMaxTalkers + 1];
    wt::JitterBuffer::Next what[kMaxTalkers + 1];
    uint32_t gen[kMaxTalkers + 1];
    uint32_t snd[kMaxTalkers] = {};       // who is in each talker slot
    uint8_t gap_run[kMaxTalkers] = {};    // concealed frames in a row, per slot
    size_t replay_pos = 0, replay_left = 0;
    uint32_t last_rec_ms = 0;
    wt::Resampler rs;
    uint32_t cur_rate = 0;
    // Warm-up: Opus allocates this task's working memory on first use; do it now, not mid-over.
    if (s_streams[0].opus.ready()) {
        s_streams[0].opus.decode(nullptr, 0, one, wt::kFrameSamples);
        s_streams[0].opus.reset();
    }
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
        // 1) Under the lock: only take the coded frames due now (cheap; the radio task waits on it).
        uint32_t delay = 0, live_holds = 0;
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        for (int i = 0; i < kMaxTalkers; i++) {
            Talker& t = s_talkers[i];
            what[i] = wt::JitterBuffer::Next::Idle;
            if (!t.used) continue;
            what[i] = t.jb.next(coded[i]);
            gen[i] = t.jb.stream_gen();
            snd[i] = t.sender;
            // Buffered after this pop, plus the frame being played now.
            uint32_t d = static_cast<uint32_t>(t.jb.depth() + 1) * wt::kFrameMs;
            if (t.jb.active() && d > delay) delay = d;
            live_holds += t.jb.holds();
            if (t.roger && !t.jb.active()) {
                t.roger = false;
                push_roger_locked();
            }
            if (what[i] == wt::JitterBuffer::Next::Idle && !t.jb.active() && now - t.last_ms > 2000) {
                s_stats.lost += t.jb.lost();
                s_stats.late += t.jb.late();
                s_holds_done += t.jb.holds();
                t.jb.reset();
                t.used = false;
            }
        }
        what[kLoopStream] = s_loopback ? s_loop.next(coded[kLoopStream]) : wt::JitterBuffer::Next::Idle;
        gen[kLoopStream] = s_loop.stream_gen();
        xSemaphoreGive(s_mtx);
        s_stats.delay_ms = delay;
        s_stats.holds = s_holds_done + live_holds;
        // 2) Outside it: decode (Opus ~2 ms per talker) and mix.
        for (int i = 0; i <= kMaxTalkers; i++) {
            if (what[i] == wt::JitterBuffer::Next::Idle) continue;
            Stream& st = s_streams[i];
            if (st.gen != gen[i]) {  // a new stream in this slot: start from clean decoder state
                st.dec.reset();
                st.gen = gen[i];
                if (i != kLoopStream) gap_run[i] = 0;
            }
            bool got = what[i] == wt::JitterBuffer::Next::Frame;
            if (got) st.dec.decode(coded[i], one);
            else st.dec.conceal(one);
            wt::mix_into(bus, one, wt::kFrameSamples);
            any = true;
            if (i != kLoopStream) {
                talkers++;
                gap_run[i] = got ? 0 : static_cast<uint8_t>(gap_run[i] < 255 ? gap_run[i] + 1 : 255);
                xSemaphoreTake(s_mtx, portMAX_DELAY);
                rx_count_locked(snd[i], got ? 1 : 0, got ? 0 : 1, gap_run[i]);
                xSemaphoreGive(s_mtx);
            }
        }
        // Last-message replay: keep what is received; play it again on request.
        if (s_replay) {
            if (s_replay_stop.exchange(false)) replay_left = 0;
            if (s_replay_req.exchange(false) && s_replay_fill > 0) {
                replay_pos = (s_replay_head + kReplaySamples - s_replay_fill) % kReplaySamples;
                replay_left = s_replay_fill;
            }
            if (talkers > 0) {
                replay_left = 0;  // live voice wins
                if (s_replay_fill > 0 && now - last_rec_ms > 1000) {  // a new over: short pause first
                    for (size_t i = 0; i < wt::kVoiceRate / 5; i++) {
                        s_replay[s_replay_head] = 0;
                        s_replay_head = (s_replay_head + 1) % kReplaySamples;
                    }
                    s_replay_fill += wt::kVoiceRate / 5;
                }
                last_rec_ms = now;
                for (size_t i = 0; i < wt::kFrameSamples; i++) {
                    s_replay[s_replay_head] = wt::clip16(wt::soft_limit(bus[i]));
                    s_replay_head = (s_replay_head + 1) % kReplaySamples;
                }
                s_replay_fill += wt::kFrameSamples;
                if (s_replay_fill > kReplaySamples) s_replay_fill = kReplaySamples;
            } else if (replay_left > 0) {
                size_t n = replay_left < wt::kFrameSamples ? replay_left : wt::kFrameSamples;
                for (size_t i = 0; i < n; i++) {
                    bus[i] += s_replay[replay_pos];
                    replay_pos = (replay_pos + 1) % kReplaySamples;
                }
                replay_left -= n;
            }
            s_replaying.store(replay_left > 0, std::memory_order_relaxed);
        }
        float g = s_cached_gain.load(std::memory_order_relaxed);
        for (size_t i = 0; i < wt::kFrameSamples; i++) mix[i] = wt::clip16(wt::soft_limit(bus[i] * g));
        if (any) s_stats.frames_played++;
        float tone_vol = (g > 0.001f) ? (0.15f + 0.45f * g) : 0.f;
        float pvol = s_prompt_volume.load(std::memory_order_relaxed) / 100.f;
        float prompt_vol = (g > 0.001f) ? (pvol * (0.25f + 0.75f * g)) : 0.f;
        xSemaphoreTake(s_mtx, portMAX_DELAY);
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
    // All decoders are created now, once (PSRAM); nothing is allocated while talking.
    if (cfg::kVoiceOpus) {
        int ok = 0;
        for (auto& st : s_streams) {
            if (st.opus.init()) {
                st.dec.set_opus(&st.opus);
                ok++;
            }
        }
        s_stats.opus_rx = ok == kMaxTalkers + 1;
        ESP_LOGI("audio", "Opus decoders: %d of %d ready", ok, kMaxTalkers + 1);
    }
    s_replay = static_cast<int16_t*>(heap_caps_malloc(kReplaySamples * sizeof(int16_t), MALLOC_CAP_SPIRAM));
    if (!s_replay) ESP_LOGW("audio", "no PSRAM for the replay buffer: last-message replay is off");
    // Core 1: audio. Opus uses ~4 KB of task stack (its scratch memory is in PSRAM).
    xTaskCreatePinnedToCore(mic_task, "mic", 10240, nullptr, 8, nullptr, 1);  // ~2.4 KB spare at 8 KB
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

void on_voice(uint32_t sender, const wt::VoicePacket& p) {
    uint32_t now = now_ms();
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (Talker* t = find_or_alloc_talker(sender)) {
        t->last_ms = now;
        t->jb.put(p.frame);
        for (int i = 0; i < p.copies; i++) t->jb.put(p.copy[i], true);  // fills frames lost on air
    }
    xSemaphoreGive(s_mtx);
}

void over_ended(uint32_t sender) {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool deferred = false;
    for (auto& x : s_talkers) {
        if (x.used && x.sender == sender && x.jb.active()) {
            x.roger = true;  // the speaker task beeps when this voice has played out
            deferred = true;
        }
    }
    if (!deferred) push_roger_locked();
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

bool replay_last() {
    if (!s_replay || s_replay_fill == 0) return false;
    s_replay_stop.store(false, std::memory_order_relaxed);
    s_replay_req.store(true, std::memory_order_relaxed);
    return true;
}
void replay_stop() { s_replay_stop.store(true, std::memory_order_relaxed); }
bool replaying() { return s_replaying.load(std::memory_order_relaxed) || s_replay_req.load(std::memory_order_relaxed); }

int rx_snapshot(RxStat* out, int max) {
    int n = 0;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (auto& r : s_rx) {
        if (r.sender == 0 || (r.played == 0 && r.concealed == 0)) continue;
        if (n < max) out[n++] = r;
        r.played = r.concealed = 0;
        r.gap = 0;
    }
    xSemaphoreGive(s_mtx);
    return n;
}

Stats stats() { return s_stats; }

}  // namespace audio
