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

constexpr int kMaxPhones = phone::kMaxPhones;
static_assert(kMaxPhones <= CONFIG_BT_NIMBLE_MAX_CONNECTIONS, "raise CONFIG_BT_NIMBLE_MAX_CONNECTIONS");
constexpr uint32_t kPairWindowMs = 120000;
constexpr uint32_t kPushMs = 5000;            // full STATE, PEER and MEMBER refresh; changes go at once
constexpr int      kPushPerTick = 8;          // events per phone per 10 ms pass
const phone::BeaconPolicy kBeacon;            // when each member goes on air (phone_link.hpp)
constexpr uint32_t kTextHoldMs = 10000;       // a text waits this long at most for voice to end
constexpr uint32_t kFixStaleMs = 120000;      // a fix this old is no longer sent (unless SOS)
constexpr uint32_t kMemberGoneMs = 120000;    // forget a remote member not announced this long
constexpr uint32_t kPttAudioTimeoutMs = 1500; // phone holds PTT but sends no audio: release
constexpr int      kSpkHangFrames = 3;        // silent frames still sent after sound ends
constexpr int      kTextSends = 3;            // each text goes on air this often (no ACK on broadcast)
constexpr int      kPingSends = 2;            // a ping: twice is enough, the answer confirms it
constexpr uint32_t kTextRepeatMs[kTextSends] = {0, 400, 1200};
constexpr int      kTextOutbox = 4;

uint8_t  s_own_addr_type = 0;
uint16_t s_evt_handle = 0, s_spk_handle = 0;
volatile bool s_synced = false;
volatile bool s_open = false;   // the rest of the firmware is up: phones may connect
volatile uint32_t s_pair_until_ms = 0;
volatile bool s_pair_open = false;

// One phone = one member of the group.
struct Phone {
    // Link. Written by the NimBLE host task, read by others (single words).
    volatile uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
    volatile bool secure = false;     // encrypted with a bonded phone
    volatile bool evt_sub = false, spk_sub = false;
    volatile bool hello = false;      // the phone said who it is
    volatile uint16_t mtu = 23;
    volatile int push_pos = -1;       // next event of the periodic refresh, -1 = not refreshing
    // The member. Guarded by s_mtx.
    uint32_t member = 0;
    char     name[12] = {};
    bool     sos = false;
    bool     ghost = false;           // phone gone while its SOS is on: keep announcing it
    uint32_t gone_ms = 0;
    phone::Fix fix;
    bool     fix_valid = false;
    uint32_t fix_ms = 0;
    uint32_t beacon_ms = 0;
    bool     beacon_now = false;
    phone::Fix beacon_fix;            // what the last announcement carried
    bool     beacon_had_fix = false;
    uint32_t text_cursor = 0;
    // Main loop only.
    uint8_t  last_state[phone::kStateLen] = {};
    bool     have_state = false;
    uint32_t state_ms = 0, push_ms = 0;
    // Speaker task only.
    AdpcmState spk_enc;
    uint8_t  spk_seq = 0;
    int      spk_hang = 0;

    bool linked() const { return conn != BLE_HS_CONN_HANDLE_NONE && secure; }
    bool ready() const { return linked() && evt_sub && hello; }  // events may be sent
    bool listening() const { return linked() && spk_sub && mtu >= phone::kAudioMsgLen + 3; }
};
Phone s_ph[kMaxPhones];
// Which phone holds the node's microphone (PTT, or the hot mic of its SOS). -1: none.
volatile int s_talker = -1;
volatile uint32_t s_last_mic_ms = 0;
volatile bool s_sos_changing = false;  // host task is between "flag set" and "distress toggled"

// Guards the member fields of s_ph, the member table, texts and the gone queue. Leaf lock.
SemaphoreHandle_t s_mtx = nullptr;
phone::MemberTable s_members;   // people on other nodes
phone::TextLog s_texts;
struct TextOut {
    bool     used = false;
    int      sent = 0;
    int      sends = kTextSends;
    uint32_t t0_ms = 0;
    uint8_t  len = 0;                       // of the whole MSG_TEXT payload
    uint8_t  payload[kTextHdr + kMaxTextBytes];
};
TextOut s_text_out[kTextOutbox];
uint32_t s_text_tx = 0, s_text_rx = 0, s_text_full = 0;
struct Gone { uint8_t type; uint32_t id; };  // EVT_PEER_GONE / EVT_MEMBER_GONE waiting to be sent
Gone s_gone[12];
int s_gone_n = 0;

// Phone audio. Guarded by s_mic_mtx.
SemaphoreHandle_t s_mic_mtx = nullptr;
phone::MicBuffer s_mic;       // the talker's voice, for the voice path
phone::MicBuffer s_monitor;   // the same voice again, for the other phones on this node
uint32_t s_mic_frames = 0, s_mic_bad = 0, s_spk_frames = 0, s_spk_fail = 0;

uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }
void lock() { xSemaphoreTake(s_mtx, portMAX_DELAY); }
void unlock() { xSemaphoreGive(s_mtx); }

int slot_of(uint16_t conn) {
    for (int i = 0; i < kMaxPhones; i++)
        if (s_ph[i].conn == conn) return i;
    return -1;
}

int listeners() {
    int n = 0;
    for (const auto& p : s_ph) n += p.listening() ? 1 : 0;
    return n;
}

int bond_count() {
    int n = 0;
    ble_store_util_count(BLE_STORE_OBJ_TYPE_PEER_SEC, &n);
    return n;
}

bool pairing_allowed() {
    return bond_count() == 0 || (s_pair_open && age_ms(now_ms(), s_pair_until_ms) == 0);
}

bool notify(const Phone& p, uint16_t handle, const uint8_t* data, size_t len) {
    uint16_t conn = p.conn;
    if (conn == BLE_HS_CONN_HANDLE_NONE || !p.secure || len == 0) return false;
    struct os_mbuf* om = ble_hs_mbuf_from_flat(data, static_cast<uint16_t>(len));
    if (!om) return false;
    return ble_gatts_notify_custom(conn, handle, om) == 0;  // consumes om either way
}

void queue_gone(uint8_t type, uint32_t id) {  // caller holds s_mtx
    if (s_gone_n < static_cast<int>(sizeof s_gone / sizeof s_gone[0])) s_gone[s_gone_n++] = {type, id};
}

void refresh_all() {
    for (auto& p : s_ph)
        if (p.push_pos < 0) p.push_pos = 0;
}

// --- who holds the microphone ----------------------------------------------------------

void clear_mic() {
    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    s_mic.reset();
    s_monitor.reset();
    xSemaphoreGive(s_mic_mtx);
}

void announce(int i) {
    lock();
    s_ph[i].beacon_now = true;
    unlock();
}

// Phone i lets go of PTT (or lost it).
void release_talk(int i) {
    if (s_talker != i) return;
    s_talker = -1;
    clear_mic();
    if (!distress::active() && net_ctrl::ptt_active()) {
        net_ctrl::set_ptt_active(false);
        net_ctrl::broadcast_state();
        audio::tone(587, 25, 300);
        audio::tone(0, 10);
        audio::tone(880, 35, 300);
    }
    // No member announcement here: the node's own "stopped talking" packet already tells
    // everyone, and one packet less per over is air time for the next talker.
    refresh_all();
}

void request_talk(int i) {
    // One talker per node: the others see "busy" in their STATE. An SOS (hot mic) or the
    // node's own talk button also keeps the microphone. With a USB headset plugged in, a phone
    // can still talk: the node takes the phone's microphone for that over.
    if (s_talker != -1 || distress::active() || net_ctrl::ptt_active()) return;
    clear_mic();
    s_talker = i;
    s_last_mic_ms = now_ms();
    net_ctrl::set_ptt_active(true);
    net_ctrl::broadcast_state();
    audio::tone(880, 25, 350);
    announce(i);
    refresh_all();
}

// The connected phone whose SOS is on (lowest slot), -1 if none.
int sos_phone() {
    int found = -1;
    lock();
    for (int i = 0; i < kMaxPhones && found < 0; i++)
        if (s_ph[i].sos && !s_ph[i].ghost && s_ph[i].linked()) found = i;
    unlock();
    return found;
}

bool any_sos() {
    bool any = false;
    lock();
    for (const auto& p : s_ph) any = any || p.sos;
    unlock();
    return any;
}

void set_sos(int i, bool on) {
    s_sos_changing = true;
    lock();
    s_ph[i].sos = on;
    s_ph[i].beacon_now = true;
    unlock();
    if (on) {
        // The SOS takes the microphone from whoever was talking: its hot mic is the point.
        if (s_talker != -1 && s_talker != i && net_ctrl::ptt_active()) net_ctrl::set_ptt_active(false);
        clear_mic();
        if (!distress::active()) distress::toggle();
        s_talker = i;
        s_last_mic_ms = now_ms();
    } else {
        int next = sos_phone();
        if (next >= 0) {
            s_talker = next;       // another member on this node is still in distress
        } else {
            if (s_talker == i) s_talker = -1;
            // Nobody linked is in distress any more. A member who left with the SOS on
            // (ghost) keeps the node's alert going.
            if (!any_sos() && distress::active()) distress::toggle();
        }
        clear_mic();
    }
    s_sos_changing = false;
    refresh_all();
}

// --- phone -> node ---------------------------------------------------------------------

void queue_text(uint32_t member, const phone::Command& c) {
    lock();
    TextOut* slot = nullptr;
    for (auto& o : s_text_out)
        if (!o.used) { slot = &o; break; }
    if (slot) {
        slot->len = static_cast<uint8_t>(phone::write_text_payload(radio::self_id(), member, c.msg_id, c.text,
                                                                  c.text_len, slot->payload, sizeof slot->payload));
        slot->used = slot->len != 0;
        slot->sent = 0;
        uint32_t ping_target;
        slot->sends = phone::is_ping(c.text, c.text_len, ping_target) ? kPingSends : kTextSends;
        slot->t0_ms = now_ms();
        if (slot->used) {
            s_text_tx++;
            // The other phones on this node read it from the log, like a message from the air.
            s_texts.add(radio::self_id(), member, c.msg_id, c.text, c.text_len, now_ms());
        }
    } else {
        s_text_full++;  // four messages within 1.2 s: a phone is flooding
    }
    unlock();
}

void on_hello(int i, const phone::Command& c) {
    Phone& p = s_ph[i];
    bool restored_sos = false;
    lock();
    // The same person back after a drop: take over what the node kept for them.
    for (int j = 0; j < kMaxPhones; j++) {
        Phone& g = s_ph[j];
        if (j == i || g.member != c.member) continue;
        if (g.ghost) {
            restored_sos = g.sos;
            p.fix = g.fix;
            p.fix_valid = g.fix_valid;
            p.fix_ms = g.fix_ms;
        }
        if (g.conn == BLE_HS_CONN_HANDLE_NONE) {
            g.member = 0;
            g.sos = false;
            g.ghost = false;
        }
    }
    const bool renamed = p.member == c.member && strncmp(p.name, c.name, sizeof p.name) != 0;
    if (p.member != c.member) {
        p.text_cursor = 0;  // a new phone gets the messages the node kept
        // This slot may have belonged to a member who left in distress: their SOS and position
        // are not this person's. (The node's alert stays on until somebody cancels it.)
        if (p.member) queue_gone(phone::EVT_MEMBER_GONE, p.member);
        p.sos = false;
        if (!restored_sos) p.fix_valid = false;
    }
    p.member = c.member;
    memcpy(p.name, c.name, sizeof p.name);
    p.sos = p.sos || restored_sos;
    p.beacon_now = true;
    s_members.forget(c.member);  // they were on another node a moment ago
    unlock();
    p.hello = true;
    if (restored_sos && s_talker == -1) s_talker = i;
    ESP_LOGI(TAG, "phone %d is %s (%08lx), link version %u%s", i, c.name, (unsigned long)c.member, c.version,
             renamed ? ", renamed" : "");
    refresh_all();
}

void handle_command(int i, const phone::Command& c) {
    Phone& p = s_ph[i];
    if (c.type == phone::CMD_HELLO) {
        on_hello(i, c);
        return;
    }
    if (!p.hello) return;  // must say who it is first
    switch (c.type) {
        case phone::CMD_PTT:
            if (c.on) request_talk(i);
            else if (!distress::active()) release_talk(i);
            break;
        case phone::CMD_POSITION:
            lock();
            p.fix = c.fix;
            p.fix_valid = true;
            p.fix_ms = now_ms();
            unlock();
            return;
        case phone::CMD_SOS: {
            lock();
            bool mine = p.sos;
            unlock();
            if (c.on != mine) {
                set_sos(i, c.on);
            } else if (!c.on && distress::active() && !any_sos()) {
                distress::toggle();  // SOS started with the node's button: any member may cancel it
            }
            break;
        }
        case phone::CMD_PING:
            net_ctrl::send_ping();
            break;
        case phone::CMD_SET_NAME:
            board_io::set_node_name(c.name);
            net_ctrl::broadcast_state();
            break;
        case phone::CMD_TEXT:
            lock();
            {
                uint32_t member = p.member;
                unlock();
                queue_text(member, c);
            }
            return;
        default:
            break;
    }
    refresh_all();  // show the result at once
}

int on_access(uint16_t conn, uint16_t, struct ble_gatt_access_ctxt* ctxt, void* arg) {
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    const int i = slot_of(conn);
    if (i < 0 || !s_ph[i].secure) return BLE_ATT_ERR_INSUFFICIENT_ENC;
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
        handle_command(i, c);
        return 0;
    }
    if (i != s_talker) return 0;  // only the phone holding the mic is heard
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

int free_slot() {
    int found = -1;
    lock();
    for (int i = 0; i < kMaxPhones && found < 0; i++)
        if (s_ph[i].conn == BLE_HS_CONN_HANDLE_NONE && !s_ph[i].ghost) found = i;
    // All slots taken, one by a member who left in distress: a phone that connects now is
    // either that member coming back or somebody who can help. Let it in.
    for (int i = 0; i < kMaxPhones && found < 0; i++)
        if (s_ph[i].conn == BLE_HS_CONN_HANDLE_NONE) found = i;
    unlock();
    return found;
}

void advertise();
}  // namespace
bool phone_talking() { return s_talker != -1; }
void audio_counts(uint32_t& mic, uint32_t& bad, uint32_t& spk, uint32_t& fail, uint32_t& mic_gaps) {
    mic = s_mic_frames;
    bad = s_mic_bad;
    spk = s_spk_frames;
    fail = s_spk_fail;
    mic_gaps = s_mic.underruns();
}
namespace {
void advertise() {
    if (!s_synced || !s_open || ble_gap_adv_active() || free_slot() < 0) return;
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

void on_link_down(int i) {
    Phone& p = s_ph[i];
    const bool was_talker = s_talker == i;
    p.conn = BLE_HS_CONN_HANDLE_NONE;
    p.secure = false;
    p.evt_sub = false;
    p.spk_sub = false;
    p.hello = false;
    p.mtu = 23;
    p.push_pos = -1;
    lock();
    if (p.sos) {
        // Out of Bluetooth range, battery dead, phone broken in the fall: the SOS stays on and
        // the node keeps announcing the last known position.
        p.ghost = true;
        p.gone_ms = now_ms();
    } else {
        if (p.member) queue_gone(phone::EVT_MEMBER_GONE, p.member);
        p.member = 0;
        p.name[0] = 0;
        p.fix_valid = false;
    }
    unlock();
    if (was_talker) {
        if (distress::active()) {
            int next = sos_phone();
            s_talker = next;
            clear_mic();
        } else {
            release_talk(i);
        }
    }
    refresh_all();
}

int on_gap(struct ble_gap_event* ev, void*) {
    struct ble_gap_conn_desc d;
    switch (ev->type) {
        case BLE_GAP_EVENT_CONNECT: {
            if (ev->connect.status != 0) {
                advertise();
                break;
            }
            int i = free_slot();
            if (i < 0) {
                ble_gap_terminate(ev->connect.conn_handle, BLE_ERR_CONN_LIMIT);
                break;
            }
            lock();
            if (s_ph[i].ghost) {  // slot of a member who left in distress: see free_slot()
                s_ph[i].ghost = false;
                // their SOS flag stays until this phone says who it is (on_hello) or cancels
            }
            unlock();
            s_ph[i].secure = false;
            s_ph[i].hello = false;
            s_ph[i].conn = ev->connect.conn_handle;
            // New bonds only inside the pairing window: outside it this pairing would end
            // unbonded, and ENC_CHANGE below drops the link.
            ble_hs_cfg.sm_bonding = pairing_allowed() ? 1 : 0;
            ble_gap_security_initiate(ev->connect.conn_handle);
            advertise();  // room for another phone?
            break;
        }
        case BLE_GAP_EVENT_DISCONNECT: {
            int i = slot_of(ev->disconnect.conn.conn_handle);
            ESP_LOGI(TAG, "phone %d disconnected (reason %d)", i, ev->disconnect.reason);
            if (i >= 0) on_link_down(i);
            advertise();
            break;
        }
        case BLE_GAP_EVENT_ADV_COMPLETE:
            advertise();
            break;
        case BLE_GAP_EVENT_ENC_CHANGE: {
            int i = slot_of(ev->enc_change.conn_handle);
            if (i < 0 || ble_gap_conn_find(ev->enc_change.conn_handle, &d) != 0) break;
            const bool ok = ev->enc_change.status == 0 && d.sec_state.encrypted && d.sec_state.bonded;
            if (!ok) {
                ESP_LOGW(TAG, "phone refused: %s", ev->enc_change.status != 0
                                                       ? "encryption failed"
                                                       : "not bonded and the pairing window is closed");
                if (d.sec_state.encrypted && !d.sec_state.bonded) ble_store_util_delete_peer(&d.peer_id_addr);
                ble_gap_terminate(ev->enc_change.conn_handle, BLE_ERR_AUTH_FAIL);
                break;
            }
            s_ph[i].secure = true;
            s_ph[i].mtu = ble_att_mtu(ev->enc_change.conn_handle);
            // 15-30 ms: two connection events per 40 ms voice frame. iOS accepts this range.
            struct ble_gap_upd_params up = {};
            up.itvl_min = 12;
            up.itvl_max = 24;
            up.latency = 0;
            up.supervision_timeout = 400;
            ble_gap_update_params(ev->enc_change.conn_handle, &up);
            ESP_LOGI(TAG, "phone %d linked (encrypted, bonded)", i);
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
        case BLE_GAP_EVENT_SUBSCRIBE: {
            int i = slot_of(ev->subscribe.conn_handle);
            if (i < 0) break;
            if (ev->subscribe.attr_handle == s_evt_handle) {
                s_ph[i].evt_sub = ev->subscribe.cur_notify;
                if (s_ph[i].evt_sub && s_ph[i].push_pos < 0) s_ph[i].push_pos = 0;
            } else if (ev->subscribe.attr_handle == s_spk_handle) {
                s_ph[i].spk_sub = ev->subscribe.cur_notify;
            }
            break;
        }
        case BLE_GAP_EVENT_MTU: {
            int i = slot_of(ev->mtu.conn_handle);
            if (i < 0) break;
            s_ph[i].mtu = ev->mtu.value;
            if (ev->mtu.value < phone::kMinAttMtu) {
                ESP_LOGW(TAG, "MTU %u: long text messages will not reach this phone (need %u)", ev->mtu.value,
                         static_cast<unsigned>(phone::kMinAttMtu));
            }
            break;
        }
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
    for (int i = 0; i < kMaxPhones; i++)
        if (s_ph[i].conn != BLE_HS_CONN_HANDLE_NONE) on_link_down(i);
}

void host_task(void*) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}

// --- node -> phone ---------------------------------------------------------------------

size_t build_state(int i, uint8_t out[phone::kStateLen]) {
    phone::NodeState s;
    s.self_id = radio::self_id();
    s.channel = radio::channel();
    const bool mic_open = audio::talking() || net_ctrl::ptt_active();
    const bool headset = usb_headset::spk_ready() || usb_headset::mic_ready();
    const int talker = s_talker;
    lock();
    const bool my_sos = s_ph[i].sos;
    unlock();
    if (mic_open && talker == i) s.flags |= phone::kStateMicOpen;
    if (my_sos) s.flags |= phone::kStateSos;
    if (audio::sending()) s.flags |= phone::kStateSending;
    if (audio::receiving()) s.flags |= phone::kStateReceiving;
    if (headset) s.flags |= phone::kStateHeadset;
    if (mic_open && talker != i) s.flags |= phone::kStateBusy;
    if (distress::active()) s.flags |= phone::kStateNodeSos;
    s.voltage_mv = board_io::voltage_mv();
    s.sos_peer = distress::peer_id();
    board_io::copy_node_name(s.name, sizeof s.name);
    return phone::write_state(s, out, phone::kStateLen);
}

void push_state(int i, bool force) {
    Phone& p = s_ph[i];
    uint8_t out[phone::kStateLen];
    size_t n = build_state(i, out);
    if (!force && p.have_state && memcmp(out, p.last_state, n) == 0) return;
    p.have_state = notify(p, s_evt_handle, out, n);
    if (p.have_state) memcpy(p.last_state, out, n);
}

// Everything the periodic refresh sends, built once per pass and shared by the phones.
struct Refresh {
    phone::PeerInfo peer[kMaxPeers];
    int peers = 0;
    phone::MemberInfo member[phone::MemberTable::kCap + kMaxPhones];
    int local_slot[phone::MemberTable::kCap + kMaxPhones];  // phone slot for local members, else -1
    int members = 0;
};
Refresh s_refresh;  // main loop only

void build_refresh(uint32_t now) {
    Refresh& r = s_refresh;
    r.peers = r.members = 0;
    const uint32_t sos_peer = distress::peer_id();
    radio::peers_lock();
    for (const Peer* p = radio::peers().begin(); p != radio::peers().end() && r.peers < kMaxPeers; ++p) {
        if (!p->used) continue;
        phone::PeerInfo& i = r.peer[r.peers++];
        i = phone::PeerInfo();
        i.id = p->id;
        if (p->talking) i.flags |= phone::kPeerTalking;
        if (p->pinned) i.flags |= phone::kPeerPaired;
        if (p->id == sos_peer) i.flags |= phone::kPeerSos;
        i.rssi = p->rssi;
        i.hops = p->hops;
        i.relay = p->relay_id;
        uint32_t age = age_ms(now, p->last_ms) / 1000;
        i.age_s = static_cast<uint16_t>(age > 65535 ? 65535 : age);
        i.voltage_mv = p->voltage_mv;
        memcpy(i.name, p->name, sizeof i.name);
        i.name[sizeof i.name - 1] = 0;
    }
    radio::peers_unlock();

    const int talker = s_talker;
    const uint32_t self = radio::self_id();
    lock();
    uint32_t gone[4];
    int n = s_members.prune(now, kMemberGoneMs, gone, 4);
    for (int k = 0; k < n; k++) queue_gone(phone::EVT_MEMBER_GONE, gone[k]);
    for (const auto* e = s_members.begin(); e != s_members.end(); ++e) {
        if (!e->used) continue;
        phone::MemberInfo& m = r.member[r.members];
        r.local_slot[r.members++] = -1;
        m = phone::MemberInfo();
        m.node = e->m.sender;
        m.member = e->m.member;
        if (e->m.flags & kMemberTalking) m.flags |= phone::kMemberEvtTalking;
        if (e->m.flags & kMemberSos) m.flags |= phone::kMemberEvtSos;
        uint32_t age = age_ms(now, e->rx_ms) / 1000;
        m.age_s = static_cast<uint16_t>(age > 65535 ? 65535 : age);
        memcpy(m.name, e->m.name, sizeof m.name);
        if (e->m.flags & kMemberFix) {
            m.flags |= phone::kMemberEvtFix;
            m.fix.lat_e7 = e->m.lat_e7;
            m.fix.lon_e7 = e->m.lon_e7;
            m.fix.alt_m = e->m.alt_m;
            m.fix.acc_m = e->m.acc_m;
            m.fix.heading_cdeg = e->m.heading_cdeg;
            m.pos_age_s = phone::MemberTable::fix_age_s(*e, now);
        }
    }
    // The people on this node, for each other.
    for (int j = 0; j < kMaxPhones; j++) {
        const Phone& p = s_ph[j];
        if (!p.member || !(p.hello || p.ghost)) continue;
        phone::MemberInfo& m = r.member[r.members];
        r.local_slot[r.members++] = j;
        m = phone::MemberInfo();
        m.node = self;
        m.member = p.member;
        m.flags = phone::kMemberEvtLocal;
        if (talker == j) m.flags |= phone::kMemberEvtTalking;
        if (p.sos) m.flags |= phone::kMemberEvtSos;
        if (p.ghost) {
            uint32_t age = age_ms(now, p.gone_ms) / 1000;
            m.age_s = static_cast<uint16_t>(age > 65535 ? 65535 : age);
        }
        memcpy(m.name, p.name, sizeof m.name);
        if (p.fix_valid) {
            m.flags |= phone::kMemberEvtFix;
            m.fix = p.fix;
            uint32_t age = age_ms(now, p.fix_ms) / 1000;
            m.pos_age_s = static_cast<uint16_t>(age > 65535 ? 65535 : age);
        }
    }
    unlock();
}

// Sends the next few events of phone i's refresh: its state, every node, every person.
void push_refresh(int i) {
    Phone& p = s_ph[i];
    const Refresh& r = s_refresh;
    uint8_t out[phone::kMemberFixLen];
    for (int k = 0; k < kPushPerTick; k++) {
        int pos = p.push_pos;
        if (pos < 0) return;
        bool ok = true;
        if (pos == 0) {
            push_state(i, true);
            ok = p.have_state;
        } else if (pos <= r.peers) {
            ok = notify(p, s_evt_handle, out, phone::write_peer(r.peer[pos - 1], out, sizeof out));
        } else if (pos <= r.peers + r.members) {
            int m = pos - 1 - r.peers;
            if (r.local_slot[m] != i) {  // not the phone's own member
                ok = notify(p, s_evt_handle, out, phone::write_member(r.member[m], out, sizeof out));
            }
        } else {
            p.push_pos = -1;
            return;
        }
        if (!ok) return;  // buffers full: go on at the next pass
        p.push_pos = pos + 1;
    }
}

// Nodes the peer table dropped since the last pass.
void track_gone_peers() {
    static uint32_t known[kMaxPeers];
    static int known_n = 0;
    const Refresh& r = s_refresh;
    lock();
    for (int k = 0; k < known_n; k++) {
        bool still = false;
        for (int j = 0; j < r.peers; j++) still = still || r.peer[j].id == known[k];
        if (!still) queue_gone(phone::EVT_PEER_GONE, known[k]);
    }
    unlock();
    known_n = r.peers;
    for (int j = 0; j < r.peers; j++) known[j] = r.peer[j].id;
}

void flush_gone() {
    Gone q[sizeof s_gone / sizeof s_gone[0]];
    lock();
    int n = s_gone_n;
    memcpy(q, s_gone, sizeof q);
    s_gone_n = 0;
    unlock();
    uint8_t out[5];
    for (int k = 0; k < n; k++) {
        size_t len = q[k].type == phone::EVT_PEER_GONE ? phone::write_peer_gone(q[k].id, out, sizeof out)
                                                       : phone::write_member_gone(q[k].id, out, sizeof out);
        // Best effort: a phone that misses it sees the entry age out by itself.
        for (auto& p : s_ph)
            if (p.ready()) notify(p, s_evt_handle, out, len);
    }
}

// Main loop: (re)send queued texts at their times.
void send_texts(uint32_t now) {
    uint8_t payload[kTextHdr + kMaxTextBytes];
    // Words can wait a few seconds for a gap; a voice packet lost to them cannot be re-said.
    const bool voice = audio::sending() || audio::receiving();
    for (auto& o : s_text_out) {
        size_t len = 0;
        lock();
        if (o.used && voice && o.sent == 0 && age_ms(now, o.t0_ms) < kTextHoldMs) {
            // not started yet: wait for the channel
        } else if (o.used && voice && o.sent > 0 && age_ms(now, o.t0_ms) < kTextHoldMs) {
            o.t0_ms = now - kTextRepeatMs[o.sent] + 300;  // repeats also wait, then resume
        } else if (o.used && age_ms(now, o.t0_ms) >= kTextRepeatMs[o.sent]) {
            len = o.len;
            memcpy(payload, o.payload, len);
            if (++o.sent >= o.sends) o.used = false;
        }
        unlock();
        if (len) radio::send(MSG_TEXT, payload, len);
    }
}

// Kept texts go to phone i, oldest first, each once (not the member's own).
void push_texts(int i, uint32_t now) {
    Phone& p = s_ph[i];
    for (int k = 0; k < 2; k++) {  // at most two per pass, to leave buffers for voice
        uint8_t out[phone::kMaxEventLen];
        size_t n = 0;
        uint32_t serial = 0;
        bool own = false;
        lock();
        if (const phone::TextLog::Msg* m = s_texts.next_after(p.text_cursor)) {
            serial = m->serial;
            uint32_t ping_target;
            // not the member's own message, and a ping only for the person it names
            own = m->member == p.member || (phone::is_ping(m->text, m->len, ping_target) && ping_target != p.member);
            uint32_t age = age_ms(now, m->rx_ms) / 1000;
            n = phone::write_text(m->sender, m->member, m->id, static_cast<uint16_t>(age > 65535 ? 65535 : age),
                                  m->text, m->len, out, sizeof out);
        }
        unlock();
        if (!serial) return;
        // Too long for this link's MTU (never on an iPhone): skip it rather than block the rest.
        if (!own && n + 3 <= p.mtu && !notify(p, s_evt_handle, out, n)) return;  // buffers full: next pass
        lock();
        if (p.text_cursor < serial) p.text_cursor = serial;
        unlock();
    }
}

// Each member of this node on air: who, where, SOS, talking. How often: phone::BeaconPolicy.
void send_beacons(uint32_t now) {
    const uint32_t self = radio::self_id();
    const int talker = s_talker;
    // Another talker's voice, or our own: announcements wait (BeaconPolicy::due).
    const bool voice = audio::sending() || audio::receiving();
    for (int i = 0; i < kMaxPhones; i++) {
        Phone& p = s_ph[i];
        MemberPayload out;
        bool send = false;
        lock();
        if (p.member && (p.hello || p.ghost)) {
            uint32_t fix_age = age_ms(now, p.fix_ms);
            // A stale fix is not repeated, except in an SOS, where the last known place
            // (with its age) is still worth sending.
            const bool with_fix = p.fix_valid && (p.sos || fix_age <= kFixStaleMs);
            const bool moved = kBeacon.moved(p.beacon_fix, p.fix, p.beacon_had_fix, with_fix);
            // The talker's own announcement goes out once, when the over starts (that is how the
            // others learn who is talking); after that it waits like everyone else's.
            const bool starting = talker == i && p.beacon_now;
            if (kBeacon.due(age_ms(now, p.beacon_ms), p.beacon_now, p.sos, moved, voice && !starting)) {
                uint8_t flags = 0;
                if (p.sos) flags |= kMemberSos;
                if (talker == i) flags |= kMemberTalking;
                out = phone::to_payload(self, p.member, p.name, with_fix ? &p.fix : nullptr, flags, fix_age);
                p.beacon_ms = now;
                p.beacon_now = false;
                p.beacon_fix = p.fix;
                p.beacon_had_fix = with_fix;
                send = true;
            }
        }
        unlock();
        if (send) radio::send(MSG_MEMBER, reinterpret_cast<const uint8_t*>(&out), sizeof out);
    }
}

// The SOS was cancelled on the node itself (button, console): no member is in distress now.
void reconcile_sos() {
    if (s_sos_changing || distress::active()) return;
    bool cleared = false;
    lock();
    for (auto& p : s_ph) {
        if (!p.sos) continue;
        p.sos = false;
        p.beacon_now = true;
        cleared = true;
        if (p.ghost) {
            p.ghost = false;
            queue_gone(phone::EVT_MEMBER_GONE, p.member);
            p.member = 0;
            p.fix_valid = false;
        }
    }
    unlock();
    if (!cleared) return;
    if (s_talker != -1 && !net_ctrl::ptt_active()) {
        s_talker = -1;
        clear_mic();
    }
    refresh_all();
}

}  // namespace

void start() {
    s_mic_mtx = xSemaphoreCreateMutex();
    s_mtx = xSemaphoreCreateMutex();
    if (esp_err_t err = nimble_port_init(); err != ESP_OK) {
        ESP_LOGE(TAG, "Bluetooth did not start (%s): no phone link (the radio still works)", esp_err_to_name(err));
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
    ESP_LOGI(TAG, "phone link ready (up to %d phones, %d bonded)", kMaxPhones, bond_count());
}

void open() {
    if (!s_mtx || s_open) return;
    s_open = true;
    for (int i = 0; i < 50 && !s_synced; i++) vTaskDelay(pdMS_TO_TICKS(20));  // host still starting
    advertise();
    char name[12];
    board_io::copy_node_name(name, sizeof name);
    ESP_LOGI(TAG, "advertising as WT-%s: %s", name,
             ble_gap_adv_active() ? "yes" : "NO (Bluetooth did not come up, see errors above)");
}

void tick(uint32_t now) {
    if (!s_mtx) return;
    if (s_pair_open && age_ms(now, s_pair_until_ms) > 0) s_pair_open = false;

    // A phone holds PTT but its audio stopped (app suspended, out of BLE range): let go.
    const int talker = s_talker;
    if (talker >= 0 && !distress::active() && age_ms(now, s_last_mic_ms) > kPttAudioTimeoutMs) {
        ESP_LOGW(TAG, "phone %d: PTT held without audio, released", talker);
        release_talk(talker);
    }
    reconcile_sos();
    send_beacons(now);
    send_texts(now);

    bool refreshing = false;
    for (int i = 0; i < kMaxPhones; i++) {
        Phone& p = s_ph[i];
        if (!p.ready()) continue;
        if (p.push_pos < 0 && age_ms(now, p.push_ms) >= kPushMs) p.push_pos = 0;
        if (p.push_pos == 0) p.push_ms = now;
        refreshing = refreshing || p.push_pos >= 0;
    }
    static uint32_t last_build = 0;
    if (refreshing || age_ms(now, last_build) >= kPushMs) {
        last_build = now;
        build_refresh(now);
        track_gone_peers();
    }
    flush_gone();
    for (int i = 0; i < kMaxPhones; i++) {
        Phone& p = s_ph[i];
        if (!p.ready()) continue;
        if (p.push_pos >= 0) {
            push_refresh(i);
        } else if (age_ms(now, p.state_ms) >= 100) {  // changes (talking, busy) within 0.1 s
            p.state_ms = now;
            push_state(i, false);
        }
        push_texts(i, now);
    }
}

bool connected() {
    for (const auto& p : s_ph)
        if (p.linked()) return true;
    return false;
}

void open_pairing() {
    s_pair_until_ms = now_ms() + kPairWindowMs;
    s_pair_open = true;
    ESP_LOGI(TAG, "phone pairing open for %lu s", static_cast<unsigned long>(kPairWindowMs / 1000));
}

void forget_phones() {
    for (auto& p : s_ph) {
        uint16_t conn = p.conn;
        if (conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    ble_store_clear();
    ESP_LOGI(TAG, "all phone bonds deleted");
}

void print_status() {
    if (!s_mtx) {
        printf("phone link: off (Bluetooth did not start)\n");
        return;
    }
    printf("phone link: %s, %d bonded, pairing %s, up to %d phones\n", s_synced ? "on" : "off", bond_count(),
           pairing_allowed() ? "open" : "closed (3x BOOT or `ble pair`)", kMaxPhones);
    const uint32_t now = now_ms();
    for (int i = 0; i < kMaxPhones; i++) {
        const Phone& p = s_ph[i];
        lock();
        char name[12];
        memcpy(name, p.name, sizeof name);
        uint32_t member = p.member;
        bool sos = p.sos, ghost = p.ghost, fix = p.fix_valid;
        double lat = p.fix.lat_e7 / 1e7, lon = p.fix.lon_e7 / 1e7;
        unsigned acc = p.fix.acc_m;
        unsigned long fix_age = age_ms(now, p.fix_ms) / 1000;
        unlock();
        if (p.conn == BLE_HS_CONN_HANDLE_NONE && !ghost) continue;
        printf("  phone %d: %s", i, ghost ? "GONE with SOS on" : (p.secure ? (p.hello ? "linked" : "linked, no hello yet") : "pairing"));
        if (member) printf(", %s (%08lx)", name, (unsigned long)member);
        printf(", MTU %u%s%s%s", p.mtu, p.spk_sub ? ", listening" : "", s_talker == i ? ", HOLDS THE MIC" : "", sos ? ", SOS" : "");
        if (fix) printf(", at %.6f, %.6f (+-%u m, %lu s old)", lat, lon, acc, fix_age);
        else printf(", no position");
        printf("\n");
    }
    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    uint32_t dropped = s_mic.dropped(), under = s_mic.underruns();
    xSemaphoreGive(s_mic_mtx);
    printf("  phone audio: mic frames %lu (bad %lu, dropped samples %lu, restarts %lu), speaker frames %lu (not sent %lu)\n",
           (unsigned long)s_mic_frames, (unsigned long)s_mic_bad, (unsigned long)dropped,
           (unsigned long)under, (unsigned long)s_spk_frames, (unsigned long)s_spk_fail);
    lock();
    int remote = 0;
    for (const auto* e = s_members.begin(); e != s_members.end(); ++e) remote += e->used ? 1 : 0;
    printf("  people on other nodes: %d; texts: sent %lu (refused, outbox full: %lu), received %lu\n", remote,
           (unsigned long)s_text_tx, (unsigned long)s_text_full, (unsigned long)s_text_rx);
    unlock();
}

void on_member(const radio::Rx& rx) {
    if (!s_mtx || rx.len < sizeof(MemberPayload)) return;
    MemberPayload p;
    memcpy(&p, rx.plain, sizeof p);
    if (p.sender != rx.hdr.sender) return;  // must match the authenticated header
    lock();
    bool local = false;  // one of ours, heard back through a relay or just moved here
    for (const auto& ph : s_ph) local = local || (ph.member == p.member && ph.member != 0);
    bool changed = false;
    if (!local) {
        const auto* old = s_members.find(p.member);
        changed = !old || old->m.flags != p.flags || old->m.lat_e7 != p.lat_e7 || old->m.lon_e7 != p.lon_e7 ||
                  strncmp(old->m.name, p.name, sizeof p.name) != 0;
        s_members.put(p, now_ms());
    }
    unlock();
    if (changed) refresh_all();  // otherwise the next periodic refresh is soon enough
}

void on_text(const radio::Rx& rx) {
    if (!s_mtx) return;
    uint32_t sender, member, id;
    const uint8_t* text;
    size_t len;
    if (!phone::read_text_payload(rx.plain, rx.len, sender, member, id, text, len)) return;
    if (sender != rx.hdr.sender) return;  // must match the authenticated header
    lock();
    bool fresh = s_texts.add(sender, member, id, text, len, now_ms());
    if (fresh) s_text_rx++;
    unlock();
    uint32_t ping_target = 0;
    if (fresh && phone::is_ping(text, len, ping_target)) {
        // A ping concerns one person: no beep on the nodes of everybody else.
        bool ours = false;
        lock();
        for (const auto& ph : s_ph) ours = ours || (ph.member == ping_target && ph.member != 0);
        unlock();
        fresh = ours;
    }
    if (fresh) {  // two short high beeps: "message", also for a node whose phone is away
        audio::tone(1319, 20, 250);
        audio::tone(0, 30);
        audio::tone(1319, 20, 250);
    }
}

void refresh() {
    if (s_mtx) refresh_all();
}

void on_pong(uint32_t id, uint32_t rtt_ms, int8_t rssi, uint8_t hops) {
    if (!s_mtx) return;
    uint8_t out[9];
    size_t n = phone::write_pong(id, static_cast<uint16_t>(rtt_ms > 65535 ? 65535 : rtt_ms), rssi, hops,
                                 out, sizeof out);
    for (auto& p : s_ph)
        if (p.ready()) notify(p, s_evt_handle, out, n);
}

bool mic_ready() { return connected(); }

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
    const bool monitor = listeners() >= 2;  // somebody else on this node wants to hear the talker
    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    bool voice = s_mic.pull(pcm);
    if (voice && monitor) s_monitor.push(pcm, phone::MicBuffer::kChunk);
    xSemaphoreGive(s_mic_mtx);
    memcpy(buf, pcm, kBytes);
    return kBytes;
}

bool spk_ready() { return listeners() > 0; }

void monitor(const int16_t* frame) {
    if (listeners() < 1) return;
    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    for (size_t k = 0; k < kFrameSamples; k += phone::MicBuffer::kChunk) s_monitor.push(frame + k, phone::MicBuffer::kChunk);
    xSemaphoreGive(s_mic_mtx);
}

void spk_frame(const int16_t* pcm, bool pace) {
    static int16_t local[kFrameSamples], with_local[kFrameSamples];
    static TickType_t wake = 0;
    // The talker's own voice for the other phones on this node (they may be out of earshot).
    bool have_local = false;
    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    for (size_t k = 0; k < kFrameSamples / phone::MicBuffer::kChunk; k++) {
        have_local = s_monitor.pull(local + k * phone::MicBuffer::kChunk) || have_local;
    }
    xSemaphoreGive(s_mic_mtx);
    if (have_local) {
        for (size_t k = 0; k < kFrameSamples; k++) with_local[k] = clip16(static_cast<float>(pcm[k]) + local[k]);
    }
    const int talker = s_talker;
    for (int i = 0; i < kMaxPhones; i++) {
        Phone& p = s_ph[i];
        if (!p.listening()) {
            p.spk_hang = 0;
            p.spk_enc = AdpcmState();
            continue;
        }
        const int16_t* src = (have_local && i != talker) ? with_local : pcm;  // never a phone's own voice back
        bool sound = false;
        for (size_t k = 0; k < kFrameSamples && !sound; k++) sound = src[k] > 1 || src[k] < -1;
        if (sound) p.spk_hang = kSpkHangFrames;
        if (!sound && p.spk_hang <= 0) {
            p.spk_enc = AdpcmState();  // next sound starts from a clean state
            continue;
        }
        if (!sound) p.spk_hang--;
        AdpcmState before = p.spk_enc;
        uint8_t data[kAdpcmBytes], msg[phone::kAudioMsgLen];
        adpcm_encode(src, kFrameSamples, data, p.spk_enc);
        size_t n = phone::write_audio(p.spk_seq++, before, data, msg, sizeof msg);
        if (notify(p, s_spk_handle, msg, n)) s_spk_frames++;
        else s_spk_fail++;
    }
    if (!pace) return;
    TickType_t now = xTaskGetTickCount();
    if (wake == 0 || now - wake > pdMS_TO_TICKS(200)) wake = now;
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(kFrameMs));
}

}  // namespace ble_link

#else  // no Bluetooth in this build

namespace ble_link {
void start() {}
void open() {}
void tick(uint32_t) {}
bool connected() { return false; }
void open_pairing() {}
void forget_phones() {}
void print_status() { printf("phone link: not built in (CONFIG_BT_NIMBLE_ENABLED)\n"); }
void on_member(const radio::Rx&) {}
bool phone_talking() { return false; }
void audio_counts(uint32_t&, uint32_t&, uint32_t&, uint32_t&, uint32_t&) {}
void refresh() {}
void on_text(const radio::Rx&) {}
void on_pong(uint32_t, uint32_t, int8_t, uint8_t) {}
bool mic_ready() { return false; }
wt::StreamFormat mic_format() { return wt::StreamFormat(); }
size_t mic_read(uint8_t*, size_t, uint32_t) { return 0; }
bool spk_ready() { return false; }
void spk_frame(const int16_t*, bool) {}
void monitor(const int16_t*) {}
}  // namespace ble_link

#endif
