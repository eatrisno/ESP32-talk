#include "ble_link.hpp"

#include <cstdio>
#include <cstring>

#include "sdkconfig.h"

#if CONFIG_BT_NIMBLE_ENABLED

#include "audio.hpp"
#include "board_io.hpp"
#include "distress.hpp"
#include "dsp.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "net_ctrl.hpp"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "pairing.hpp"
#include "phone_link.hpp"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "usb_headset.hpp"

extern "C" void ble_store_config_init(void);

namespace ble_link {
namespace {

using namespace wt;

const char* TAG = "ble";

// 8E40000x-F315-4F60-9FB8-838830DAEA50 (NimBLE wants the bytes least significant first)
#define WT_UUID(n) BLE_UUID128_INIT(0x50, 0xEA, 0xDA, 0x30, 0x88, 0x83, 0xB8, 0x9F, \
                                    0x60, 0x4F, 0x15, 0xF3, (n), 0x00, 0x40, 0x8E)
const ble_uuid128_t kSvcUuid = WT_UUID(0x01);
const ble_uuid128_t kCtrlUuid = WT_UUID(0x02);
const ble_uuid128_t kEvtUuid = WT_UUID(0x03);
const ble_uuid128_t kMicUuid = WT_UUID(0x04);
const ble_uuid128_t kSpkUuid = WT_UUID(0x05);

constexpr uint32_t kPairWindowMs = 120000;
constexpr uint32_t kPushMs = 2000;            // STATE and PEER refresh
constexpr uint32_t kPosMs = 5000;             // own position on air
constexpr uint32_t kPosSosMs = 2000;
constexpr uint32_t kPosStaleMs = 120000;      // stop repeating a fix this old (unless SOS)
constexpr uint32_t kPttAudioTimeoutMs = 1500; // phone holds PTT but sends no audio: release
constexpr int      kSpkHangFrames = 3;        // silent frames still sent after sound ends
constexpr int      kTextSends = 3;            // each text goes on air this often (no ACK on broadcast)
constexpr uint32_t kTextRepeatMs[kTextSends] = {0, 400, 1200};
constexpr int      kTextOutbox = 4;

uint8_t  s_own_addr_type = 0;
uint16_t s_evt_handle = 0, s_spk_handle = 0;

// Connection state. Written by the NimBLE host task, read by others (single words).
volatile uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
volatile bool s_secure = false;       // encrypted with a bonded phone
volatile bool s_evt_sub = false, s_spk_sub = false;
volatile uint16_t s_mtu = 23;
volatile bool s_push_all = false;     // phone said hello: send everything now
volatile uint32_t s_pair_until_ms = 0;
volatile bool s_pair_open = false;
volatile bool s_synced = false;

// Talk state driven by the phone.
volatile bool s_phone_ptt = false;
volatile uint32_t s_last_mic_ms = 0;

// Phone mic audio (host task writes, mic task reads).
SemaphoreHandle_t s_mic_mtx = nullptr;
phone::MicBuffer s_mic;
uint32_t s_mic_frames = 0, s_mic_bad = 0, s_spk_frames = 0, s_spk_fail = 0;

// Positions (host task and radio task write, main loop reads).
SemaphoreHandle_t s_pos_mtx = nullptr;
phone::PositionTable s_positions;
phone::Fix s_fix;
bool s_fix_valid = false;
uint32_t s_fix_ms = 0;

// Text messages (host task queues outgoing, radio task adds incoming, main loop sends both on).
SemaphoreHandle_t s_txt_mtx = nullptr;
phone::TextLog s_texts;
struct TextOut {
    bool     used = false;
    int      sent = 0;
    uint32_t t0_ms = 0;
    uint8_t  len = 0;                       // of the whole MSG_TEXT payload
    uint8_t  payload[kTextHdr + kMaxTextBytes];
};
TextOut s_text_out[kTextOutbox];
uint32_t s_text_tx = 0, s_text_rx = 0, s_text_full = 0;

uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

void queue_text(const phone::Command& c) {
    xSemaphoreTake(s_txt_mtx, portMAX_DELAY);
    TextOut* slot = nullptr;
    for (auto& o : s_text_out)
        if (!o.used) { slot = &o; break; }
    if (slot) {
        slot->len = static_cast<uint8_t>(phone::write_text_payload(radio::self_id(), c.msg_id, c.text, c.text_len,
                                                                  slot->payload, sizeof slot->payload));
        slot->used = slot->len != 0;
        slot->sent = 0;
        slot->t0_ms = now_ms();
        if (slot->used) s_text_tx++;
    } else {
        s_text_full++;  // four messages within 1.2 s: the phone is flooding
    }
    xSemaphoreGive(s_txt_mtx);
}

// Main loop: (re)send queued texts at their times.
void send_texts(uint32_t now) {
    uint8_t payload[kTextHdr + kMaxTextBytes];
    for (auto& o : s_text_out) {
        size_t len = 0;
        xSemaphoreTake(s_txt_mtx, portMAX_DELAY);
        if (o.used && age_ms(now, o.t0_ms) >= kTextRepeatMs[o.sent]) {
            len = o.len;
            memcpy(payload, o.payload, len);
            if (++o.sent >= kTextSends) o.used = false;
        }
        xSemaphoreGive(s_txt_mtx);
        if (len) radio::send(MSG_TEXT, payload, len);
    }
}

int bond_count() {
    int n = 0;
    ble_store_util_count(BLE_STORE_OBJ_TYPE_PEER_SEC, &n);
    return n;
}

bool pairing_allowed() {
    return bond_count() == 0 || (s_pair_open && age_ms(now_ms(), s_pair_until_ms) == 0);
}

bool notify(uint16_t handle, const uint8_t* data, size_t len) {
    uint16_t conn = s_conn;
    if (conn == BLE_HS_CONN_HANDLE_NONE || !s_secure) return false;
    struct os_mbuf* om = ble_hs_mbuf_from_flat(data, static_cast<uint16_t>(len));
    if (!om) return false;
    return ble_gatts_notify_custom(conn, handle, om) == 0;  // consumes om either way
}

void release_phone_ptt() {
    if (!s_phone_ptt) return;
    s_phone_ptt = false;
    if (net_ctrl::ptt_active()) {
        net_ctrl::set_ptt_active(false);
        net_ctrl::broadcast_state();
        audio::tone(587, 25, 300);
        audio::tone(0, 10);
        audio::tone(880, 35, 300);
    }
}

// --- phone -> node ---------------------------------------------------------------------

void handle_command(const phone::Command& c) {
    switch (c.type) {
        case phone::CMD_HELLO:
            ESP_LOGI(TAG, "phone app connected (link version %u)", c.version);
            s_push_all = true;
            break;
        case phone::CMD_PTT:
            if (distress::active()) break;  // an SOS keeps its own mic open
            if (c.on && !net_ctrl::ptt_active()) {
                s_phone_ptt = true;
                s_last_mic_ms = now_ms();
                net_ctrl::set_ptt_active(true);
                net_ctrl::broadcast_state();
                audio::tone(880, 25, 350);
            } else if (!c.on) {
                release_phone_ptt();
            }
            break;
        case phone::CMD_POSITION:
            xSemaphoreTake(s_pos_mtx, portMAX_DELAY);
            s_fix = c.fix;
            s_fix_valid = true;
            s_fix_ms = now_ms();
            xSemaphoreGive(s_pos_mtx);
            break;
        case phone::CMD_SOS:
            if (c.on != distress::active()) {
                s_phone_ptt = false;  // distress::toggle() takes over the mic state
                distress::toggle();
            }
            break;
        case phone::CMD_PING:
            net_ctrl::send_ping();
            break;
        case phone::CMD_SET_NAME:
            board_io::set_node_name(c.name);
            net_ctrl::broadcast_state();
            break;
        case phone::CMD_TEXT:
            queue_text(c);
            return;
        default:
            break;
    }
    s_push_all = s_push_all || c.type != phone::CMD_POSITION;  // show the result at once
}

int on_access(uint16_t conn, uint16_t, struct ble_gatt_access_ctxt* ctxt, void* arg) {
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    if (conn != s_conn || !s_secure) return BLE_ATT_ERR_INSUFFICIENT_ENC;
    static uint8_t buf[5 + kMaxTextBytes];  // host task only; the longest write is a text
    static_assert(sizeof buf >= phone::kAudioMsgLen, "an audio frame fits too");
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof buf, &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    const bool is_mic = arg != nullptr;
    if (!is_mic) {
        static phone::Command c;
        if (!phone::read_command(buf, len, c)) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        handle_command(c);
        return 0;
    }
    uint8_t seq;
    AdpcmState st;
    const uint8_t* data;
    if (!phone::read_audio(buf, len, seq, st, data)) {
        s_mic_bad++;
        return 0;  // write without response: nothing to answer
    }
    static int16_t pcm[kFrameSamples];
    adpcm_decode(data, kAdpcmBytes, pcm, st);
    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    s_mic.push(pcm, kFrameSamples);
    xSemaphoreGive(s_mic_mtx);
    s_mic_frames++;
    s_last_mic_ms = now_ms();
    return 0;
}

int on_notify_chr(uint16_t, uint16_t, struct ble_gatt_access_ctxt*, void*) {
    return BLE_ATT_ERR_READ_NOT_PERMITTED;  // notify-only characteristics
}

int s_is_mic = 1;  // only its address is used (arg of the mic characteristic)

const struct ble_gatt_chr_def kChrs[] = {
    {
        .uuid = &kCtrlUuid.u,
        .access_cb = on_access,
        .arg = nullptr,
        .descriptors = nullptr,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC,
        .min_key_size = 0,
        .val_handle = nullptr,
        .cpfd = nullptr,
    },
    {
        .uuid = &kEvtUuid.u,
        .access_cb = on_notify_chr,
        .arg = nullptr,
        .descriptors = nullptr,
        .flags = BLE_GATT_CHR_F_NOTIFY,
        .min_key_size = 0,
        .val_handle = &s_evt_handle,
        .cpfd = nullptr,
    },
    {
        .uuid = &kMicUuid.u,
        .access_cb = on_access,
        .arg = &s_is_mic,
        .descriptors = nullptr,
        .flags = BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC,
        .min_key_size = 0,
        .val_handle = nullptr,
        .cpfd = nullptr,
    },
    {
        .uuid = &kSpkUuid.u,
        .access_cb = on_notify_chr,
        .arg = nullptr,
        .descriptors = nullptr,
        .flags = BLE_GATT_CHR_F_NOTIFY,
        .min_key_size = 0,
        .val_handle = &s_spk_handle,
        .cpfd = nullptr,
    },
    {},
};

const struct ble_gatt_svc_def kSvcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &kSvcUuid.u,
        .includes = nullptr,
        .characteristics = kChrs,
    },
    {},
};

// --- connection ------------------------------------------------------------------------

int on_gap(struct ble_gap_event* ev, void*);

void advertise() {
    if (!s_synced || s_conn != BLE_HS_CONN_HANDLE_NONE) return;
    struct ble_hs_adv_fields f = {};
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.uuids128 = &kSvcUuid;
    f.num_uuids128 = 1;
    f.uuids128_is_complete = 1;
    if (int rc = ble_gap_adv_set_fields(&f)) {
        ESP_LOGE(TAG, "adv fields: %d", rc);
        return;
    }
    // "WT-<node name>" in the scan response (the 128-bit UUID fills the advertisement itself).
    char name[16] = "WT-";
    board_io::copy_node_name(name + 3, 12);
    ble_svc_gap_device_name_set(name);
    struct ble_hs_adv_fields r = {};
    r.name = reinterpret_cast<const uint8_t*>(name);
    r.name_len = static_cast<uint8_t>(strlen(name));
    r.name_is_complete = 1;
    ble_gap_adv_rsp_set_fields(&r);

    struct ble_gap_adv_params p = {};
    p.conn_mode = BLE_GAP_CONN_MODE_UND;
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    p.itvl_min = BLE_GAP_ADV_ITVL_MS(200);  // slow: every advertisement takes the radio from ESP-NOW
    p.itvl_max = BLE_GAP_ADV_ITVL_MS(250);
    int rc = ble_gap_adv_start(s_own_addr_type, nullptr, BLE_HS_FOREVER, &p, on_gap, nullptr);
    if (rc != 0 && rc != BLE_HS_EALREADY) ESP_LOGE(TAG, "adv start: %d", rc);
}

void on_link_down() {
    s_conn = BLE_HS_CONN_HANDLE_NONE;
    s_secure = false;
    s_evt_sub = false;
    s_spk_sub = false;
    s_mtu = 23;
    release_phone_ptt();
    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    s_mic.reset();
    xSemaphoreGive(s_mic_mtx);
}

int on_gap(struct ble_gap_event* ev, void*) {
    struct ble_gap_conn_desc d;
    switch (ev->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (ev->connect.status != 0) {
                advertise();
                break;
            }
            s_conn = ev->connect.conn_handle;
            s_secure = false;
            // New bonds only inside the pairing window: outside it this pairing would end
            // unbonded, and ENC_CHANGE below drops the link.
            ble_hs_cfg.sm_bonding = pairing_allowed() ? 1 : 0;
            ble_gap_security_initiate(ev->connect.conn_handle);
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            ESP_LOGI(TAG, "phone disconnected (reason %d)", ev->disconnect.reason);
            on_link_down();
            advertise();
            break;
        case BLE_GAP_EVENT_ADV_COMPLETE:
            advertise();
            break;
        case BLE_GAP_EVENT_ENC_CHANGE: {
            if (ble_gap_conn_find(ev->enc_change.conn_handle, &d) != 0) break;
            const bool ok = ev->enc_change.status == 0 && d.sec_state.encrypted && d.sec_state.bonded;
            if (!ok) {
                ESP_LOGW(TAG, "phone refused: %s", ev->enc_change.status != 0
                                                       ? "encryption failed"
                                                       : "not bonded and the pairing window is closed");
                if (d.sec_state.encrypted && !d.sec_state.bonded) ble_store_util_delete_peer(&d.peer_id_addr);
                ble_gap_terminate(ev->enc_change.conn_handle, BLE_ERR_AUTH_FAIL);
                break;
            }
            s_secure = true;
            s_pair_open = false;  // one phone per window
            s_mtu = ble_att_mtu(ev->enc_change.conn_handle);
            // 15-30 ms: two connection events per 40 ms voice frame. iOS accepts this range.
            struct ble_gap_upd_params up = {};
            up.itvl_min = 12;
            up.itvl_max = 24;
            up.latency = 0;
            up.supervision_timeout = 400;
            ble_gap_update_params(ev->enc_change.conn_handle, &up);
            ESP_LOGI(TAG, "phone linked (encrypted, bonded)");
            audio::tone(659, 30, 250);
            audio::tone(0, 15);
            audio::tone(988, 40, 250);
            break;
        }
        case BLE_GAP_EVENT_REPEAT_PAIRING:
            // A bonded phone lost its keys ("Forget This Device") and pairs again.
            if (!pairing_allowed()) return BLE_GAP_REPEAT_PAIRING_IGNORE;
            if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d) == 0) {
                ble_store_util_delete_peer(&d.peer_id_addr);
            }
            ble_hs_cfg.sm_bonding = 1;
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        case BLE_GAP_EVENT_SUBSCRIBE:
            if (ev->subscribe.attr_handle == s_evt_handle) {
                s_evt_sub = ev->subscribe.cur_notify;
                if (s_evt_sub) s_push_all = true;
            } else if (ev->subscribe.attr_handle == s_spk_handle) {
                s_spk_sub = ev->subscribe.cur_notify;
            }
            break;
        case BLE_GAP_EVENT_MTU:
            s_mtu = ev->mtu.value;
            if (s_mtu < phone::kMinAttMtu) {
                ESP_LOGW(TAG, "MTU %u is too small for audio (need %u)", s_mtu,
                         static_cast<unsigned>(phone::kMinAttMtu));
            }
            break;
        default:
            break;
    }
    return 0;
}

void on_sync() {
    if (ble_hs_util_ensure_addr(0) != 0 || ble_hs_id_infer_auto(0, &s_own_addr_type) != 0) {
        ESP_LOGE(TAG, "no Bluetooth address");
        return;
    }
    s_synced = true;
    advertise();
}

void on_reset(int reason) {
    ESP_LOGW(TAG, "host reset (%d)", reason);
    s_synced = false;
    on_link_down();
}

void host_task(void*) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}

// --- node -> phone ---------------------------------------------------------------------

void build_state(phone::NodeState& s) {
    s.self_id = radio::self_id();
    s.channel = radio::channel();
    s.flags = 0;
    if (audio::talking() || net_ctrl::ptt_active()) s.flags |= phone::kStateMicOpen;
    if (distress::active()) s.flags |= phone::kStateSos;
    if (audio::sending()) s.flags |= phone::kStateSending;
    if (audio::receiving()) s.flags |= phone::kStateReceiving;
    if (usb_headset::spk_ready() || usb_headset::mic_ready()) s.flags |= phone::kStateHeadset;
    s.voltage_mv = board_io::voltage_mv();
    s.sos_peer = distress::peer_id();
    board_io::copy_node_name(s.name, sizeof s.name);
}

void push_state(bool force) {
    static uint8_t last[phone::kStateLen];
    static bool have = false;
    phone::NodeState s;
    build_state(s);
    uint8_t out[phone::kStateLen];
    size_t n = phone::write_state(s, out, sizeof out);
    if (!force && have && memcmp(out, last, n) == 0) return;
    if (notify(s_evt_handle, out, n)) {
        memcpy(last, out, n);
        have = true;
    } else {
        have = false;
    }
}

void push_peers(uint32_t now) {
    static uint32_t sent_ids[kMaxPeers];
    static int sent_n = 0;
    phone::PeerInfo info[kMaxPeers];
    int n = 0;
    const uint32_t sos_peer = distress::peer_id();
    radio::peers_lock();
    for (const Peer* p = radio::peers().begin(); p != radio::peers().end() && n < kMaxPeers; ++p) {
        if (!p->used) continue;
        phone::PeerInfo& i = info[n++];
        i.id = p->id;
        i.flags = p->talking ? phone::kPeerTalking : 0;
        if (p->pinned) i.flags |= phone::kPeerPaired;
        i.rssi = p->rssi;
        i.hops = p->hops;
        uint32_t age = age_ms(now, p->last_ms) / 1000;
        i.age_s = static_cast<uint16_t>(age > 65535 ? 65535 : age);
        i.voltage_mv = p->voltage_mv;
        memcpy(i.name, p->name, sizeof i.name);
        i.name[sizeof i.name - 1] = 0;
    }
    radio::peers_unlock();
    xSemaphoreTake(s_pos_mtx, portMAX_DELAY);
    for (int k = 0; k < n; k++) {
        phone::PeerInfo& i = info[k];
        if (const auto* e = s_positions.find(i.id)) {
            i.flags |= phone::kPeerHasPos;
            i.fix.lat_e7 = e->pos.lat_e7;
            i.fix.lon_e7 = e->pos.lon_e7;
            i.fix.alt_m = e->pos.alt_m;
            i.fix.acc_m = e->pos.acc_m;
            i.fix.heading_cdeg = e->pos.heading_cdeg;
            i.pos_age_s = phone::PositionTable::age_s(*e, now);
            // SOS as last reported with the position; a peer silent for 30 s keeps the flag
            // on the phone only through the node's own distress state below.
            if ((e->pos.flags & kPosFlagSos) && age_ms(now, e->rx_ms) < 10000) i.flags |= phone::kPeerSos;
        }
        if (i.id == sos_peer) i.flags |= phone::kPeerSos;
    }
    xSemaphoreGive(s_pos_mtx);

    uint8_t out[phone::kMaxEventLen];
    for (int k = 0; k < sent_n; k++) {  // peers the table dropped since the last push
        bool still = false;
        for (int j = 0; j < n; j++) still = still || info[j].id == sent_ids[k];
        if (still) continue;
        notify(s_evt_handle, out, phone::write_peer_gone(sent_ids[k], out, sizeof out));
        xSemaphoreTake(s_pos_mtx, portMAX_DELAY);
        s_positions.forget(sent_ids[k]);
        xSemaphoreGive(s_pos_mtx);
    }
    sent_n = 0;
    for (int k = 0; k < n; k++) {
        if (notify(s_evt_handle, out, phone::write_peer(info[k], out, sizeof out))) {
            sent_ids[sent_n++] = info[k].id;
        }
    }
}

// Texts that arrived from the air go to the phone, oldest first. They wait in the log while
// no phone is linked.
void push_texts(uint32_t now) {
    for (int i = 0; i < 2; i++) {  // at most two per pass, to leave buffers for voice
        uint8_t out[phone::kMaxEventLen];
        xSemaphoreTake(s_txt_mtx, portMAX_DELAY);
        const phone::TextLog::Msg* m = s_texts.front();
        size_t n = 0;
        if (m) {
            uint32_t age = age_ms(now, m->rx_ms) / 1000;
            n = phone::write_text(m->sender, m->id, static_cast<uint16_t>(age > 65535 ? 65535 : age),
                                  m->text, m->len, out, sizeof out);
        }
        xSemaphoreGive(s_txt_mtx);
        if (!n) return;
        // Does not fit this link's MTU (never on an iPhone): drop it rather than block the rest.
        if (n + 3 <= s_mtu && !notify(s_evt_handle, out, n)) return;  // buffers full: next pass
        xSemaphoreTake(s_txt_mtx, portMAX_DELAY);
        s_texts.pop();
        xSemaphoreGive(s_txt_mtx);
    }
}

void broadcast_position(uint32_t now) {
    static uint32_t last = 0;
    const bool sos = distress::active();
    if (age_ms(now, last) < (sos ? kPosSosMs : kPosMs)) return;
    xSemaphoreTake(s_pos_mtx, portMAX_DELAY);
    bool valid = s_fix_valid;
    phone::Fix f = s_fix;
    uint32_t age = age_ms(now, s_fix_ms);
    xSemaphoreGive(s_pos_mtx);
    // Without a phone the fix goes stale: stop repeating it, except in an SOS, where the last
    // known place (with its age) is still worth sending.
    if (!valid || (!sos && age > kPosStaleMs)) return;
    last = now;
    PositionPayload p = phone::to_payload(radio::self_id(), f, sos, age);
    radio::send(MSG_POSITION, reinterpret_cast<const uint8_t*>(&p), sizeof p);
}

}  // namespace

void start() {
    s_mic_mtx = xSemaphoreCreateMutex();
    s_pos_mtx = xSemaphoreCreateMutex();
    s_txt_mtx = xSemaphoreCreateMutex();
    if (nimble_port_init() != ESP_OK) {
        ESP_LOGE(TAG, "Bluetooth did not start: no phone link (the radio still works)");
        return;
    }
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;  // no screen, no keys: "Just Works"
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_gatts_count_cfg(kSvcs) != 0 || ble_gatts_add_svcs(kSvcs) != 0) {
        ESP_LOGE(TAG, "GATT service not registered");
        return;
    }
    ble_store_config_init();
    nimble_port_freertos_init(host_task);
    ESP_LOGI(TAG, "phone link ready (%d phone(s) bonded)", bond_count());
}

void tick(uint32_t now) {
    if (s_pair_open && age_ms(now, s_pair_until_ms) > 0) s_pair_open = false;

    // The app holds PTT but its audio stopped (app suspended, out of BLE range): let go.
    if (s_phone_ptt && age_ms(now, s_last_mic_ms) > kPttAudioTimeoutMs) {
        ESP_LOGW(TAG, "PTT held without audio, released");
        release_phone_ptt();
    }
    broadcast_position(now);
    send_texts(now);

    if (!s_secure || !s_evt_sub) return;
    push_texts(now);
    static uint32_t last_push = 0, last_state = 0;
    bool all = s_push_all || age_ms(now, last_push) >= kPushMs;
    if (all) {
        s_push_all = false;
        last_push = now;
        last_state = now;
        push_state(true);
        push_peers(now);
    } else if (age_ms(now, last_state) >= 100) {  // changes (talking, receiving) within 0.1 s
        last_state = now;
        push_state(false);
    }
}

bool connected() { return s_secure; }

void open_pairing() {
    s_pair_until_ms = now_ms() + kPairWindowMs;
    s_pair_open = true;
    ESP_LOGI(TAG, "phone pairing open for %lu s", static_cast<unsigned long>(kPairWindowMs / 1000));
}

void forget_phones() {
    uint16_t conn = s_conn;
    if (conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    ble_store_clear();
    ESP_LOGI(TAG, "all phone bonds deleted");
}

void print_status() {
    printf("phone link: %s, %d bonded, pairing %s, MTU %u, events %s, speaker %s\n",
           s_secure ? "connected" : (s_conn != BLE_HS_CONN_HANDLE_NONE ? "connecting" : (s_synced ? "advertising" : "off")),
           bond_count(), pairing_allowed() ? "open" : "closed (3x BOOT or `ble pair`)",
           s_mtu, s_evt_sub ? "on" : "off", s_spk_sub ? "on" : "off");
    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    uint32_t dropped = s_mic.dropped(), under = s_mic.underruns();
    xSemaphoreGive(s_mic_mtx);
    printf("  phone audio: mic frames %lu (bad %lu, dropped samples %lu, restarts %lu), speaker frames %lu (not sent %lu)\n",
           (unsigned long)s_mic_frames, (unsigned long)s_mic_bad, (unsigned long)dropped,
           (unsigned long)under, (unsigned long)s_spk_frames, (unsigned long)s_spk_fail);
    xSemaphoreTake(s_txt_mtx, portMAX_DELAY);
    printf("  texts: sent %lu (refused, outbox full: %lu), received %lu, waiting for the phone %d (dropped %lu)\n",
           (unsigned long)s_text_tx, (unsigned long)s_text_full, (unsigned long)s_text_rx, s_texts.waiting(),
           (unsigned long)s_texts.dropped());
    xSemaphoreGive(s_txt_mtx);
    xSemaphoreTake(s_pos_mtx, portMAX_DELAY);
    if (s_fix_valid) {
        printf("  own position: %.6f, %.6f (+-%u m, %lu s old)\n", s_fix.lat_e7 / 1e7, s_fix.lon_e7 / 1e7,
               s_fix.acc_m, (unsigned long)(age_ms(now_ms(), s_fix_ms) / 1000));
    } else {
        printf("  own position: none (the phone has not sent a fix)\n");
    }
    xSemaphoreGive(s_pos_mtx);
}

void on_position(const radio::Rx& rx) {
    if (rx.len < sizeof(PositionPayload)) return;
    PositionPayload p;
    memcpy(&p, rx.plain, sizeof p);
    if (p.sender != rx.hdr.sender) return;  // must match the authenticated header
    xSemaphoreTake(s_pos_mtx, portMAX_DELAY);
    s_positions.put(p, now_ms());
    xSemaphoreGive(s_pos_mtx);
}

void on_text(const radio::Rx& rx) {
    uint32_t sender, id;
    const uint8_t* text;
    size_t len;
    if (!phone::read_text_payload(rx.plain, rx.len, sender, id, text, len)) return;
    if (sender != rx.hdr.sender) return;  // must match the authenticated header
    xSemaphoreTake(s_txt_mtx, portMAX_DELAY);
    bool fresh = s_texts.add(sender, id, text, len, now_ms());
    if (fresh) s_text_rx++;
    xSemaphoreGive(s_txt_mtx);
    if (fresh) {  // two short high beeps: "message", also for a node whose phone is away
        audio::tone(1319, 20, 250);
        audio::tone(0, 30);
        audio::tone(1319, 20, 250);
    }
}

void on_pong(uint32_t id, uint32_t rtt_ms, int8_t rssi, uint8_t hops) {
    if (!s_secure || !s_evt_sub) return;
    uint8_t out[9];
    size_t n = phone::write_pong(id, static_cast<uint16_t>(rtt_ms > 65535 ? 65535 : rtt_ms), rssi, hops,
                                 out, sizeof out);
    notify(s_evt_handle, out, n);
}

bool mic_ready() { return s_secure; }

wt::StreamFormat mic_format() {
    wt::StreamFormat f;
    f.channels = 1;
    f.subframe_bytes = 2;
    f.bits = 16;
    f.rate = kVoiceRate;
    return f;
}

size_t mic_read(uint8_t* buf, size_t max, uint32_t) {
    constexpr size_t kBytes = phone::MicBuffer::kChunk * sizeof(int16_t);
    if (max < kBytes) return 0;
    static TickType_t wake = 0;
    TickType_t now = xTaskGetTickCount();
    if (wake == 0 || now - wake > pdMS_TO_TICKS(100)) wake = now;  // first call, or we fell behind
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(10));
    int16_t pcm[phone::MicBuffer::kChunk];
    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    s_mic.pull(pcm);
    xSemaphoreGive(s_mic_mtx);
    memcpy(buf, pcm, kBytes);
    return kBytes;
}

bool spk_ready() { return s_secure && s_spk_sub && s_mtu >= phone::kMinAttMtu; }

void spk_frame(const int16_t* pcm) {
    static AdpcmState enc;
    static uint8_t seq = 0;
    static int hang = 0;
    static TickType_t wake = 0;
    bool sound = false;
    for (size_t i = 0; i < kFrameSamples && !sound; i++) sound = pcm[i] > 1 || pcm[i] < -1;
    if (sound) hang = kSpkHangFrames;
    if (sound || hang > 0) {
        if (!sound) hang--;
        AdpcmState before = enc;
        uint8_t data[kAdpcmBytes], msg[phone::kAudioMsgLen];
        adpcm_encode(pcm, kFrameSamples, data, enc);
        size_t n = phone::write_audio(seq++, before, data, msg, sizeof msg);
        if (notify(s_spk_handle, msg, n)) s_spk_frames++;
        else s_spk_fail++;
    } else {
        enc = AdpcmState();  // next sound starts from a clean state
    }
    TickType_t now = xTaskGetTickCount();
    if (wake == 0 || now - wake > pdMS_TO_TICKS(200)) wake = now;
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(kFrameMs));
}

}  // namespace ble_link

#else  // no Bluetooth in this build

namespace ble_link {
void start() {}
void tick(uint32_t) {}
bool connected() { return false; }
void open_pairing() {}
void forget_phones() {}
void print_status() { printf("phone link: not built in (CONFIG_BT_NIMBLE_ENABLED)\n"); }
void on_position(const radio::Rx&) {}
void on_text(const radio::Rx&) {}
void on_pong(uint32_t, uint32_t, int8_t, uint8_t) {}
bool mic_ready() { return false; }
wt::StreamFormat mic_format() { return wt::StreamFormat(); }
size_t mic_read(uint8_t*, size_t, uint32_t) { return 0; }
bool spk_ready() { return false; }
void spk_frame(const int16_t*) {}
}  // namespace ble_link

#endif
