#include "range_walk.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

#include "audio.hpp"
#include "board_io.hpp"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led.hpp"
#include "mesh.hpp"
#include "net_ctrl.hpp"
#include "protocol.hpp"
#include "range_test.hpp"

namespace range_walk {
namespace {

const char* TAG = "range";

enum WalkZone : uint8_t {
    WALK_ZONE_UNKNOWN = 0,
    WALK_ZONE_NEAR,
    WALK_ZONE_MID,
    WALK_ZONE_FAR,
    WALK_ZONE_OUT
};

struct PeerRssiFilter {
    uint32_t id = 0;
    float smoothed_rssi = 0.f;
    bool inited = false;
};

uint32_t s_token = 0;
wt::RangeStats s_stats;
volatile bool s_range_active = false;
volatile bool s_walk_mode = false;
volatile bool s_walk_pending = false;
uint32_t s_walk_probe_sent_ms = 0;
uint16_t s_walk_seq = 0;
WalkZone s_walk_zone = WALK_ZONE_UNKNOWN;
uint8_t s_walk_miss_count = 0;
uint32_t s_walk_last_spoken_ms = 0;
PeerRssiFilter s_rssi_filters[wt::kMaxPeers];

float smooth_peer_rssi(uint32_t id, float raw_rssi) {
    int f_idx = -1;
    for (int i = 0; i < wt::kMaxPeers; i++) {
        if (s_rssi_filters[i].inited && s_rssi_filters[i].id == id) {
            f_idx = i;
            break;
        }
    }
    if (f_idx == -1) {
        for (int i = 0; i < wt::kMaxPeers; i++) {
            if (!s_rssi_filters[i].inited) {
                s_rssi_filters[i].id = id;
                s_rssi_filters[i].smoothed_rssi = raw_rssi;
                s_rssi_filters[i].inited = true;
                return raw_rssi;
            }
        }
        return raw_rssi;
    }
    s_rssi_filters[f_idx].smoothed_rssi = 0.65f * s_rssi_filters[f_idx].smoothed_rssi + 0.35f * raw_rssi;
    return s_rssi_filters[f_idx].smoothed_rssi;
}

bool find_first_peer_mac(uint8_t out_mac[6]) {
    bool found = false;
    radio::peers_lock();
    for (const wt::Peer* p = radio::peers().begin(); p != radio::peers().end(); ++p) {
        if (!p->used) continue;
        for (int j = 0; j < 6; j++) {
            if (p->mac[j] != 0) {
                memcpy(out_mac, p->mac, 6);
                found = true;
                break;
            }
        }
        if (found) break;
    }
    radio::peers_unlock();
    return found;
}

}  // namespace

void init(bool walk_enabled) {
    s_walk_mode = walk_enabled;
    if (s_walk_mode) {
        s_token = esp_random();
        s_walk_seq = 0;
        ESP_LOGI(TAG, "Restored Walk Mode: ACTIVE");
    }
}

bool walk_mode() { return s_walk_mode; }
bool range_active() { return s_range_active; }

void toggle_walk_mode() {
    s_walk_mode = !s_walk_mode;
    board_io::nvs_put_u8("walk", s_walk_mode ? 1 : 0);
    if (s_walk_mode) {
        s_token = esp_random();
        s_walk_seq = 0;
        s_walk_zone = WALK_ZONE_UNKNOWN;
        s_walk_miss_count = 0;
        s_walk_last_spoken_ms = 0;
        printf("\nWALK RANGE MODE: ON (emitting 1 probe/sec with acoustic pitch)\n");
        printf("Put on headset and walk away. Tone pitch indicates signal strength!\n\n");
    } else {
        printf("\nWALK RANGE MODE: OFF\n\n");
    }
}

void run_range_test(int count) {
    if (s_range_active) {
        printf("Range test already active.\n");
        return;
    }
    s_range_active = true;
    s_token = esp_random();
    s_stats.reset(count);

    printf("\n===========================================================\n");
    printf("  STARTING RANGE TEST (%d probes @ %s Ch %u)\n", count,
           radio::rate_mode_str(radio::rate_mode()), radio::channel());
    printf("===========================================================\n");

    uint8_t target_mac[6] = {};
    bool has_target = find_first_peer_mac(target_mac);

    for (int i = 0; i < count; i++) {
        wt::RangeReq req;
        req.token = s_token;
        req.seq = i + 1;
        req.total = count;
        uint16_t rx_before = s_stats.received;
        if (has_target) {
            radio::send_to(wt::MSG_RANGE_REQ, target_mac,
                           reinterpret_cast<const uint8_t*>(&req), sizeof(req));
        } else {
            radio::send(wt::MSG_RANGE_REQ, reinterpret_cast<const uint8_t*>(&req), sizeof(req));
        }
        vTaskDelay(pdMS_TO_TICKS(200));
        if (s_stats.received == rx_before) {
            audio::tone(250, 30, 350);
            printf("  probe #%-2u: [DROPPED / NO REPLY]\n", i + 1);
        }
    }

    printf("================== RANGE TEST SUMMARY ===================\n");
    printf("  Probes Sent:     %u\n", s_stats.sent);
    printf("  Probes Received: %u\n", s_stats.received);
    printf("  Packet Loss:     %.1f%%\n", s_stats.loss_percent());
    if (s_stats.received > 0) {
        printf("  Signal Strength: %d%% (Downlink) | %d%% (Uplink)\n",
               s_stats.downlink_percent(), s_stats.uplink_percent());
        printf("  Downlink RSSI:   Avg %.1f dBm (%d%%) (Min %d, Max %d)\n",
               s_stats.avg_downlink_rssi(), s_stats.downlink_percent(),
               s_stats.min_rssi, s_stats.max_rssi);
        printf("  Uplink RSSI:     Avg %.1f dBm (%d%%)\n",
               s_stats.avg_uplink_rssi(), s_stats.uplink_percent());
        printf("  Link Margin:     +%.1f dB above -108 dBm sensitivity floor\n",
               s_stats.margin_db(-108.0f));
        const char* quality = "EXCELLENT";
        if (s_stats.loss_percent() > 20.0f || s_stats.avg_downlink_rssi() < -95.0f)
            quality = "MARGINAL (Near limit)";
        else if (s_stats.loss_percent() > 5.0f || s_stats.avg_downlink_rssi() < -85.0f)
            quality = "GOOD";
        printf("  Link Quality:    %s\n", quality);
    } else {
        printf("  Result:          NO LINK (Nodes out of range or not on same channel)\n");
    }
    printf("=========================================================\n\n");
    s_range_active = false;
}

void on_rx_req(const radio::Rx& rx) {
    if (rx.len < sizeof(wt::RangeReq)) return;
    wt::RangeReq req;
    memcpy(&req, rx.plain, sizeof(req));
    wt::RangeResp resp = {};
    resp.token = req.token;
    resp.seq = req.seq;
    resp.req_rssi = rx.rssi;
    board_io::copy_node_name(resp.name, sizeof(resp.name));
    radio::send_to(wt::MSG_RANGE_RESP, rx.mac,
                   reinterpret_cast<const uint8_t*>(&resp), sizeof(resp));
    led::flash(led::Color::Cyan, 40);
}

void on_rx_resp(const radio::Rx& rx) {
    if (rx.len < sizeof(wt::RangeResp)) return;
    wt::RangeResp resp;
    memcpy(&resp, rx.plain, sizeof(resp));
    resp.name[sizeof(resp.name) - 1] = 0;
    if (resp.token != s_token) return;

    s_walk_pending = false;
    s_walk_miss_count = 0;
    s_stats.add_sample(resp.req_rssi, rx.rssi);
    led::flash(led::Color::Green, 80);

    const uint32_t id = rx.hdr.sender;
    radio::peers_lock();
    wt::Peer* p = radio::peers().find(id);
    if (p) {
        p->uplink_rssi = resp.req_rssi;
        if (rx.relay_id) p->relay_id = rx.relay_id;
    }
    int p_count = radio::peers().count();
    radio::peers_unlock();

    int pct = wt::rssi_to_percent(rx.rssi);
    WalkZone new_zone = (rx.rssi >= -75) ? WALK_ZONE_NEAR
                      : (rx.rssi >= -90) ? WALK_ZONE_MID : WALK_ZONE_FAR;

    uint32_t now = board_io::now_ms();
    if (s_walk_zone == WALK_ZONE_OUT) {
        net_ctrl::notify_connected();
        s_walk_last_spoken_ms = now;
    } else if (new_zone != s_walk_zone && (now - s_walk_last_spoken_ms >= 5000)) {
        s_walk_last_spoken_ms = now;
        audio::prompt_clear();
        static const wt::PromptId kPrompts[3][3] = {
            {wt::PROMPT_RADAR_1_NEAR, wt::PROMPT_RADAR_1_MID, wt::PROMPT_RADAR_1_FAR},
            {wt::PROMPT_RADAR_2_NEAR, wt::PROMPT_RADAR_2_MID, wt::PROMPT_RADAR_2_FAR},
            {wt::PROMPT_RADAR_MANY_NEAR, wt::PROMPT_RADAR_MANY_MID, wt::PROMPT_RADAR_MANY_FAR},
        };
        int row = (p_count <= 1) ? 0 : (p_count == 2 ? 1 : 2);
        int col = (new_zone == WALK_ZONE_NEAR) ? 0 : (new_zone == WALK_ZONE_MID ? 1 : 2);
        audio::prompt(kPrompts[row][col]);
    }
    s_walk_zone = new_zone;

    if (!audio::prompt_busy()) {
        if (new_zone == WALK_ZONE_NEAR) {
            audio::tone(800, 25, 400);
            audio::tone(0, 10);
            audio::tone(1000, 35, 450);
        } else if (new_zone == WALK_ZONE_MID) {
            audio::tone(600, 45, 380);
        } else {
            audio::tone(380, 55, 400);
        }
    }

    float eff_rssi = (resp.req_rssi != 0 && resp.req_rssi > rx.rssi)
                         ? static_cast<float>(resp.req_rssi)
                         : static_cast<float>(rx.rssi);
    float smoothed = smooth_peer_rssi(id, eff_rssi);
    constexpr float kLn10Over23 = 2.302585f / 23.0f;
    float est_m = expf((-46.0f - smoothed) * kLn10Over23);
    if (est_m < 0.2f) est_m = 0.2f;

    char who[20] = "";
    if (resp.name[0]) {
        snprintf(who, sizeof(who), "%s", resp.name);
    } else {
        radio::peers_lock();
        const wt::Peer* peer = radio::peers().find(id);
        if (peer && peer->name[0]) snprintf(who, sizeof(who), "%s", peer->name);
        else snprintf(who, sizeof(who), "node-%04lx", (unsigned long)(id & 0xFFFF));
        radio::peers_unlock();
    }

    const char* zone_str = (new_zone == WALK_ZONE_NEAR) ? "NEAR (Strong)"
                         : (new_zone == WALK_ZONE_MID)  ? "MID (Medium)" : "FAR (Weak)";
    if (est_m < 1.0f) {
        printf("  probe #%-2u from [%-10s]: OK | %3d%% Link | RSSI: %4d dBm (est. ~%d cm) | Uplink: %4d dBm | SNR %2d dB | Zone: %s\n",
               resp.seq, who, pct, rx.rssi, static_cast<int>(est_m * 100), resp.req_rssi, rx.rssi - rx.noise_floor, zone_str);
    } else {
        printf("  probe #%-2u from [%-10s]: OK | %3d%% Link | RSSI: %4d dBm (est. ~%.1f m) | Uplink: %4d dBm | SNR %2d dB | Zone: %s\n",
               resp.seq, who, pct, rx.rssi, est_m, resp.req_rssi, rx.rssi - rx.noise_floor, zone_str);
    }
}

void tick(uint32_t now, bool active_voice) {
    static uint32_t last_walk_probe = 0;
    if (s_walk_mode && !s_range_active && !active_voice && (now - last_walk_probe >= 1000)) {
        last_walk_probe = now;
        wt::RangeReq req;
        req.token = s_token;
        req.seq = ++s_walk_seq;
        req.total = 0;
        s_walk_pending = true;
        s_walk_probe_sent_ms = now;

        uint8_t target_mac[6] = {};
        if (find_first_peer_mac(target_mac)) {
            radio::send_to(wt::MSG_RANGE_REQ, target_mac,
                           reinterpret_cast<const uint8_t*>(&req), sizeof(req));
        } else {
            radio::send(wt::MSG_RANGE_REQ, reinterpret_cast<const uint8_t*>(&req), sizeof(req));
        }
    }
    if (s_walk_mode && s_walk_pending && (now - s_walk_probe_sent_ms > 600)) {
        s_walk_pending = false;
        s_walk_miss_count++;
        if (s_walk_miss_count < 3) {
            audio::tone(200, 35, 350);
            audio::tone(0, 15);
            audio::tone(140, 50, 350);
            printf("  probe #%-2u: [DROPPED] (miss %u/3)\n", s_walk_seq, s_walk_miss_count);
        } else if (s_walk_miss_count == 3) {
            s_walk_zone = WALK_ZONE_OUT;
            net_ctrl::notify_disconnected();
            printf("  probe #%-2u: [OUT OF RANGE] Link lost!\n", s_walk_seq);
        } else {
            if (s_walk_miss_count % 2 == 0) audio::tone(140, 30, 200);
            printf("  probe #%-2u: [OUT OF RANGE]\n", s_walk_seq);
        }
    }
}

}  // namespace range_walk
