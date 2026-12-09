#include "voicemail.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "audio.hpp"
#include "board_io.hpp"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led.hpp"
#include "protocol.hpp"
#include "radio.hpp"
#include "range_test.hpp"

namespace voicemail {
namespace {

const char* TAG = "vm";

struct VmFrame {
    int16_t adpcm_pred;
    int8_t adpcm_index;
    uint8_t data_len;
    uint8_t data[wt::kAdpcmBytes];
};

struct VmStorage {
    uint32_t vm_id = 0;
    uint16_t total_frames = 0;
    char name[12] = {};
    VmFrame frames[250];  // up to 10 seconds (250 * 40ms)
};

VmStorage* s_storage = nullptr;
bool s_outbox_pending = false;
VmStorage* s_inbox[kMaxInboxMsgs] = {};
uint8_t s_inbox_count = 0;
uint8_t s_inbox_idx = 0;
uint32_t s_last_received_vm_id = 0;
TaskHandle_t s_playback_task = nullptr;
volatile bool s_stop_requested = false;
volatile bool s_recording = false;
volatile bool s_auto_send_pending = false;
volatile bool s_sending = false;
bool s_inbox_has_message = false;
constexpr uint32_t kVmLocalSender = 0xFFFFFFFE;

void chime_prompt() {
    audio::prompt_clear();
    audio::prompt(wt::PROMPT_VM_RECORDING);
}

void chime_send() {
    audio::prompt_clear();
    audio::prompt(wt::PROMPT_VM_SENT);
}

void chime_received() {
    audio::prompt_clear();
    audio::prompt(wt::PROMPT_VM_INCOMING);
}

void on_captured_frame(const wt::AudioPayload& a) {
    if (!s_recording || !s_storage) return;
    if (s_storage->total_frames >= 250) {
        s_recording = false;
        audio::set_recording_vm(false);
        s_auto_send_pending = true;
        audio::tone(700, 70, 400);
        printf("[Voice Mail] Max 10s recording reached. Auto-sending...\n");
        return;
    }
    VmFrame& f = s_storage->frames[s_storage->total_frames++];
    f.adpcm_pred = a.adpcm_pred;
    f.adpcm_index = static_cast<int8_t>(a.adpcm_index);
    f.data_len = a.data_len > wt::kAdpcmBytes ? wt::kAdpcmBytes : a.data_len;
    memcpy(f.data, a.data, f.data_len);
}

void vm_send_worker(void*) {
    if (!s_storage || s_storage->total_frames == 0) {
        s_sending = false;
        vTaskDelete(nullptr);
        return;
    }
    static uint8_t s_v2_pkt[wt::kMaxPlainV2];
    static wt::VoicemailBatchItem s_items[wt::kMaxVmBatchFrames];

    uint16_t total = s_storage->total_frames;
    printf("[Voice Mail] Broadcasting %u frames (%.1fs, max bulk %u B) to mesh...\n",
           total, total * 0.04f, static_cast<unsigned>(radio::max_bulk_plain_bytes()));

    uint16_t i = 0;
    while (i < total) {
        size_t max_plain = radio::max_bulk_plain_bytes();
        constexpr size_t kMinV2BatchPlain = sizeof(wt::VoicemailBatchHeader) + 2 * sizeof(wt::VoicemailBatchItem);
        if ((total - i) >= 2 && max_plain >= kMinV2BatchPlain) {
            size_t fit = (max_plain - sizeof(wt::VoicemailBatchHeader)) / sizeof(wt::VoicemailBatchItem);
            if (fit > wt::kMaxVmBatchFrames) fit = wt::kMaxVmBatchFrames;
            uint8_t count = static_cast<uint8_t>((total - i) > fit ? fit : (total - i));

            wt::VoicemailBatchHeader vbh = {};
            vbh.magic = wt::kVmBatchMagic;
            vbh.batch_count = count;
            vbh.vm_id = s_storage->vm_id;
            vbh.start_frame = i;
            vbh.total_frames = total;
            memcpy(vbh.name, s_storage->name, sizeof(vbh.name));

            for (uint8_t k = 0; k < count; k++) {
                const VmFrame& sf = s_storage->frames[i + k];
                s_items[k] = {};
                s_items[k].adpcm_pred = sf.adpcm_pred;
                s_items[k].adpcm_index = sf.adpcm_index;
                s_items[k].data_len = sf.data_len > wt::kAdpcmBytes ? wt::kAdpcmBytes : sf.data_len;
                memcpy(s_items[k].data, sf.data, s_items[k].data_len);
            }

            size_t pkt_len = wt::write_voicemail_batch(vbh, s_items, count, s_v2_pkt, sizeof(s_v2_pkt));
            if (pkt_len > 0 && radio::send(wt::MSG_VOICEMAIL, s_v2_pkt, pkt_len)) {
                i = static_cast<uint16_t>(i + count);
                vTaskDelay(pdMS_TO_TICKS(25));
                continue;
            }
        }

        wt::VoicemailPayload vp = {};
        vp.vm_id = s_storage->vm_id;
        vp.frame_index = i;
        vp.total_frames = total;
        memcpy(vp.name, s_storage->name, sizeof(vp.name));
        vp.adpcm_pred = s_storage->frames[i].adpcm_pred;
        vp.adpcm_index = s_storage->frames[i].adpcm_index;
        vp.data_len = s_storage->frames[i].data_len;
        memcpy(vp.data, s_storage->frames[i].data, vp.data_len);

        radio::send(wt::MSG_VOICEMAIL, reinterpret_cast<const uint8_t*>(&vp), sizeof(vp));
        i++;
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    printf("[Voice Mail] Transmission complete.\n");
    free(s_storage);
    s_storage = nullptr;
    s_outbox_pending = false;
    s_sending = false;
    vTaskDelete(nullptr);
}

void vm_playback_worker(void* arg) {
    uint8_t idx = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(arg));
    while (audio::prompt_busy() && !s_stop_requested) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (s_stop_requested || idx >= s_inbox_count || !s_inbox[idx] ||
        s_inbox[idx]->total_frames == 0) {
        s_playback_task = nullptr;
        vTaskDelete(nullptr);
        return;
    }
    VmStorage* vm = s_inbox[idx];
    uint8_t voice_id = static_cast<uint8_t>(vm->vm_id & 0xFF);
    uint16_t total = vm->total_frames;
    printf("[Voice Note %u/%u] Playing from %-11s (%u frames, %.1fs)...\n",
           idx + 1, s_inbox_count, vm->name[0] ? vm->name : "?", total, total * 0.04f);
    led::flash(led::Color::Cyan, 120);

    for (uint16_t i = 0; i < total; i++) {
        if (s_stop_requested || idx >= s_inbox_count || s_inbox[idx] != vm) break;
        const VmFrame& f = vm->frames[i];
        wt::AudioPayload a;
        a.voice_id = voice_id;
        a.frame_no = i;
        a.adpcm_pred = f.adpcm_pred;
        a.adpcm_index = static_cast<uint8_t>(f.adpcm_index);
        a.data_len = f.data_len;
        a.data = f.data;
        audio::on_audio(kVmLocalSender, a);
        vTaskDelay(pdMS_TO_TICKS(40));
    }
    printf("[Voice Note %u/%u] Playback finished.\n", idx + 1, s_inbox_count);
    s_playback_task = nullptr;
    vTaskDelete(nullptr);
}

}  // namespace

void start_recording() {
    if (s_recording || s_sending) {
        audio::tone(250, 50, 350);
        return;
    }
    if (!s_storage) {
        s_storage = static_cast<VmStorage*>(malloc(sizeof(VmStorage)));
        if (!s_storage) {
            ESP_LOGE(TAG, "Not enough RAM for voice mail recording");
            audio::tone(250, 80, 400);
            return;
        }
    }
    s_outbox_pending = false;
    s_auto_send_pending = false;
    s_storage->vm_id = esp_random();
    s_storage->total_frames = 0;
    board_io::copy_node_name(s_storage->name, sizeof(s_storage->name));

    s_recording = true;
    audio::set_voicemail_cb(on_captured_frame);
    audio::set_recording_vm(true);

    chime_prompt();
    led::flash(led::Color::Amber, 200);
    printf("\n*** [VOICE MAIL RECORDING] Speak your message now (max 10s). Click button 1x when done to SEND. ***\n\n");
}

void flush_to_mesh() {
    if (s_sending || !s_storage || s_storage->total_frames == 0) return;
    s_sending = true;
    s_outbox_pending = false;
    if (xTaskCreate(vm_send_worker, "vm_send", 6144, nullptr, 4, nullptr) != pdPASS) {
        s_sending = false;
    }
}

void send() {
    if (s_recording) {
        s_recording = false;
        audio::set_recording_vm(false);
    }
    if (!s_storage || s_storage->total_frames == 0) {
        printf("[Voice Mail] No audio recorded.\n");
        if (s_storage) {
            free(s_storage);
            s_storage = nullptr;
        }
        return;
    }

    uint32_t now = board_io::now_ms();
    int active_peers = 0;
    radio::peers_lock();
    for (const wt::Peer* p = radio::peers().begin(); p != radio::peers().end(); ++p) {
        if (p->used && (wt::age_ms(now, p->last_ms) <= 15000)) active_peers++;
    }
    radio::peers_unlock();

    if (active_peers > 0) {
        chime_send();
        flush_to_mesh();
        led::flash(led::Color::Cyan, 150);
    } else {
        s_outbox_pending = true;
        audio::prompt_clear();
        audio::prompt(wt::PROMPT_VM_OUTBOX);
        printf("[Voice Mail] Out of range (0 peers). Saved to outbox (%u frames, %.1fs). Will auto-send when a node is detected!\n",
               s_storage->total_frames, s_storage->total_frames * 0.04f);
    }
}

void stop_playback() {
    if (s_playback_task) {
        s_stop_requested = true;
        for (int w = 0; w < 10 && s_playback_task != nullptr; w++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        s_playback_task = nullptr;
    }
    audio::clear_talker(kVmLocalSender);
    s_stop_requested = false;
}

void play_inbox(uint8_t idx, bool clear_prompts) {
    if (idx >= s_inbox_count || !s_inbox[idx] || s_inbox[idx]->total_frames == 0) return;
    stop_playback();
    if (clear_prompts) audio::prompt_clear();
    audio::prompt(static_cast<wt::PromptId>(wt::PROMPT_NUM_1 + idx));
    xTaskCreate(vm_playback_worker, "vm_play", 4096,
                reinterpret_cast<void*>(static_cast<uintptr_t>(idx)), 4, &s_playback_task);
}

void delete_inbox(uint8_t idx) {
    if (idx >= s_inbox_count) return;
    stop_playback();
    if (s_inbox[idx]) {
        free(s_inbox[idx]);
        s_inbox[idx] = nullptr;
    }
    for (uint8_t i = idx; i + 1 < s_inbox_count; i++) {
        s_inbox[i] = s_inbox[i + 1];
    }
    s_inbox[s_inbox_count - 1] = nullptr;
    s_inbox_count--;
    s_inbox_has_message = (s_inbox_count > 0);
    if (s_inbox_idx >= s_inbox_count && s_inbox_count > 0) {
        s_inbox_idx = s_inbox_count - 1;
    }
    audio::tone(500, 35, 300);
    audio::tone(0, 15);
    audio::tone(350, 45, 300);
    printf("[Voice Note] Deleted message #%u. Remaining: %u\n", idx + 1, s_inbox_count);
}

void clear_all_inbox() {
    stop_playback();
    for (uint8_t i = 0; i < kMaxInboxMsgs; i++) {
        if (s_inbox[i]) {
            free(s_inbox[i]);
            s_inbox[i] = nullptr;
        }
    }
    s_inbox_count = 0;
    s_inbox_idx = 0;
    s_inbox_has_message = false;
    audio::tone(500, 35, 300);
    audio::tone(0, 15);
    audio::tone(350, 45, 300);
    printf("[Voice Note] All inbox messages deleted.\n");
}

void dismiss_inbox() {
    delete_inbox(s_inbox_idx < s_inbox_count ? s_inbox_idx : 0);
}

void store_vm_frame(uint32_t vm_id, uint16_t total_frames, const char* raw_name,
                    uint16_t frame_index, int16_t adpcm_pred, int8_t adpcm_index,
                    uint8_t data_len, const uint8_t* data) {
    char name[12] = {};
    memcpy(name, raw_name, sizeof(name) - 1);

    VmStorage* target = nullptr;
    for (uint8_t i = 0; i < s_inbox_count; i++) {
        if (s_inbox[i] && s_inbox[i]->vm_id == vm_id) {
            target = s_inbox[i];
            break;
        }
    }

    if (!target && vm_id != s_last_received_vm_id) {
        s_last_received_vm_id = vm_id;
        if (s_inbox_count < kMaxInboxMsgs) {
            target = static_cast<VmStorage*>(malloc(sizeof(VmStorage)));
            if (target) s_inbox[s_inbox_count++] = target;
        }
        if (!target && s_inbox_count > 0) {
            stop_playback();
            target = s_inbox[0];
            for (uint8_t i = 0; i + 1 < s_inbox_count; i++) {
                s_inbox[i] = s_inbox[i + 1];
            }
            s_inbox[s_inbox_count - 1] = target;
        }
        if (target) {
            target->vm_id = vm_id;
            target->total_frames = 0;
            memcpy(target->name, name, sizeof(target->name));
            s_inbox_has_message = true;
            chime_received();
            led::flash(led::Color::Cyan, 200);
            printf("\n*** [VOICE NOTE %u/%u RECEIVED] from %-11s (%u frames, %.1fs) ***\n",
                   s_inbox_count, kMaxInboxMsgs, name[0] ? name : "?",
                   total_frames, total_frames * 0.04f);
            printf(">>> Open Menu -> Voice note -> Inbox to listen <<<\n\n");
        }
    }

    if (target && frame_index < 250) {
        VmFrame& f = target->frames[frame_index];
        f.adpcm_pred = adpcm_pred;
        f.adpcm_index = adpcm_index;
        f.data_len = data_len > wt::kAdpcmBytes ? wt::kAdpcmBytes : data_len;
        memcpy(f.data, data, f.data_len);
        if (frame_index + 1 > target->total_frames) {
            target->total_frames = frame_index + 1;
        }
    }
}

void on_rx_packet(const uint8_t* plain, size_t len) {
    wt::VoicemailBatchHeader vbh;
    const wt::VoicemailBatchItem* items = nullptr;
    if (wt::read_voicemail_batch(plain, len, vbh, items)) {
        for (uint8_t k = 0; k < vbh.batch_count; k++) {
            store_vm_frame(vbh.vm_id, vbh.total_frames, vbh.name,
                           static_cast<uint16_t>(vbh.start_frame + k),
                           items[k].adpcm_pred, items[k].adpcm_index,
                           items[k].data_len, items[k].data);
        }
        return;
    }

    if (len < sizeof(wt::VoicemailPayload)) return;
    wt::VoicemailPayload vp;
    memcpy(&vp, plain, sizeof(vp));
    store_vm_frame(vp.vm_id, vp.total_frames, vp.name, vp.frame_index,
                   vp.adpcm_pred, vp.adpcm_index, vp.data_len, vp.data);
}

void tick(uint32_t now) {
    if (s_auto_send_pending) {
        s_auto_send_pending = false;
        send();
    }
    if (s_outbox_pending && !s_sending && s_storage && s_storage->total_frames > 0) {
        bool has_peer = false;
        radio::peers_lock();
        for (const wt::Peer* p = radio::peers().begin(); p != radio::peers().end(); ++p) {
            if (p->used && (wt::age_ms(now, p->last_ms) <= 15000)) {
                has_peer = true;
                break;
            }
        }
        radio::peers_unlock();
        if (has_peer) {
            printf("\n[Voice Mail] Peer detected! Automatically sending outbox voice mail...\n");
            flush_to_mesh();
            audio::prompt_clear();
            audio::prompt(wt::PROMPT_VM_SENT);
        }
    }
}

void radar_check() {
    uint32_t now = board_io::now_ms();
    struct PeerInfo {
        char name[12];
        int8_t rssi;
        uint8_t hops;
        uint32_t age_s;
    };
    PeerInfo active[wt::kMaxPeers];
    int count = 0;
    int best_rssi = -128;
    bool has_direct = false;

    radio::peers_lock();
    for (const wt::Peer* p = radio::peers().begin(); p != radio::peers().end(); ++p) {
        if (!p->used) continue;
        uint32_t age = wt::age_ms(now, p->last_ms) / 1000;
        if (age > 15) continue;
        PeerInfo& pi = active[count++];
        memcpy(pi.name, p->name, sizeof pi.name);
        pi.rssi = p->rssi;
        pi.hops = p->hops;
        pi.age_s = age;
        if (p->hops == 0) {
            has_direct = true;
            if (p->rssi > best_rssi) best_rssi = p->rssi;
        }
    }
    radio::peers_unlock();

    printf("\n[Radar] %d peer(s) connected:\n", count);
    for (int i = 0; i < count; i++) {
        const char* dist = "far";
        if (active[i].hops == 0) {
            if (active[i].rssi >= -70) dist = "close / strong";
            else if (active[i].rssi >= -88) dist = "medium / mid-range";
            else dist = "far / weak";
        } else {
            dist = "relayed via mesh";
        }
        printf("  - %-11s %s  RSSI %4d dBm (%3d%%)  (%s)\n",
               active[i].name[0] ? active[i].name : "?",
               active[i].hops ? "mesh relay" : "direct    ", active[i].rssi,
               wt::rssi_to_percent(active[i].rssi), dist);
    }
    if (count == 0) printf("  No peers in range.\n");
    if (s_outbox_pending && s_storage && s_storage->total_frames > 0) {
        printf("  [OUTBOX QUEUED] 1 Voice Note (%.1fs) pending delivery once in range.\n",
               s_storage->total_frames * 0.04f);
    }
    printf("\n");

    audio::prompt_clear();
    if (count == 0) {
        audio::prompt(wt::PROMPT_RADAR_NONE);
    } else if (count == 1) {
        if (has_direct && best_rssi >= -70) audio::prompt(wt::PROMPT_RADAR_1_NEAR);
        else if (has_direct && best_rssi >= -88) audio::prompt(wt::PROMPT_RADAR_1_MID);
        else audio::prompt(wt::PROMPT_RADAR_1_FAR);
    } else if (count == 2) {
        if (has_direct && best_rssi >= -70) audio::prompt(wt::PROMPT_RADAR_2_NEAR);
        else if (has_direct && best_rssi >= -88) audio::prompt(wt::PROMPT_RADAR_2_MID);
        else audio::prompt(wt::PROMPT_RADAR_2_FAR);
    } else {
        if (has_direct && best_rssi >= -70) audio::prompt(wt::PROMPT_RADAR_MANY_NEAR);
        else if (has_direct && best_rssi >= -88) audio::prompt(wt::PROMPT_RADAR_MANY_MID);
        else audio::prompt(wt::PROMPT_RADAR_MANY_FAR);
    }
}

bool recording() { return s_recording; }
bool sending() { return s_sending; }
bool outbox_pending() { return s_outbox_pending; }
uint32_t outbox_frames() { return s_storage ? s_storage->total_frames : 0; }
bool inbox_has_message() { return s_inbox_has_message; }
uint8_t inbox_count() { return s_inbox_count; }
bool playback_active() { return s_playback_task != nullptr; }
uint8_t inbox_idx() { return s_inbox_idx; }
void set_inbox_idx(uint8_t idx) { s_inbox_idx = idx; }

}  // namespace voicemail
