#include "radio.hpp"

#include <atomic>
#include <cstring>

#include "config.hpp"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_now.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "psa/crypto.h"

namespace radio {
namespace {

const char* TAG = "radio";
const uint8_t kBroadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

static inline bool mac_valid(const uint8_t* mac) {
    for (int i = 0; i < 6; i++) if (mac[i] != 0) return true;
    return false;
}

static inline uint32_t mac_to_id(const uint8_t* mac) {
    if (!mac || memcmp(mac, kBroadcast, 6) == 0 || !mac_valid(mac)) return 0xFFFFFFFFu;
    return static_cast<uint32_t>(mac[2]) << 24 |
           static_cast<uint32_t>(mac[3]) << 16 |
           static_cast<uint32_t>(mac[4]) << 8  |
           static_cast<uint32_t>(mac[5]);
}

constexpr psa_algorithm_t kAlg = PSA_ALG_AEAD_WITH_SHORTENED_TAG(PSA_ALG_CCM, wt::kTagLen);

struct Raw {
    uint64_t rx_us;
    uint16_t len;
    int8_t   rssi;
    int8_t   noise_floor;
    uint8_t  mac[6];
    uint8_t  data[wt::kMaxFrame];
};

// High & Real-time TX queues carry compact frames (<= kMaxPlainV1 = 230 B).
struct TxSmall {
    uint8_t  type;
    uint16_t len;
    uint8_t  dest_mac[6];
    uint8_t  plain[wt::kMaxPlainV1];
};

// Bulk TX queue carries up to full ESP-NOW v2.0 payloads (<= kMaxPlainV2 = 1450 B).
struct Tx {
    uint8_t  type;
    uint16_t len;
    uint8_t  dest_mac[6];
    uint8_t  plain[wt::kMaxPlain];
};

static bool s_repeater_mode = false;
static uint32_t s_espnow_version = 1;
static std::atomic<PayloadLock> s_payload_lock{PayloadLock::Auto};
static std::atomic<bool> s_bulk_loss_degraded{false};
static std::atomic<LogMode> s_log_mode{LogMode::Off};
static std::atomic<uint8_t> s_sim_loss{0};

QueueHandle_t s_rxq = nullptr;
QueueHandle_t s_txq_high = nullptr;
QueueHandle_t s_txq_rt = nullptr;
QueueHandle_t s_txq_bulk = nullptr;
QueueHandle_t s_logq = nullptr;

SemaphoreHandle_t s_peers_mtx = nullptr;
SemaphoreHandle_t s_tx_stage_mtx = nullptr;
SemaphoreHandle_t s_tx_done_sem = nullptr;
std::atomic<uint8_t> s_last_send_status{0};

TaskHandle_t s_task = nullptr;
psa_key_id_t s_key = 0;
wt::PeerTable s_peers;
wt::RelayQueue s_relay;
RxHandler s_on_rx = nullptr;
uint32_t s_self = 0, s_session = 0, s_seq = 0;
uint8_t s_channel = 0;
Stats s_stats = {};
portMUX_TYPE s_stats_mux = portMUX_INITIALIZER_UNLOCKED;

// Staging buffers so Wi-Fi callback and callers of send_to() do not allocate 1.5 KB on stack.
static std::atomic_flag s_rx_stage_busy = ATOMIC_FLAG_INIT;
static Raw s_rx_stage;
static Tx  s_tx_stage;

static RateMode s_rate_mode = cfg::kLongRange ? RATE_LR_250K : RATE_1M_L;
static int8_t s_cur_tx_qdbm = cfg::kTxPowerQdBm;

uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

// Stats are written from the Wi-Fi callbacks and the radio task, read from the console.
inline void stat_inc(uint32_t Stats::*field) {
    portENTER_CRITICAL(&s_stats_mux);
    s_stats.*field += 1;
    portEXIT_CRITICAL(&s_stats_mux);
}

// The Wi-Fi protocol set that goes with a rate. Long-range rates run LR-only, so no frame can
// go out at an 802.11b rate; the 1 Mbit/s fallback needs 802.11b back.
void apply_protocol(RateMode mode) {
    uint8_t proto = !cfg::kLongRange ? (WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N)
                  : (mode == RATE_1M_L ? (WIFI_PROTOCOL_11B | WIFI_PROTOCOL_LR) : WIFI_PROTOCOL_LR);
    esp_err_t sta = esp_wifi_set_protocol(WIFI_IF_STA, proto);
    esp_err_t ap = esp_wifi_set_protocol(WIFI_IF_AP, proto);
    uint8_t got_sta = 0, got_ap = 0;
    esp_wifi_get_protocol(WIFI_IF_STA, &got_sta);
    esp_wifi_get_protocol(WIFI_IF_AP, &got_ap);
    ESP_LOGW(TAG, "wifi protocol: asked 0x%02x, station 0x%02x (err %d), access point 0x%02x (err %d); 0x08 = LR only",
             proto, got_sta, static_cast<int>(sta), got_ap, static_cast<int>(ap));
}

// Voice or high-priority control is waiting: don't hold the radio for an app-level retry.
bool urgent_tx_waiting() {
    return uxQueueMessagesWaiting(s_txq_high) > 0 || uxQueueMessagesWaiting(s_txq_rt) > 0;
}

void emit_log(uint64_t ts_us, uint8_t dir, uint8_t msg_type, uint32_t src_id, uint32_t dst_id,
              uint32_t seq_id, uint8_t hops, int8_t rssi, uint8_t status, uint16_t len, uint32_t lat_us) {
    if (s_log_mode.load(std::memory_order_relaxed) == LogMode::Off || !s_logq) return;
    LogEvent ev;
    ev.timestamp_us = ts_us;
    ev.src_id = src_id;
    ev.dst_id = dst_id;
    ev.seq_id = seq_id;
    ev.payload_len = len;
    ev.lat_us = lat_us > 0xFFFFu ? 0xFFFFu : static_cast<uint16_t>(lat_us);
    ev.rssi = rssi;
    ev.hop_count = hops;
    ev.send_status = status;
    ev.rate_mode = static_cast<uint8_t>(s_rate_mode);
    ev.msg_type = msg_type;
    ev.direction = dir;
    if (xQueueSend(s_logq, &ev, 0) != pdTRUE) stat_inc(&Stats::log_drop);
}

// Wi-Fi task context: capture timestamp, copy frame into s_rxq without blocking, and return.
void on_recv(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    const size_t max_rx = (s_espnow_version >= 2) ? wt::kMaxFrameV2 : wt::kMaxFrameV1;
    if (!data || len < static_cast<int>(wt::kHeaderLen + wt::kTagLen) || len > static_cast<int>(max_rx)) return;
    if (data[0] != wt::kMagic) return;
    uint8_t sim = s_sim_loss.load(std::memory_order_relaxed);
    if (sim && esp_random() % 100 < sim) return;  // simulated air loss (bench test)
    uint64_t rx_us = static_cast<uint64_t>(esp_timer_get_time());
    if (s_rx_stage_busy.test_and_set(std::memory_order_acquire)) {
        stat_inc(&Stats::rx_drop);
        return;
    }
    s_rx_stage.rx_us = rx_us;
    s_rx_stage.len = static_cast<uint16_t>(len);
    s_rx_stage.rssi = (info && info->rx_ctrl) ? static_cast<int8_t>(info->rx_ctrl->rssi) : 0;
    s_rx_stage.noise_floor = (info && info->rx_ctrl) ? static_cast<int8_t>(info->rx_ctrl->noise_floor) : 0;
    if (info && info->src_addr) memcpy(s_rx_stage.mac, info->src_addr, 6);
    else memset(s_rx_stage.mac, 0, 6);
    memcpy(s_rx_stage.data, data, static_cast<size_t>(len));
    BaseType_t queued = xQueueSend(s_rxq, &s_rx_stage, 0);
    s_rx_stage_busy.clear(std::memory_order_release);
    if (queued != pdTRUE) stat_inc(&Stats::rx_drop);
    if (s_task) xTaskNotifyGive(s_task);
}

void on_sent(const esp_now_send_info_t*, esp_now_send_status_t st) {
    s_last_send_status.store(st == ESP_NOW_SEND_SUCCESS ? 0 : 1, std::memory_order_relaxed);
    if (st != ESP_NOW_SEND_SUCCESS) stat_inc(&Stats::tx_fail);
    if (s_tx_done_sem) xSemaphoreGive(s_tx_done_sem);
}

static void fill_rate_config(RateMode mode, esp_now_rate_config_t& rc) {
    memset(&rc, 0, sizeof(rc));
    switch (mode) {
        case RATE_1M_L:
            rc.phymode = WIFI_PHY_MODE_11B;
            rc.rate = WIFI_PHY_RATE_1M_L;
            break;
        case RATE_LR_500K:
            rc.phymode = WIFI_PHY_MODE_LR;
            rc.rate = WIFI_PHY_RATE_LORA_500K;
            break;
        case RATE_LR_250K:
        default:
            rc.phymode = WIFI_PHY_MODE_LR;
            rc.rate = WIFI_PHY_RATE_LORA_250K;
            break;
    }
}

constexpr int kRegMacCap = wt::kMaxPeers * 2;
uint8_t s_reg_macs[kRegMacCap][6];
int s_reg_mac_count = 0;

void cache_registered_mac(const uint8_t* mac) {
    if (s_reg_mac_count < kRegMacCap) {
        memcpy(s_reg_macs[s_reg_mac_count++], mac, 6);
    }
}

void register_unicast_peer(const uint8_t* mac) {
    if (!mac || memcmp(mac, kBroadcast, 6) == 0 || !mac_valid(mac)) return;
    for (int i = 0; i < s_reg_mac_count; i++) {
        if (memcmp(s_reg_macs[i], mac, 6) == 0) return;
    }
    if (esp_now_is_peer_exist(mac)) {
        cache_registered_mac(mac);
        return;
    }

    esp_now_peer_info_t p = {};
    memcpy(p.peer_addr, mac, 6);
    p.ifidx = WIFI_IF_STA;
    p.channel = 0;
    esp_err_t err = esp_now_add_peer(&p);
    if (err == ESP_OK) {
        cache_registered_mac(mac);
        esp_now_rate_config_t rc;
        fill_rate_config(s_rate_mode, rc);
        esp_err_t rerr = esp_now_set_peer_rate_config(mac, &rc);
        if (rerr != ESP_OK) {
            ESP_LOGW(TAG, "failed to set rate config for peer: %s", esp_err_to_name(rerr));
        }
        ESP_LOGI(TAG, "registered unicast peer %02x:%02x:%02x:%02x:%02x:%02x (rate: %s)",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], rate_mode_str(s_rate_mode));
    } else if (err == ESP_ERR_ESPNOW_EXIST) {
        cache_registered_mac(mac);
    }
}

bool seal(const wt::Header& h, const uint8_t* plain, size_t len, uint8_t* out, size_t* out_len) {
    if (len > wt::kMaxPlain) return false;
    wt::write_header(h, out);
    uint8_t nonce[wt::kNonceLen], aad[wt::kHeaderLen];
    wt::make_nonce(h, nonce);
    wt::make_aad(out, aad);
    size_t n = 0;
    psa_status_t st = psa_aead_encrypt(s_key, kAlg, nonce, sizeof nonce, aad, sizeof aad, plain, len,
                                       out + wt::kHeaderLen, wt::kMaxFrame - wt::kHeaderLen, &n);
    if (st != PSA_SUCCESS) return false;
    *out_len = wt::kHeaderLen + n;
    return true;
}

bool open(const uint8_t* frame, size_t len, const wt::Header& h, uint8_t* plain, uint16_t* plain_len) {
    uint8_t nonce[wt::kNonceLen], aad[wt::kHeaderLen];
    wt::make_nonce(h, nonce);
    wt::make_aad(frame, aad);
    size_t out_n = 0;
    psa_status_t st = psa_aead_decrypt(s_key, kAlg, nonce, sizeof nonce, aad, sizeof aad,
                                       frame + wt::kHeaderLen, len - wt::kHeaderLen, plain,
                                       wt::kMaxPlain, &out_n);
    if (st != PSA_SUCCESS || out_n > wt::kMaxPlain) return false;
    *plain_len = static_cast<uint16_t>(out_n);
    return true;
}

// Paced send: waits (bounded) for on_sent() so the Wi-Fi TX buffers never overflow.
// Broadcast frames get no ACK and no retry. A unicast frame that failed its ACK has already
// used the MAC-layer retries, so it gets an app-level retry (after a jittered backoff) only
// while no voice or high-priority frame is waiting: retries must never delay live audio.
bool send_espnow(const uint8_t* mac, const uint8_t* frame, size_t len, bool allow_retry, uint8_t log_dir) {
    const bool is_bcast = (!mac || memcmp(mac, kBroadcast, 6) == 0);
    const uint32_t pace_timeout_ms = (len > wt::kMaxFrameV1) ? 60u : 25u;
    const uint8_t max_retries = allow_retry ? wt::kMaxTxRetries : 1u;

    uint64_t t0_us = static_cast<uint64_t>(esp_timer_get_time());
    bool delivered = false;

    for (uint8_t attempt = 0; attempt <= max_retries; attempt++) {
        if (attempt > 0) {
            stat_inc(&Stats::tx_retries);
            vTaskDelay(pdMS_TO_TICKS(wt::compute_retry_backoff_ms(attempt - 1, esp_random())));
        }

        if (s_tx_done_sem) xSemaphoreTake(s_tx_done_sem, 0);
        s_last_send_status.store(0, std::memory_order_relaxed);

        const int64_t sent_at = esp_timer_get_time();
        esp_err_t e = esp_now_send(mac, frame, len);
        if (e == ESP_OK) {
            const bool done = s_tx_done_sem && xSemaphoreTake(s_tx_done_sem, pdMS_TO_TICKS(pace_timeout_ms)) == pdTRUE;
            if (done && is_bcast) {  // no ACK, no retry: this is preamble + bytes on air (+ waiting for a free channel)
                const uint32_t us = static_cast<uint32_t>(esp_timer_get_time() - sent_at);
                portENTER_CRITICAL(&s_stats_mux);
                s_stats.tx_timed += 1;
                s_stats.tx_timed_bytes += static_cast<uint32_t>(len);
                s_stats.tx_timed_us += us;
                portEXIT_CRITICAL(&s_stats_mux);
            }
            bool cb_ok = (s_last_send_status.load(std::memory_order_relaxed) == 0);
            if (cb_ok || is_bcast || !allow_retry || urgent_tx_waiting()) {
                delivered = cb_ok;
                stat_inc(&Stats::tx);
                break;
            }
        } else if (e == ESP_ERR_ESPNOW_NO_MEM) {
            // Wi-Fi TX buffers full: back off and try again (counted as a failure if it never clears).
            if (attempt == max_retries) stat_inc(&Stats::tx_fail);
        } else {
            stat_inc(&Stats::tx_fail);
            break;
        }
    }

    uint64_t t1_us = static_cast<uint64_t>(esp_timer_get_time());
    wt::Header h;
    if (wt::read_header(frame, len, h)) {
        uint8_t hops = (h.ttl <= wt::kDefaultTtl) ? static_cast<uint8_t>(wt::kDefaultTtl - h.ttl) : 0;
        emit_log(t1_us, log_dir, h.type, h.sender, mac_to_id(mac), h.seq, hops, 0,
                 delivered ? 0 : 1, static_cast<uint16_t>(len), static_cast<uint32_t>(t1_us - t0_us));
    }
    return delivered;
}

bool transmit(const uint8_t* frame, size_t len, bool force_broadcast = false, uint8_t log_dir = 0) {
    constexpr uint32_t kUnicastFreshMs = 15000;
    uint8_t direct_macs[wt::kMaxPeers][6];
    int n_direct = 0;
    if (!force_broadcast) {
        xSemaphoreTake(s_peers_mtx, portMAX_DELAY);
        uint32_t now = now_ms();
        for (const wt::Peer* p = s_peers.begin(); p != s_peers.end(); ++p) {
            if (p->used && (wt::age_ms(now, p->last_ms) <= kUnicastFreshMs)) {
                if (mac_valid(p->mac) && n_direct < wt::kMaxPeers) {
                    bool already = false;
                    for (int j = 0; j < n_direct; j++) {
                        if (memcmp(direct_macs[j], p->mac, 6) == 0) { already = true; break; }
                    }
                    if (!already) {
                        memcpy(direct_macs[n_direct++], p->mac, 6);
                    }
                }
            }
        }
        xSemaphoreGive(s_peers_mtx);
    }

    wt::Header h;
    bool has_hdr = wt::read_header(frame, len, h);
    bool is_audio = has_hdr && (h.type == wt::MSG_VOICE || h.type == wt::MSG_AUDIO);
    bool is_bcast_type = has_hdr &&
        (h.type == wt::MSG_BEACON || h.type == wt::MSG_DISTRESS ||
         // Member announcements repeat every few seconds anyway. As unicasts they were retried
         // at 250 kbit/s towards a weak peer in the middle of someone's voice, holding it up.
         h.type == wt::MSG_MEMBER ||
         h.type == wt::MSG_PAIR_BEACON || h.type == wt::MSG_PAIR_ACK || h.type == wt::MSG_PAIR_SYNC);
    // Real-time audio always uses broadcast (zero hardware ACK stalls) so a missed packet
    // never triggers 7-15x 250kbps hardware retries and backs up live voice.
    if (is_bcast_type || is_audio) force_broadcast = true;

    bool allow_retry = !is_audio;
    if (n_direct == 1 && !force_broadcast) {
        register_unicast_peer(direct_macs[0]);
        return send_espnow(direct_macs[0], frame, len, allow_retry, log_dir);
    }
    if (n_direct > 1 && n_direct <= 3 && !force_broadcast) {
        bool any_ok = false;
        for (int i = 0; i < n_direct; i++) {
            register_unicast_peer(direct_macs[i]);
            any_ok |= send_espnow(direct_macs[i], frame, len, allow_retry, log_dir);
        }
        return any_ok;
    }
    return send_espnow(kBroadcast, frame, len, allow_retry, log_dir);
}

// Voice frames relayed recently: (sender, voice_id, frame_no). Radio task only.
bool audio_relayed_before(uint32_t sender, uint8_t voice_id, uint16_t frame_no) {
    struct Key { uint32_t sender; uint16_t frame_no; uint8_t voice_id; bool used; };
    static Key s_seen[32];
    static int s_next = 0;
    for (const Key& k : s_seen)
        if (k.used && k.sender == sender && k.frame_no == frame_no && k.voice_id == voice_id) return true;
    s_seen[s_next] = {sender, frame_no, voice_id, true};
    s_next = (s_next + 1) % 32;
    return false;
}

void handle_raw(Raw& r) {
    static Rx rx;  // radio task only: keep 1.5 KB buffer off stack
    wt::Header h;
    if (!wt::read_header(r.data, r.len, h)) return;
    if (h.ttl == 0) return;          // drop frames with exhausted TTL
    if (h.sender == s_self) return;  // our own frame, relayed back
    stat_inc(&Stats::heard);

    if (h.type != wt::MSG_PAIR_BEACON && h.type != wt::MSG_PAIR_ACK) {
        xSemaphoreTake(s_peers_mtx, portMAX_DELAY);
        bool allowed = s_peers.is_allowed(h.sender);
        xSemaphoreGive(s_peers_mtx);
        if (!allowed) {
            stat_inc(&Stats::not_allowed);
            return;
        }
    }
    if (h.ttl > wt::kDefaultTtl) {
        h.ttl = wt::kDefaultTtl;
        r.data[3] = wt::kDefaultTtl;
    }
    s_relay.cancel(r.data, r.len);
    xSemaphoreTake(s_peers_mtx, portMAX_DELAY);
    bool fresh = s_peers.fresh(h, now_ms());
    xSemaphoreGive(s_peers_mtx);
    if (!fresh) {
        stat_inc(&Stats::dup);
        return;
    }
    if (!open(r.data, r.len, h, rx.plain, &rx.len)) {
        stat_inc(&Stats::auth_fail);
        return;
    }
    rx.hdr = h;
    rx.rx_us = r.rx_us;
    rx.hops = static_cast<uint8_t>(wt::kDefaultTtl - h.ttl);
    rx.rssi = r.rssi;
    rx.noise_floor = r.noise_floor;
    memcpy(rx.mac, r.mac, 6);
    rx.relay_id = (rx.hops > 0) ? (static_cast<uint32_t>(r.mac[2]) << 24 |
                                   static_cast<uint32_t>(r.mac[3]) << 16 |
                                   static_cast<uint32_t>(r.mac[4]) << 8  |
                                   static_cast<uint32_t>(r.mac[5])) : 0;
    xSemaphoreTake(s_peers_mtx, portMAX_DELAY);
    bool accepted = s_peers.accept(h, rx.hops, r.rssi, now_ms(), r.mac, rx.relay_id);
    if (accepted && rx.hops == 0) {
        if (wt::Peer* p = s_peers.find(h.sender)) p->noise_floor = r.noise_floor;
    }
    int num_peers = s_peers.count();
    xSemaphoreGive(s_peers_mtx);
    if (!accepted) return;
    stat_inc(&Stats::rx);

    uint64_t proc_done_us = static_cast<uint64_t>(esp_timer_get_time());
    emit_log(r.rx_us, 1, h.type, h.sender, s_self, h.seq, rx.hops, r.rssi, 0,
             r.len, static_cast<uint32_t>(proc_done_us - r.rx_us));

    if (rx.hops == 0) {
        register_unicast_peer(r.mac);
    }

    // Smart Selective Relay (v1 frames <= 250 B; >250 B v2.0 bulk frames stay direct/fragmented per RelayQueue policy)
    if (h.ttl > 1 && r.len <= wt::kMaxFrameV1 && (num_peers > 1 || s_repeater_mode)) {
        bool do_relay = true;
        if (!s_repeater_mode && h.type != wt::MSG_DISTRESS && h.type != wt::MSG_CHANNEL_SWITCH) {
            xSemaphoreTake(s_peers_mtx, portMAX_DELAY);
            do_relay = s_peers.should_relay(h.sender, r.rssi, now_ms());
            xSemaphoreGive(s_peers_mtx);
        }
        // A voice frame goes out twice (in its own packet, and as the copy in a later one; the
        // last copies of an over alone): forward each frame number once, so relaying never doubles.
        if (do_relay && (h.type == wt::MSG_VOICE || h.type == wt::MSG_AUDIO) && rx.len >= 3) {
            do_relay = !audio_relayed_before(h.sender, rx.plain[0],
                                             static_cast<uint16_t>(rx.plain[1] | rx.plain[2] << 8));
        }
        if (do_relay) {
            r.data[3] = h.ttl - 1;
            uint32_t base = s_repeater_mode ? 1 : (r.rssi < -80 ? 2 : (r.rssi < -65 ? 5 : 8));
            s_relay.push(r.data, r.len, now_ms() + base + (s_repeater_mode ? (esp_random() % 2) : (esp_random() % 5)));
        }
    }
    if (s_on_rx) s_on_rx(rx);
}

void send_tx_item(uint8_t type, const uint8_t* dest_mac, const uint8_t* plain, uint16_t len, uint8_t* frame) {
    wt::Header h;
    h.type = type;
    h.ttl = (len > wt::kMaxPlainV1) ? 1 : wt::kDefaultTtl;  // v2.0 bulk bursts stay 1-hop direct
    h.sender = s_self;
    h.session = s_session;
    h.seq = ++s_seq;
    size_t n = 0;
    if (!seal(h, plain, len, frame, &n)) return;

    bool is_explicit_dest = mac_valid(dest_mac);
    if (is_explicit_dest) {
        register_unicast_peer(dest_mac);
        send_espnow(dest_mac, frame, n, type != wt::MSG_AUDIO && type != wt::MSG_VOICE, 0);
    } else {
        bool force_bcast = (type == wt::MSG_BEACON || type == wt::MSG_DISTRESS);
        transmit(frame, n, force_bcast, 0);
    }
}

UBaseType_t total_tx_waiting() {
    return uxQueueMessagesWaiting(s_txq_high) +
           uxQueueMessagesWaiting(s_txq_rt) +
           uxQueueMessagesWaiting(s_txq_bulk);
}

void task(void*) {
    static Raw r;
    static TxSmall ts;
    static Tx tb;
    static uint8_t frame[wt::kMaxFrame];

    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
        while (xQueueReceive(s_rxq, &r, 0) == pdTRUE) handle_raw(r);

        // Strict priority TX drain: High -> Real-time -> Bulk.
        // Drain up to 2 High/Real-time packets first; only send 1 Bulk packet when High & Real-time are empty
        // so 1,470 B bulk frames never starve 40 ms voice or emergency control frames.
        int tx_batch = 0;
        while (tx_batch < 2) {
            if (xQueueReceive(s_txq_high, &ts, 0) == pdTRUE) {
                tx_batch++;
                send_tx_item(ts.type, ts.dest_mac, ts.plain, ts.len, frame);
            } else if (xQueueReceive(s_txq_rt, &ts, 0) == pdTRUE) {
                tx_batch++;
                send_tx_item(ts.type, ts.dest_mac, ts.plain, ts.len, frame);
            } else {
                break;
            }
        }
        if (tx_batch == 0 && xQueueReceive(s_txq_bulk, &tb, 0) == pdTRUE) {
            send_tx_item(tb.type, tb.dest_mac, tb.plain, tb.len, frame);
        }

        uint32_t now = now_ms();
        size_t n = 0;
        while ((n = s_relay.pop_due(now, frame)) > 0) {
            if (transmit(frame, n, true, 2)) stat_inc(&Stats::relayed);
            // Re-check High/RT queues between relays so voice is never delayed by flood bursts
            if (urgent_tx_waiting()) break;
        }
        if (total_tx_waiting() > 0 || uxQueueMessagesWaiting(s_rxq) > 0) {
            xTaskNotifyGive(s_task);
        }
    }
}

bool import_key() {
    uint8_t key[16];
    const char* hex = cfg::kNetworkKeyHex;
    if (strlen(hex) != 32) return false;
    for (int i = 0; i < 16; i++) {
        auto nib = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        int hi = nib(hex[2 * i]), lo = nib(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        key[i] = static_cast<uint8_t>(hi << 4 | lo);
    }
    if (psa_crypto_init() != PSA_SUCCESS) return false;
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&a, kAlg);
    psa_set_key_type(&a, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&a, 128);
    psa_status_t st = psa_import_key(&a, key, sizeof key, &s_key);
    memset(key, 0, sizeof key);
    return st == PSA_SUCCESS;
}

}  // namespace

bool start(uint8_t ch, uint32_t session, RxHandler on_rx) {
    if (!import_key()) {
        ESP_LOGE(TAG, "network key invalid (need 32 hex chars)");
        return false;
    }
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    s_self = static_cast<uint32_t>(mac[2]) << 24 |
             static_cast<uint32_t>(mac[3]) << 16 |
             static_cast<uint32_t>(mac[4]) << 8  |
             static_cast<uint32_t>(mac[5]);
    s_session = session;
    s_on_rx = on_rx;

    s_rxq = xQueueCreate(8, sizeof(Raw));
    s_txq_high = xQueueCreate(6, sizeof(TxSmall));
    s_txq_rt = xQueueCreate(8, sizeof(TxSmall));
    s_txq_bulk = xQueueCreate(6, sizeof(Tx));
    s_logq = xQueueCreate(64, sizeof(LogEvent));

    s_peers_mtx = xSemaphoreCreateMutex();
    s_tx_stage_mtx = xSemaphoreCreateMutex();
    s_tx_done_sem = xSemaphoreCreateBinary();

    xTaskCreatePinnedToCore(task, "radio", 12288, nullptr, 7, &s_task, 0);

    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    // Station AND access point. The node never serves a network; the access point half is
    // there because, with Bluetooth sharing the antenna, a station that has not joined a
    // network is only given the radio while it transmits ("Wi-Fi station would only keep waked
    // when available"), which made the nodes deaf to each other except while talking. An
    // access point has to listen all the time, so the receiver stays on between Bluetooth
    // events. It is hidden, locked with a random password, and beacons once a minute.
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    {
        wifi_config_t ap = {};
        snprintf(reinterpret_cast<char*>(ap.ap.ssid), sizeof ap.ap.ssid, "wt-%08lx", (unsigned long)esp_random());
        ap.ap.ssid_len = static_cast<uint8_t>(strlen(reinterpret_cast<char*>(ap.ap.ssid)));
        snprintf(reinterpret_cast<char*>(ap.ap.password), sizeof ap.ap.password, "%08lx%08lx%08lx",
                 (unsigned long)esp_random(), (unsigned long)esp_random(), (unsigned long)esp_random());
        ap.ap.channel = ch;
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
        ap.ap.ssid_hidden = 1;
        ap.ap.max_connection = 1;
        ap.ap.beacon_interval = 60000;
        esp_err_t ap_err = esp_wifi_set_config(WIFI_IF_AP, &ap);
        if (ap_err != ESP_OK) ESP_LOGE(TAG, "access point config: %d", static_cast<int>(ap_err));
    }

    wifi_country_t country = {
        .cc = {cfg::kCountryCode[0], cfg::kCountryCode[1], cfg::kCountryCode[2]},
        .schan = 1,
        .nchan = cfg::kMaxChannel,
        .max_tx_power = 20,  // dBm (the real limit is set below, in quarter dBm)
        .policy = WIFI_COUNTRY_POLICY_MANUAL
    };
    esp_wifi_set_country(&country);

    ESP_ERROR_CHECK(esp_wifi_start());
    set_channel(ch);

    apply_protocol(s_rate_mode);
    // With Bluetooth already running the driver may refuse "no power save"; say what we got.
    esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
    wifi_ps_type_t ps = WIFI_PS_NONE;
    esp_wifi_get_ps(&ps);
    ESP_LOGW(TAG, "wifi power save: asked none, got %d (err %d)", static_cast<int>(ps), static_cast<int>(ps_err));

    ESP_ERROR_CHECK(esp_now_init());
    // Awake for the whole of every interval (see sdkconfig.defaults on why this matters).
    esp_wifi_connectionless_module_set_wake_interval(ESP_WIFI_CONNECTIONLESS_INTERVAL_DEFAULT_MODE);
    esp_now_set_wake_window(65535);
    uint32_t ver = 1;
    if (esp_now_get_version(&ver) == ESP_OK) {
        s_espnow_version = ver;
    }
    ESP_LOGI(TAG, "ESP-NOW v%lu verified (max frame %u B)",
             (unsigned long)s_espnow_version,
             static_cast<unsigned>(s_espnow_version >= 2 ? wt::kMaxFrameV2 : wt::kMaxFrameV1));

    esp_now_register_recv_cb(on_recv);
    esp_now_register_send_cb(on_sent);

    esp_now_rate_config_t rc;
    fill_rate_config(s_rate_mode, rc);

    esp_now_peer_info_t p = {};
    memcpy(p.peer_addr, kBroadcast, 6);
    p.ifidx = WIFI_IF_STA;
    p.channel = 0;
    ESP_ERROR_CHECK(esp_now_add_peer(&p));
    esp_err_t rerr = esp_now_set_peer_rate_config(kBroadcast, &rc);
    if (rerr != ESP_OK) {
        ESP_LOGE(TAG, "failed to set broadcast rate config: %s", esp_err_to_name(rerr));
    }

    esp_wifi_set_max_tx_power(cfg::kTxPowerQdBm);

    int8_t pwr = 0;
    esp_wifi_get_max_tx_power(&pwr);
    ESP_LOGI(TAG, "node %08lx session %lu ch %u (ESP-NOW v%lu, phy %s, tx %d = %.2f dBm)",
             (unsigned long)s_self, (unsigned long)session, ch,
             (unsigned long)s_espnow_version,
             rate_mode_str(s_rate_mode),
             pwr, pwr * 0.25f);
    if (cfg::kDefaultKey)
        ESP_LOGW(TAG, "using the PUBLIC default network key: anyone can listen. See README.");
    return true;
}

bool set_channel(uint8_t ch) {
    if (ch < 1 || ch > cfg::kMaxChannel) return false;
    if (esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE) != ESP_OK) return false;
    s_channel = ch;
    return true;
}

uint8_t channel() { return s_channel; }
uint32_t self_id() { return s_self; }
uint32_t espnow_version() { return s_espnow_version; }

void set_payload_lock(PayloadLock lock) {
    s_payload_lock.store(lock, std::memory_order_relaxed);
}

PayloadLock payload_lock() {
    return s_payload_lock.load(std::memory_order_relaxed);
}

void set_bulk_loss_degraded(bool degraded) {
    s_bulk_loss_degraded.store(degraded, std::memory_order_relaxed);
}

size_t max_bulk_plain_bytes() {
    if (s_espnow_version < 2) return wt::kMaxPlainV1;
    PayloadLock lock = s_payload_lock.load(std::memory_order_relaxed);
    if (lock == PayloadLock::Fixed250B) return wt::kMaxPlainV1;
    if (lock == PayloadLock::Fixed1470B) return wt::kMaxPlainV2;
    // Adaptive bulk sizing: cap to <=250 B frame whenever link is on LR_250K or retries/loss rise.
    if (s_rate_mode == RATE_LR_250K || s_bulk_loss_degraded.load(std::memory_order_relaxed)) {
        return wt::kMaxPlainV1;
    }
    return wt::kMaxPlainV2;
}

void set_log_mode(LogMode mode) {
    if (mode == LogMode::Off && s_logq) xQueueReset(s_logq);
    s_log_mode.store(mode, std::memory_order_relaxed);
}

LogMode log_mode() {
    return s_log_mode.load(std::memory_order_relaxed);
}

bool pop_log_event(LogEvent& out) {
    if (!s_logq) return false;
    return xQueueReceive(s_logq, &out, 0) == pdTRUE;
}

void set_repeater_mode(bool on) {
    s_repeater_mode = on;
    if (s_peers_mtx) {
        xSemaphoreTake(s_peers_mtx, portMAX_DELAY);
        s_peers.set_repeater_mode(on);
        xSemaphoreGive(s_peers_mtx);
    } else {
        s_peers.set_repeater_mode(on);
    }
}

void set_sim_loss(uint8_t percent) { s_sim_loss.store(percent > 90 ? 90 : percent); }
uint8_t sim_loss() { return s_sim_loss.load(); }

bool is_repeater_mode() {
    return s_repeater_mode;
}

bool send_to(wt::MsgType type, const uint8_t* dest_mac, const uint8_t* plain, size_t len) {
    if (!plain && len > 0) return false;
    const size_t max_plain = (s_espnow_version >= 2) ? wt::kMaxPlainV2 : wt::kMaxPlainV1;
    if (len > max_plain) return false;
    if (s_payload_lock.load(std::memory_order_relaxed) == PayloadLock::Fixed250B && len > wt::kMaxPlainV1) {
        return false;
    }

    wt::TxPriority prio = wt::classify_tx_priority(type, len);

    // Bound the real-time voice backlog (~3 frames, ~25 ms of air) so TX stalls never pile up lag.
    if ((type == wt::MSG_VOICE || type == wt::MSG_AUDIO) && uxQueueMessagesWaiting(s_txq_rt) >= 4) {
        return false;
    }

    BaseType_t ok = pdFALSE;
    if (prio != wt::TxPriority::Bulk && len <= wt::kMaxPlainV1) {
        TxSmall ts;
        ts.type = type;
        ts.len = static_cast<uint16_t>(len);
        if (dest_mac) memcpy(ts.dest_mac, dest_mac, 6);
        else memset(ts.dest_mac, 0, 6);
        if (len > 0) memcpy(ts.plain, plain, len);
        QueueHandle_t q = (prio == wt::TxPriority::High) ? s_txq_high : s_txq_rt;
        ok = xQueueSend(q, &ts, 0);
    } else {
        if (!s_tx_stage_mtx) return false;
        xSemaphoreTake(s_tx_stage_mtx, portMAX_DELAY);
        s_tx_stage.type = type;
        s_tx_stage.len = static_cast<uint16_t>(len);
        if (dest_mac) memcpy(s_tx_stage.dest_mac, dest_mac, 6);
        else memset(s_tx_stage.dest_mac, 0, 6);
        if (len > 0) memcpy(s_tx_stage.plain, plain, len);
        ok = xQueueSend(s_txq_bulk, &s_tx_stage, 0);
        xSemaphoreGive(s_tx_stage_mtx);
    }

    if (ok != pdTRUE) return false;
    if (s_task) xTaskNotifyGive(s_task);
    return true;
}

bool send(wt::MsgType type, const uint8_t* plain, size_t len) {
    return send_to(type, nullptr, plain, len);
}

wt::PeerTable& peers() { return s_peers; }
void peers_lock() { if (s_peers_mtx) xSemaphoreTake(s_peers_mtx, portMAX_DELAY); }
void peers_unlock() { if (s_peers_mtx) xSemaphoreGive(s_peers_mtx); }

void seed_paired_peer(uint32_t id, const uint8_t* mac, const char* name) {
    if (!mac || !mac_valid(mac)) return;
    register_unicast_peer(mac);
    peers_lock();
    s_peers.seed_pinned(id, mac, name, now_ms());
    peers_unlock();
}

void set_group_whitelist(const uint32_t* ids, int count) {
    peers_lock();
    s_peers.set_whitelist(ids, count);
    peers_unlock();
}

void set_session_floor(uint32_t id, uint32_t session) {
    peers_lock();
    s_peers.set_session_floor(id, session);
    peers_unlock();
}

uint32_t heard_session(uint32_t id) {
    peers_lock();
    uint32_t s = s_peers.heard_session(id);
    peers_unlock();
    return s;
}

bool has_weak_or_remote_peer() {
    peers_lock();
    bool res = s_peers.has_weak_or_remote_peer(now_ms(), -78);
    peers_unlock();
    return res;
}

Stats stats() {
    portENTER_CRITICAL(&s_stats_mux);
    Stats s = s_stats;
    portEXIT_CRITICAL(&s_stats_mux);
    return s;
}

const char* rate_mode_str(RateMode mode) {
    switch (mode) {
        case RATE_1M_L: return "1M_L (1 Mbps)";
        case RATE_LR_500K: return "LR 500k (-105 dBm)";
        case RATE_LR_250K: return "LR 250k (-108 dBm)";
        default: return "Unknown";
    }
}

RateMode rate_mode() {
    return s_rate_mode;
}

bool set_rate_mode(RateMode mode) {
    apply_protocol(mode);
    esp_now_rate_config_t rc;
    fill_rate_config(mode, rc);
    esp_err_t err = esp_now_set_peer_rate_config(kBroadcast, &rc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to set broadcast rate config: %s", esp_err_to_name(err));
        return false;
    }

    xSemaphoreTake(s_peers_mtx, portMAX_DELAY);
    for (const wt::Peer* p = s_peers.begin(); p != s_peers.end(); ++p) {
        if (p->used && p->hops == 0) {
            if (mac_valid(p->mac)) {
                esp_now_set_peer_rate_config(p->mac, &rc);
            }
        }
    }
    xSemaphoreGive(s_peers_mtx);
    s_rate_mode = mode;
    ESP_LOGI(TAG, "PHY rate switched to: %s", rate_mode_str(mode));
    return true;
}

void set_tx_power_qdbm(int8_t qdbm) {
    if (qdbm < 8) qdbm = 8;
    if (qdbm > cfg::kTxPowerQdBm) qdbm = cfg::kTxPowerQdBm;
    if (qdbm == s_cur_tx_qdbm) return;
    if (esp_wifi_set_max_tx_power(qdbm) == ESP_OK) {
        s_cur_tx_qdbm = qdbm;
    }
}

}  // namespace radio
