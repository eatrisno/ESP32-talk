#include "net_ctrl.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "audio.hpp"
#include "board_io.hpp"
#include "config.hpp"
#include "distress.hpp"
#include "flight_rec.hpp"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "led.hpp"
#include "pairing.hpp"
#include "protocol.hpp"
#include "range_test.hpp"
#include "menu.hpp"
#include "range_walk.hpp"
#include "rate_ctrl.hpp"
#include "voice_test.hpp"
#include "voicemail.hpp"

namespace net_ctrl {
namespace {

const char* TAG = "net";

SemaphoreHandle_t s_mtx = nullptr;
constexpr bool s_ptt_mode = true;
bool s_ptt_active = false;
uint32_t s_last_ptt_ended_ms = 0;
bool s_repeater_mode = false;
bool s_debug_audio = false;
bool s_adaptive_rate = cfg::kAdaptiveRateDefault;
wt::AdaptiveRateController s_rate_ctrl;
uint32_t s_prev_tx_ok = 0;
uint32_t s_prev_tx_fail = 0;
uint32_t s_prev_tx_retries = 0;
uint8_t s_primary_ch = cfg::kDefaultChannel;
uint8_t s_backup_ch = cfg::kDefaultBackupChannel;

uint32_t s_ping_token = 0;
uint32_t s_ping_ms = 0;
uint32_t s_last_peer_rx_ms = 0;
uint32_t s_last_peer_seq = 0;
int8_t s_last_peer_rssi = 0;
uint32_t s_last_connect_prompt_ms = 0;
uint32_t s_last_disconnect_prompt_ms = 0;

void chime_peer_joined() {
    audio::tone(587, 25, 250);
    audio::tone(0, 15);
    audio::tone(880, 35, 250);
}

void build_piggyback_beacon(wt::PiggybackBeacon& pb) {
    memset(&pb, 0, sizeof(pb));
    uint8_t flags = 0;
    if (audio::talking() || s_ptt_active) flags |= 0x01;
    if (distress::active()) flags |= 0x02;
    if (voicemail::inbox_has_message()) flags |= 0x04;
    pb.flags = flags;
    pb.primary_ch = s_primary_ch;
    pb.backup_ch = s_backup_ch;
    pb.ack_seq = static_cast<uint16_t>(s_last_peer_seq & 0xFFFF);
    pb.uplink_rssi = s_last_peer_rssi;
    pb.relay_id = 0;
    board_io::copy_node_name(pb.name, sizeof(pb.name));
    pb.voltage_mv = board_io::voltage_mv();
}

void update_adaptive_rate(uint32_t now) {
    int active_direct_peers = 0;
    bool has_relayed_peer = false;
    int8_t worst_rssi = 0;
    uint32_t newest_direct_age = UINT32_MAX;

    radio::peers_lock();
    for (const wt::Peer* p = radio::peers().begin(); p != radio::peers().end(); ++p) {
        if (!p->used || (wt::age_ms(now, p->last_ms) > wt::kPeerTimeoutMs)) continue;
        if (p->hops > 0) {
            has_relayed_peer = true;
            continue;
        }
        active_direct_peers++;
        if (p->last_direct_ms != 0 && wt::age_ms(now, p->last_direct_ms) < newest_direct_age) {
            newest_direct_age = wt::age_ms(now, p->last_direct_ms);
        }
        int8_t eff = p->rssi;
        if (p->uplink_rssi != 0 && p->uplink_rssi < eff) eff = p->uplink_rssi;
        if (worst_rssi == 0 || eff < worst_rssi) worst_rssi = eff;
    }
    radio::peers_unlock();

    radio::Stats rs = radio::stats();
    wt::LinkSample sample;
    sample.now_ms = now;
    sample.active_direct_peers = active_direct_peers;
    sample.has_relayed_peer = has_relayed_peer;
    sample.worst_rssi_dbm = worst_rssi;
    sample.newest_direct_age_ms = newest_direct_age;
    sample.tx_ok_delta = rs.tx - s_prev_tx_ok;
    sample.tx_fail_delta = rs.tx_fail - s_prev_tx_fail;
    sample.tx_retry_delta = rs.tx_retries - s_prev_tx_retries;
    s_prev_tx_ok = rs.tx;
    s_prev_tx_fail = rs.tx_fail;
    s_prev_tx_retries = rs.tx_retries;

    wt::PhyRate cur = static_cast<wt::PhyRate>(radio::rate_mode());
    wt::PhyRate next = s_rate_ctrl.update(cur, sample);
    radio::set_bulk_loss_degraded(s_rate_ctrl.bulk_loss_degraded());

    if (cfg::kTxPowerBackoff) {
        radio::set_tx_power_qdbm(s_rate_ctrl.recommended_tx_power_qdbm(cfg::kTxPowerQdBm, sample));
    }

    if (!s_adaptive_rate) return;
    if (next != cur) {
        radio::set_rate_mode(static_cast<radio::RateMode>(next));
    }
}

void handle_beacon_or_state(const radio::Rx& rx) {
    const uint32_t id = rx.hdr.sender;
    constexpr size_t kLegacyBeaconLen = sizeof(wt::PiggybackBeacon) - sizeof(uint16_t);
    if (rx.len >= kLegacyBeaconLen) {
        wt::PiggybackBeacon pb = {};
        memcpy(&pb, rx.plain, rx.len >= sizeof(wt::PiggybackBeacon) ? sizeof(pb) : kLegacyBeaconLen);
        pb.name[sizeof(pb.name) - 1] = 0;
        radio::peers_lock();
        wt::Peer* p = radio::peers().find(id);
        bool was = p && p->talking;
        bool now_talk = (pb.flags & 0x01) != 0;
        radio::peers().set_name(id, pb.name);
        radio::peers().set_talking(id, now_talk);
        if (p) {
            p->uplink_rssi = pb.uplink_rssi;
            p->voltage_mv = pb.voltage_mv;
            if (rx.relay_id) p->relay_id = rx.relay_id;
            if (pairing::is_paired_peer(id)) p->pinned = true;
        }
        radio::peers_unlock();
        if (now_talk != was && rx.hdr.type != wt::MSG_BEACON) {
            if (now_talk) chime_peer_joined();
            else audio::over_ended(id);  // roger beep after the last words, not over them
            ESP_LOGI(TAG, "%s %s", pb.name, now_talk ? "joined" : "left");
        }
    } else if (rx.len >= 1 + 12) {
        char name[12];
        memcpy(name, rx.plain + 1, sizeof(name));
        name[sizeof(name) - 1] = 0;
        radio::peers_lock();
        wt::Peer* p = radio::peers().find(id);
        bool was = p && p->talking;
        bool now_talk = rx.plain[0] != 0;
        radio::peers().set_name(id, name);
        radio::peers().set_talking(id, now_talk);
        radio::peers_unlock();
        if (now_talk != was && rx.hdr.type != wt::MSG_BEACON) {
            if (now_talk) chime_peer_joined();
            else audio::over_ended(id);  // roger beep after the last words, not over them
            ESP_LOGI(TAG, "%s %s", name, now_talk ? "joined" : "left");
        }
    }
}

// Ping feedback by ear: one high note per answer; a low falling pair if nobody answered.
uint32_t s_ping_verdict_ms = 0;   // when to judge the ping that is out, 0 = none
uint8_t  s_ping_answers = 0;

void handle_pong(const radio::Rx& rx) {
    if (rx.len < 4) return;
    uint32_t tok = 0;
    memcpy(&tok, rx.plain, 4);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool mine = (tok == s_ping_token);
    uint32_t sent_ms = s_ping_ms;
    xSemaphoreGive(s_mtx);
    if (!mine) return;

    char name[12] = "?";
    radio::peers_lock();
    if (const wt::Peer* p = radio::peers().find(rx.hdr.sender)) {
        if (p->name[0]) memcpy(name, p->name, sizeof name);
    }
    radio::peers_unlock();

    char relay_info[32] = "direct";
    if (rx.hops > 0) {
        char rname[12] = "";
        if (rx.relay_id) {
            radio::peers_lock();
            if (const wt::Peer* rp = radio::peers().find(rx.relay_id)) {
                if (rp->name[0]) memcpy(rname, rp->name, sizeof rname);
            }
            radio::peers_unlock();
        }
        if (rname[0]) snprintf(relay_info, sizeof(relay_info), "via %s", rname);
        else snprintf(relay_info, sizeof(relay_info), "via relay 0x%04lx",
                      (unsigned long)(rx.relay_id & 0xFFFF));
    }
    printf("pong %-11s %3lu ms  %-16s  rssi %d (%d%%)\n",
           name, (unsigned long)(board_io::now_ms() - sent_ms), relay_info,
           rx.rssi, wt::rssi_to_percent(rx.rssi));
    flight_rec::event(wt::FEV_PONG, rx.hdr.sender,
                      static_cast<int32_t>((board_io::now_ms() - sent_ms) << 8 | static_cast<uint8_t>(rx.rssi)));
    led::blink(led::Color::Green, 2, 120, 80);
    s_ping_answers++;
    audio::tone(988, 60, 350);   // one high note per node that answered
    audio::tone(0, 60);
}

// --- remote status ------------------------------------------------------------------------
// `rstat` on one node asks all others for their health counters. Each answers after its own
// short delay, so the answers do not collide.
uint32_t s_stat_reply_ms = 0;      // 0 = nothing owed
uint8_t  s_stat_reply_mac[6] = {};

uint16_t units16(size_t bytes) { return bytes / 16 > 65535 ? 65535 : static_cast<uint16_t>(bytes / 16); }
uint16_t sat16(uint32_t v) { return v > 65535 ? 65535 : static_cast<uint16_t>(v); }
uint8_t  sat8(uint32_t v) { return v > 255 ? 255 : static_cast<uint8_t>(v); }

void send_stat() {
    wt::StatPayload sp = {};
    const board_io::BootInfo& bi = board_io::boot_info();
    audio::Stats a = audio::stats();
    radio::Stats r = radio::stats();
    sp.sender = radio::self_id();
    sp.uptime_s = board_io::now_ms() / 1000;
    sp.boots = sat16(bi.boots);
    sp.crashes = sat16(bi.crashes);
    sp.reason = bi.reason;
    sp.last_crash = bi.last_crash;
    sp.heap_free16 = units16(heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    sp.heap_min16 = units16(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    sp.heap_big16 = units16(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    sp.temp_c = static_cast<int8_t>(board_io::temperature_c());
    sp.volt_mv = board_io::voltage_mv();
    sp.rx_drop = sat16(r.rx_drop);
    sp.tx_fail = sat16(r.tx_fail);
    sp.played = a.frames_played;
    sp.lost = a.lost;
    sp.enc_max_ms = sat8(a.enc_max_us / 1000);
    sp.fallbacks = sat8(a.enc_slow_trips);
    sp.flog_records = flight_rec::stored();
    board_io::copy_node_name(sp.name, sizeof(sp.name));
    radio::send_to(wt::MSG_STAT, s_stat_reply_mac, reinterpret_cast<const uint8_t*>(&sp), sizeof(sp));
}

void handle_stat(const radio::Rx& rx) {
    if (rx.len < sizeof(wt::StatPayload)) return;
    wt::StatPayload sp;
    memcpy(&sp, rx.plain, sizeof(sp));
    sp.name[sizeof(sp.name) - 1] = 0;
    printf("rstat %-11s up %lu s, boot #%u after %s, crashes %u%s%s | internal RAM free %u min %u largest %u B | "
           "%d C, %u mV | rx-drop %u tx-fail %u | voice played %lu lost %lu, slowest encode %u ms, fallbacks %u | "
           "flight log %lu records | rssi %d\n",
           sp.name, (unsigned long)sp.uptime_s, sp.boots, board_io::reset_reason_str(sp.reason), sp.crashes,
           sp.crashes ? ", last: " : "", sp.crashes ? board_io::reset_reason_str(sp.last_crash) : "",
           sp.heap_free16 * 16u, sp.heap_min16 * 16u, sp.heap_big16 * 16u, sp.temp_c, sp.volt_mv,
           sp.rx_drop, sp.tx_fail, (unsigned long)sp.played, (unsigned long)sp.lost, sp.enc_max_ms,
           sp.fallbacks, (unsigned long)sp.flog_records, rx.rssi);
}

// --- group-wide config ------------------------------------------------------------------
uint32_t s_cfg_stamp = 0;          // guarded by s_mtx
int s_cfg_burst_left = 0;          // extra sends after a local change (broadcast has no ACK)
uint32_t s_cfg_next_ms = 0;
uint32_t s_cfg_last_sent_ms = 0;

void save_cfg_stamp() { board_io::nvs_save_blob("cfgstamp", &s_cfg_stamp, sizeof(s_cfg_stamp)); }

void send_config() {
    wt::ConfigPayload cp = {};
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    cp.stamp = s_cfg_stamp;
    cp.adaptive = s_adaptive_rate ? 1 : 0;
    xSemaphoreGive(s_mtx);
    cp.sender = radio::self_id();
    cp.rate = static_cast<uint8_t>(radio::rate_mode());
    radio::send(wt::MSG_CONFIG, reinterpret_cast<const uint8_t*>(&cp), sizeof(cp));
}

void handle_config(const radio::Rx& rx) {
    if (rx.len < sizeof(wt::ConfigPayload)) return;
    wt::ConfigPayload cp;
    memcpy(&cp, rx.plain, sizeof(cp));
    if (cp.sender != rx.hdr.sender) return;  // payload must match the authenticated header
    if (pairing::count() > 0 && !pairing::is_paired_peer(cp.sender)) return;
    if (cp.rate > radio::RATE_1M_L) return;

    const bool differs = (cp.adaptive != 0) != s_adaptive_rate ||
                         (!cp.adaptive && cp.rate != static_cast<uint8_t>(radio::rate_mode()));
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool newer = cp.stamp > s_cfg_stamp ||
                 (cp.stamp == s_cfg_stamp && differs && cp.sender > radio::self_id());
    if (newer) {
        s_cfg_stamp = cp.stamp;
        s_adaptive_rate = cp.adaptive != 0;
    }
    xSemaphoreGive(s_mtx);
    if (!newer) return;

    if (!cp.adaptive) {
        radio::set_rate_mode(static_cast<radio::RateMode>(cp.rate));
        board_io::nvs_put_u8("rate_m", cp.rate);
    }
    board_io::nvs_put_u8("adap", cp.adaptive ? 1 : 0);
    save_cfg_stamp();
    ESP_LOGI(TAG, "group config from %08lx: rate %s%s (stamp %lu)",
             (unsigned long)cp.sender,
             radio::rate_mode_str(static_cast<radio::RateMode>(cp.rate)),
             cp.adaptive ? " (adaptive)" : "", (unsigned long)cp.stamp);
    audio::tone(660, 25, 250);
}

}  // namespace

void config_changed() {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_cfg_stamp++;
    s_cfg_burst_left = 2;
    s_cfg_next_ms = board_io::now_ms() + 400;
    xSemaphoreGive(s_mtx);
    save_cfg_stamp();
    send_config();
}

void init(uint8_t primary_ch, uint8_t backup_ch) {
    s_mtx = xSemaphoreCreateMutex();
    size_t stamp_len = sizeof(s_cfg_stamp);
    board_io::nvs_get_blob("cfgstamp", &s_cfg_stamp, &stamp_len);
    if (stamp_len != sizeof(s_cfg_stamp)) s_cfg_stamp = 0;
    s_primary_ch = primary_ch;
    s_backup_ch = backup_ch;
    s_debug_audio = (board_io::nvs_u8("dbg", 0) != 0);
    s_repeater_mode = (board_io::nvs_u8("rep", 0) != 0);
    // Settings schema 2: boards that ran older firmware stored adap=1 (adaptive PHY on by
    // default), which overrides the new LR-250k default. Reset the radio settings once.
    constexpr uint8_t kSettingsSchema = 2;
    if (board_io::nvs_u8("cfgv", 0) < kSettingsSchema) {
        board_io::nvs_put_u8("adap", cfg::kAdaptiveRateDefault ? 1 : 0);
        board_io::nvs_put_u8("rate_m", static_cast<uint8_t>(radio::RATE_LR_250K));
        board_io::nvs_put_u8("cfgv", kSettingsSchema);
        ESP_LOGI(TAG, "settings migrated to schema %u: PHY rate reset to LR 250k", kSettingsSchema);
    }
    s_adaptive_rate = (board_io::nvs_u8("adap", cfg::kAdaptiveRateDefault ? 1 : 0) != 0);
    if (!s_adaptive_rate) {
        uint8_t saved_rate = board_io::nvs_u8("rate_m", static_cast<uint8_t>(radio::RATE_LR_250K));
        if (saved_rate <= static_cast<uint8_t>(radio::RATE_1M_L)) {
            radio::set_rate_mode(static_cast<radio::RateMode>(saved_rate));
        }
    }
    uint8_t saved_plock = board_io::nvs_u8("plock", 0);
    if (saved_plock <= 2) {
        radio::set_payload_lock(static_cast<radio::PayloadLock>(saved_plock));
    }
    radio::set_repeater_mode(s_repeater_mode);
    if (s_repeater_mode) {
        ESP_LOGI(TAG, "Mode: ACTIVE REPEATER (Fast mesh range extender)");
    }
}

bool ptt_mode() { return s_ptt_mode; }
bool ptt_active() { return s_ptt_active; }
void set_ptt_active(bool on) {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_ptt_active = on;
    if (!on) s_last_ptt_ended_ms = board_io::now_ms();
    audio::set_ptt_active(on);
    audio::set_talking(on);
    xSemaphoreGive(s_mtx);
}
bool repeater_mode() { return s_repeater_mode; }
void set_repeater_mode(bool on) {
    s_repeater_mode = on;
    radio::set_repeater_mode(on);
    board_io::nvs_put_u8("rep", on ? 1 : 0);
}
bool debug_audio() { return s_debug_audio; }
void set_debug_audio(bool on) {
    s_debug_audio = on;
    board_io::nvs_put_u8("dbg", on ? 1 : 0);
}
bool adaptive_rate() { return s_adaptive_rate; }
void set_adaptive_rate(bool on) {
    s_adaptive_rate = on;
    board_io::nvs_put_u8("adap", on ? 1 : 0);
}
uint8_t primary_channel() { return s_primary_ch; }
uint8_t backup_channel() { return s_backup_ch; }
void set_backup_channel(uint8_t ch) {
    s_backup_ch = ch;
    board_io::nvs_put_u8("backup_ch", ch);
}

void broadcast_state() {
    wt::PiggybackBeacon pb;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    build_piggyback_beacon(pb);
    xSemaphoreGive(s_mtx);
    radio::send((pb.flags & 0x01) ? wt::MSG_JOIN : wt::MSG_LEAVE,
                reinterpret_cast<const uint8_t*>(&pb), sizeof(pb));
}

bool busy_blip() {
    if (!audio::receiving()) return false;
    audio::tone(330, 45, 350);
    audio::tone(0, 40);
    audio::tone(330, 45, 350);
    return true;
}

void toggle_talk() {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool on = !audio::talking();
    audio::set_talking(on);
    xSemaphoreGive(s_mtx);
    board_io::nvs_put_u8("mic", on ? 1 : 0);
    audio::prompt_clear();
    audio::prompt(on ? wt::PROMPT_MIC_ON : wt::PROMPT_MIC_OFF);
    broadcast_state();
    ESP_LOGI(TAG, "mic %s (saved to NVS)", on ? "OPEN" : "muted");
}

void toggle_ptt() {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_ptt_active = !s_ptt_active;
    bool on = s_ptt_active;
    audio::set_ptt_active(on);
    audio::set_talking(on);
    xSemaphoreGive(s_mtx);
    broadcast_state();
    if (on && busy_blip()) {
        ESP_LOGI(TAG, "PTT: TX ON (somebody else is talking)");
    } else if (on) {
        // Rising double beep = mic OPEN
        audio::tone(880, 25, 350);
        audio::tone(0, 10);
        audio::tone(1175, 35, 350);
        ESP_LOGI(TAG, "PTT: TX ON");
    } else {
        audio::tone(587, 25, 300);
        audio::tone(0, 10);
        audio::tone(880, 35, 300);
        s_last_ptt_ended_ms = board_io::now_ms();
        ESP_LOGI(TAG, "PTT: TX OFF");
    }
}

void send_ping() {
    uint32_t tok = static_cast<uint32_t>(esp_timer_get_time());
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_ping_token = tok;
    s_ping_ms = board_io::now_ms();
    s_ping_answers = 0;
    s_ping_verdict_ms = s_ping_ms + 1500;
    xSemaphoreGive(s_mtx);
    radio::send(wt::MSG_PING, reinterpret_cast<uint8_t*>(&tok), 4);
    audio::tone(650, 30, 400);
    // A ping is also the marker in the flight recorder: "look at what happened here".
    flight_rec::event(wt::FEV_MARKER);
    printf("ping sent\n");
}

void request_remote_stats() {
    uint8_t none = 0;
    radio::send(wt::MSG_STAT_REQ, &none, 1);
    printf("rstat: asked every node in range (answers arrive within ~1.5 s)\n");
}

void volume_step(int delta) {
    int v = audio::volume() + delta;
    bool limit = v < 0 || v > 100;
    v = v < 0 ? 0 : (v > 100 ? 100 : v);
    audio::set_volume(static_cast<uint8_t>(v));
    board_io::nvs_put_u8("vol", static_cast<uint8_t>(v));
    printf("Volume: %d%%\n", v);
    uint16_t freq = limit ? (delta > 0 ? 650 : 350) : (delta > 0 ? 550 : 420);
    audio::tone(freq, 25, 350);
}

void sync_channel_to_mesh(uint8_t primary_ch, uint8_t backup_ch, bool quiet) {
    wt::ChannelSwitchPayload csp;
    csp.sender = radio::self_id();
    csp.target_channel = primary_ch;
    csp.backup_channel = backup_ch;
    csp.seq = esp_random();

    for (int i = 0; i < 5; i++) {
        radio::send(wt::MSG_CHANNEL_SWITCH, reinterpret_cast<const uint8_t*>(&csp), sizeof(csp));
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    radio::set_channel(primary_ch);
    s_primary_ch = primary_ch;
    s_backup_ch = backup_ch;
    board_io::nvs_put_u8("ch", primary_ch);
    board_io::nvs_put_u8("backup_ch", backup_ch);

    for (int i = 0; i < 3; i++) {
        radio::send(wt::MSG_CHANNEL_SWITCH, reinterpret_cast<const uint8_t*>(&csp), sizeof(csp));
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    if (!quiet && s_debug_audio) {
        audio::prompt_clear();
        audio::prompt(wt::PROMPT_CHANGED_TO_CHANNEL);
        audio::prompt(static_cast<wt::PromptId>(wt::PROMPT_NUM_1 + (primary_ch - 1)));
    } else {
        audio::tone(500, 20, 80);
        audio::tone(0, 10);
        audio::tone(750, 20, 100);
    }
    led::flash(led::Color::Green, 200);
}

void notify_connected(bool force_voice) {
    uint32_t now = board_io::now_ms();
    if ((force_voice || s_debug_audio) && (now - s_last_connect_prompt_ms >= 30000)) {
        s_last_connect_prompt_ms = now;
        audio::prompt_clear();
        audio::prompt(wt::PROMPT_CONNECTED);
    } else {  // rising pair: somebody is (back) in range
        audio::tone(523, 70, 300);
        audio::tone(784, 110, 300);
    }
}

void notify_disconnected(bool force_voice, bool alone) {
    uint32_t now = board_io::now_ms();
    if ((force_voice || s_debug_audio) && (now - s_last_disconnect_prompt_ms >= 30000)) {
        s_last_disconnect_prompt_ms = now;
        audio::prompt_clear();
        audio::prompt(wt::PROMPT_DISCONNECTED);
    } else {  // falling pair: somebody dropped out of range; twice = nobody is left
        for (int i = 0; i < (alone ? 2 : 1); i++) {
            audio::tone(784, 70, 300);
            audio::tone(392, 140, 300);
            audio::tone(0, 120);
        }
    }
}

void on_rx(const radio::Rx& rx) {
    s_last_peer_rx_ms = board_io::now_ms();
    s_last_peer_seq = rx.hdr.seq;
    s_last_peer_rssi = rx.rssi;
    const uint32_t id = rx.hdr.sender;

    switch (rx.hdr.type) {
        case wt::MSG_AUDIO: {
            wt::AudioPayload a;
            if (wt::read_audio(rx.plain, rx.len, a)) {
                voice_test::on_audio(id, a.frame_no);
                audio::on_audio(id, a);
            }
            break;
        }
        case wt::MSG_VOICE: {
            wt::VoicePacket p;
            if (wt::read_voice(rx.plain, rx.len, p)) {
                voice_test::on_audio(id, p.frame.frame_no);
                for (int i = 0; i < p.copies; i++) voice_test::on_audio(id, p.copy[i].frame_no);
                audio::on_voice(id, p);
            }
            break;
        }
        case wt::MSG_BEACON:
        case wt::MSG_JOIN:
        case wt::MSG_LEAVE:
            handle_beacon_or_state(rx);
            break;
        case wt::MSG_PING:
            if (rx.len >= 4) radio::send_to(wt::MSG_PONG, rx.mac, rx.plain, 4);
            led::flash(led::Color::Cyan, 150);
            break;
        case wt::MSG_PONG:
            handle_pong(rx);
            break;
        case wt::MSG_RANGE_REQ:
            range_walk::on_rx_req(rx);
            break;
        case wt::MSG_RANGE_RESP:
            range_walk::on_rx_resp(rx);
            break;
        case wt::MSG_DISTRESS:
            distress::on_rx_packet(rx.plain, rx.len, rx.rssi);
            break;
        case wt::MSG_VOICEMAIL:
            voicemail::on_rx_packet(rx.plain, rx.len);
            break;
        case wt::MSG_PAIR_BEACON:
            pairing::on_rx_beacon(rx.plain, rx.len);
            break;
        case wt::MSG_PAIR_ACK:
            pairing::on_rx_ack(rx.plain, rx.len);
            break;
        case wt::MSG_PAIR_SYNC:
            pairing::on_rx_sync(id, rx.plain, rx.len);
            break;
        case wt::MSG_CONFIG:
            handle_config(rx);
            break;
        case wt::MSG_STAT_REQ:
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            memcpy(s_stat_reply_mac, rx.mac, 6);
            s_stat_reply_ms = board_io::now_ms() + 150 + (radio::self_id() % 8) * 150;
            xSemaphoreGive(s_mtx);
            break;
        case wt::MSG_STAT:
            handle_stat(rx);
            break;
        default:
            break;
    }
}

// Peer presence: announce when a node comes online / drops offline.
// Offline after kOfflineAfterMs of silence (beacons every 5 s, so ~3 missed); back online as soon
// as a fresh packet (< kOnlineWithinMs) is heard. Paired-but-never-heard peers stay silent.
static void update_presence(uint32_t now) {
    constexpr uint32_t kOfflineAfterMs = 15000;
    constexpr uint32_t kOnlineWithinMs = 6000;
    struct Pres { uint32_t id; bool online; };
    static Pres s_pres[wt::kMaxPeers];
    static bool s_init = false;
    if (!s_init) { memset(s_pres, 0, sizeof s_pres); s_init = true; }

    enum { EV_NONE, EV_ON, EV_OFF } ev = EV_NONE;
    int online = 0;
    char name[12] = "";
    uint32_t ev_id = 0;

    radio::peers_lock();
    for (const wt::Peer* p = radio::peers().begin(); p != radio::peers().end(); ++p) {
        if (!p->used) continue;
        Pres* slot = nullptr;
        Pres* free_slot = nullptr;
        for (auto& s : s_pres) {
            if (s.id == p->id) { slot = &s; break; }
            if (s.id == 0 && !free_slot) free_slot = &s;
        }
        if (!slot) {
            slot = free_slot;
            if (!slot) continue;
            slot->id = p->id;
            slot->online = false;
        }
        const uint32_t age = wt::age_ms(now, p->last_ms);
        if (!slot->online && age <= kOnlineWithinMs) {
            slot->online = true;
            if (ev == EV_NONE) { ev = EV_ON; ev_id = p->id; memcpy(name, p->name, sizeof name); }
        } else if (slot->online && age > kOfflineAfterMs) {
            slot->online = false;
            if (ev == EV_NONE) { ev = EV_OFF; ev_id = p->id; memcpy(name, p->name, sizeof name); }
        }
    }
    for (const auto& s : s_pres) online += (s.id && s.online) ? 1 : 0;
    radio::peers_unlock();

    if (ev == EV_NONE) return;
    name[sizeof name - 1] = 0;
    char fallback[16];
    if (!name[0]) {
        snprintf(fallback, sizeof fallback, "node-%04lx", (unsigned long)(ev_id & 0xFFFF));
    }
    printf("[Presence] %s %s\n", name[0] ? name : fallback, ev == EV_ON ? "ONLINE" : "OFFLINE");
    flight_rec::event(ev == EV_ON ? wt::FEV_PEER_ONLINE : wt::FEV_PEER_OFFLINE, ev_id);
    if (ev == EV_ON) notify_connected(); else notify_disconnected(false, online == 0);
}

void tick(uint32_t now) {
    static uint32_t last_rate_check = 0;
    if (now - last_rate_check >= 200) {
        last_rate_check = now;
        update_adaptive_rate(now);
    }

    if (s_ping_verdict_ms && static_cast<int32_t>(now - s_ping_verdict_ms) >= 0) {
        s_ping_verdict_ms = 0;
        if (s_ping_answers == 0) {
            audio::tone(392, 120, 350);
            audio::tone(262, 220, 350);
            printf("ping: no answer\n");
        }
    }

    static uint32_t last_presence_check = 0;
    if (now - last_presence_check >= 1000) {
        last_presence_check = now;
        update_presence(now);
    }

    // Mic-open reminder: a short soft tick every 5 s while the mic is live, so you can tell
    // it is on without looking (hands-free walking). Skipped while receiving or in a menu.
    static uint32_t last_mic_reminder = 0;
    if (audio::talking() && !audio::receiving() && !menu::active()) {
        if (now - last_mic_reminder >= 5000) {
            last_mic_reminder = now;
            audio::tone(660, 18, 120);
        }
    } else {
        last_mic_reminder = now;
    }

    // Time-out timer: one node sending without a pause (a stuck button, wind or a noisy room
    // holding the voice gate open) would take a quarter of the air for as long as it lasts.
    // Two beeps warn the talker kTalkWarnMs before the mic closes; any pause of kTalkPauseMs
    // starts the count again, so normal speech never reaches it.
    static uint32_t send_since = 0, send_last = 0;
    static bool send_warned = false;
    if (cfg::kMaxTalkMs > 0 && !distress::active()) {  // an SOS keeps its mic open on purpose
        if (audio::sending()) {
            if (!send_since) send_since = now;
            send_last = now;
            uint32_t sent_ms = now - send_since;
            if (!send_warned && sent_ms + cfg::kTalkWarnMs > cfg::kMaxTalkMs) {
                send_warned = true;
                audio::tone(988, 60, 300);
                audio::tone(0, 60);
                audio::tone(988, 60, 300);
            }
            if (sent_ms > cfg::kMaxTalkMs) {
                ESP_LOGW(TAG, "sending for %lus without a pause, closing the mic",
                         (unsigned long)(cfg::kMaxTalkMs / 1000));
                send_since = 0;
                send_warned = false;
                flight_rec::event(wt::FEV_TALK_TIMEOUT);
                if (ptt_active()) toggle_ptt();
                else if (audio::talking()) toggle_talk();
            }
        } else if (send_since && now - send_last > cfg::kTalkPauseMs) {
            send_since = 0;
            send_warned = false;
        }
    }

    bool active_voice = audio::talking() || audio::sending() || audio::receiving();

    bool stat_due = false;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_stat_reply_ms && static_cast<int32_t>(now - s_stat_reply_ms) >= 0) {
        s_stat_reply_ms = 0;
        stat_due = true;
    }
    xSemaphoreGive(s_mtx);
    if (stat_due) send_stat();

    // Group config: a few quick repeats after a change, then a slow refresh so late joiners
    // and nodes that missed it converge. Never during voice.
    if (!active_voice) {
        bool burst = false;
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        if (s_cfg_burst_left > 0 && now >= s_cfg_next_ms) {
            s_cfg_burst_left--;
            s_cfg_next_ms = now + 1200;
            burst = true;
        }
        bool have_cfg = s_cfg_stamp > 0;
        xSemaphoreGive(s_mtx);
        if (burst || (have_cfg && now - s_cfg_last_sent_ms >= 30000)) {
            s_cfg_last_sent_ms = now;
            send_config();
        }
    }
    uint32_t beacon_interval = cfg::kBeaconMs;
    radio::peers_lock();
    int pc = radio::peers().count();
    radio::peers_unlock();

    if (pc == 0) beacon_interval = 8000;
    else if (pairing::all_paired_healthy(now)) beacon_interval = 10000;
    else if (s_last_peer_rx_ms != 0 && wt::age_ms(now, s_last_peer_rx_ms) < 10000) beacon_interval = 3000;

    // While listening, keep beaconing (at most every 5 s, ~0.1% of the air): a listener that went
    // silent for a long over looked OFFLINE to the talker. While sending, our voice packets
    // already keep us present, so skip the beacon then.
    if (audio::receiving() && beacon_interval < 5000) beacon_interval = 5000;
    static uint32_t last_beacon = 0;
    if (now - last_beacon >= beacon_interval) {
        last_beacon = now;
        if (!audio::sending() || audio::loopback()) {  // loopback: nothing of ours is on air
            wt::PiggybackBeacon pb;
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            build_piggyback_beacon(pb);
            xSemaphoreGive(s_mtx);
            radio::send(wt::MSG_BEACON, reinterpret_cast<const uint8_t*>(&pb), sizeof(pb));
        }
        radio::peers_lock();
        radio::peers().prune(now);
        radio::peers_unlock();
    }

    static bool s_peer_lost_alerted = false;
    if (pairing::count() > 0 && s_last_peer_rx_ms != 0) {
        if (pairing::any_paired_alive(now, 20000)) {
            s_peer_lost_alerted = false;
        } else if (!s_peer_lost_alerted && (wt::age_ms(now, s_last_peer_rx_ms) > 20000)) {
            s_peer_lost_alerted = true;
            if (!active_voice) {
                audio::tone(392, 60, 350);
                audio::tone(0, 30);
                audio::tone(262, 100, 350);
            }
            ESP_LOGW(TAG, "Paired peer lost (>20s silence)");
        }
    }
}

}  // namespace net_ctrl
