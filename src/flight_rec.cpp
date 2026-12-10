#include "flight_rec.hpp"

#include <cstdio>
#include <cstring>

#include "audio.hpp"
#include "board_io.hpp"
#include "distress.hpp"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mesh.hpp"
#include "radio.hpp"
#include "usb_headset.hpp"

namespace flight_rec {
namespace {

const char* TAG = "flog";

class PartitionStorage : public wt::FlightStorage {
public:
    const esp_partition_t* part = nullptr;
    bool read(size_t off, void* out, size_t len) override {
        return esp_partition_read(part, off, out, len) == ESP_OK;
    }
    bool write(size_t off, const void* data, size_t len) override {
        return esp_partition_write(part, off, data, len) == ESP_OK;
    }
    bool erase_sector(size_t index) override {
        return esp_partition_erase_range(part, index * wt::kFlightSector, wt::kFlightSector) == ESP_OK;
    }
};

PartitionStorage s_store;
wt::FlightLog s_log;
SemaphoreHandle_t s_log_mtx = nullptr;  // s_log: main loop (append) and console (dump, clear)

// Records waiting for a quiet moment. 2048 x 32 B in PSRAM: over half an hour of unbroken voice.
wt::FlightRec* s_pend = nullptr;
size_t s_pend_cap = 0, s_pend_head = 0, s_pend_n = 0;
uint32_t s_dropped = 0;
portMUX_TYPE s_pend_mux = portMUX_INITIALIZER_UNLOCKED;

uint32_t s_stored = 0;
uint32_t s_cols[wt::kFlightPeers] = {};   // node id of each peer column
uint32_t s_last_link_ms = 0, s_last_voice_ms = 0;
uint32_t s_last_rx_drop = 0, s_last_tx_fail = 0, s_last_fallbacks = 0;
bool s_headset = false;

void push(wt::FlightRec& r) {
    r.boot = static_cast<uint16_t>(board_io::boot_info().boots);
    r.t_ms = board_io::now_ms();
    portENTER_CRITICAL(&s_pend_mux);
    if (s_pend && s_pend_n < s_pend_cap) {
        s_pend[(s_pend_head + s_pend_n) % s_pend_cap] = r;
        s_pend_n++;
    } else {
        s_dropped++;
    }
    portEXIT_CRITICAL(&s_pend_mux);
}

bool pop(wt::FlightRec& r) {
    bool ok = false;
    portENTER_CRITICAL(&s_pend_mux);
    if (s_pend && s_pend_n > 0) {
        r = s_pend[s_pend_head];
        s_pend_head = (s_pend_head + 1) % s_pend_cap;
        s_pend_n--;
        ok = true;
    }
    portEXIT_CRITICAL(&s_pend_mux);
    return ok;
}

// Writes up to `max` waiting records to flash.
void write_some(int max) {
    if (!s_log.ready()) return;
    wt::FlightRec r;
    while (max-- > 0 && pop(r)) {
        xSemaphoreTake(s_log_mtx, portMAX_DELAY);
        bool ok = s_log.append(r);
        xSemaphoreGive(s_log_mtx);
        if (ok) s_stored++;
        else s_dropped++;
    }
}

int column_of(uint32_t id) {
    for (int i = 0; i < wt::kFlightPeers; i++)
        if (s_cols[i] == id) return i;
    return -1;
}

// Gives every node heard a column (first come, first served) and records the mapping.
void assign_columns() {
    bool changed = false;
    radio::peers_lock();
    for (const wt::Peer* p = radio::peers().begin(); p != radio::peers().end(); ++p) {
        if (!p->used || column_of(p->id) >= 0) continue;
        int free_col = column_of(0);
        if (free_col < 0) break;
        s_cols[free_col] = p->id;
        changed = true;
    }
    radio::peers_unlock();
    if (!changed) return;
    wt::FlightRec r;
    r.type = wt::FLIGHT_PEERS;
    memcpy(r.peers.id, s_cols, sizeof s_cols);
    push(r);
}

uint8_t sat8(uint32_t v) { return v > 255 ? 255 : static_cast<uint8_t>(v); }

void link_record(uint32_t now) {
    assign_columns();
    wt::FlightRec r;
    r.type = wt::FLIGHT_LINK;
    if (audio::sending()) r.flags |= wt::kFlSending;
    if (audio::receiving()) r.flags |= wt::kFlReceiving;
    if (usb_headset::spk_ready()) r.flags |= wt::kFlHeadset;
    if (distress::active()) r.flags |= wt::kFlSos;

    radio::peers_lock();
    for (int i = 0; i < wt::kFlightPeers; i++) {
        if (!s_cols[i]) continue;
        const wt::Peer* p = radio::peers().find(s_cols[i]);
        // Not heard for 15 s (three beacons): rssi stays 0. Same limit as the "offline" alert.
        if (!p || wt::age_ms(now, p->last_ms) > 15000) continue;
        r.link.peer[i].rssi = p->rssi ? p->rssi : -1;
        if (p->hops > 0) r.flags |= static_cast<uint8_t>(0x10 << i);
    }
    radio::peers_unlock();

    audio::RxStat rx[audio::kMaxTalkers];
    int n = audio::rx_snapshot(rx, audio::kMaxTalkers);
    for (int k = 0; k < n; k++) {
        int c = column_of(rx[k].sender);
        if (c < 0) continue;
        r.link.peer[c].played = sat8(rx[k].played);
        r.link.peer[c].concealed = sat8(rx[k].concealed);
        r.link.peer[c].gap = sat8(rx[k].gap);
    }

    float t = board_io::temperature_c();
    r.link.temp_c = static_cast<int8_t>(t < -100 ? -100 : (t > 120 ? 120 : t));
    r.link.volt_mv = board_io::voltage_mv();
    size_t heap_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 16;
    r.link.heap_min16 = heap_min > 65535 ? 65535 : static_cast<uint16_t>(heap_min);
    audio::Stats a = audio::stats();
    r.link.enc_max_ms = sat8(a.enc_max_us / 1000);
    radio::Stats rs = radio::stats();
    r.link.rx_drop = sat8(rs.rx_drop - s_last_rx_drop);
    r.link.tx_fail = sat8(rs.tx_fail - s_last_tx_fail);
    s_last_rx_drop = rs.rx_drop;
    s_last_tx_fail = rs.tx_fail;
    push(r);

    if (a.enc_slow_trips != s_last_fallbacks) {
        s_last_fallbacks = a.enc_slow_trips;
        event(wt::FEV_CODEC_FALLBACK, a.enc_slow_trips);
    }
}

const char* event_name(uint8_t code) {
    switch (code) {
        case wt::FEV_PEER_ONLINE: return "peer_online";
        case wt::FEV_PEER_OFFLINE: return "peer_offline";
        case wt::FEV_TALK_TIMEOUT: return "talk_timeout";
        case wt::FEV_HEADSET_ON: return "headset_on";
        case wt::FEV_HEADSET_OFF: return "headset_off";
        case wt::FEV_CODEC_FALLBACK: return "codec_fallback";
        case wt::FEV_MARKER: return "marker";
        case wt::FEV_PONG: return "pong";
        case wt::FEV_SOS_ON: return "sos_on";
        case wt::FEV_SOS_OFF: return "sos_off";
        case wt::FEV_SOS_HEARD: return "sos_heard";
        case wt::FEV_PAIRED: return "paired";
        case wt::FEV_LOG_DROPPED: return "log_dropped";
        case wt::FEV_REPLAY: return "replay";
        case wt::FEV_REPEATER: return "repeater";
        case wt::FEV_LOCK: return "lock";
        default: return "event";
    }
}

bool print_rec(const wt::FlightRec& r, void* ctx) {
    uint32_t* n = static_cast<uint32_t*>(ctx);
    printf("flog,%u,%lu,", r.boot, (unsigned long)r.t_ms);
    switch (r.type) {
        case wt::FLIGHT_BOOT:
            printf("BOOT,%s,%u,%lu,%lu,%lu\n", board_io::reset_reason_str(r.boot_info.reason),
                   r.boot_info.crashed, (unsigned long)r.boot_info.session,
                   (unsigned long)r.boot_info.boots, (unsigned long)r.boot_info.crashes);
            break;
        case wt::FLIGHT_PEERS:
            printf("PEERS,%08lx,%08lx,%08lx,%08lx\n", (unsigned long)r.peers.id[0],
                   (unsigned long)r.peers.id[1], (unsigned long)r.peers.id[2], (unsigned long)r.peers.id[3]);
            break;
        case wt::FLIGHT_LINK:
            printf("LINK,%s%s%s%s,%d,%u,%u,%u,%u,%u", (r.flags & wt::kFlSending) ? "T" : "-",
                   (r.flags & wt::kFlReceiving) ? "R" : "-", (r.flags & wt::kFlHeadset) ? "H" : "-",
                   (r.flags & wt::kFlSos) ? "S" : "-", r.link.temp_c, r.link.volt_mv,
                   static_cast<unsigned>(r.link.heap_min16) * 16u, r.link.enc_max_ms, r.link.rx_drop,
                   r.link.tx_fail);
            for (int i = 0; i < wt::kFlightPeers; i++) {
                const wt::FlightPeer& p = r.link.peer[i];
                printf(",%d%s,%u,%u,%u", p.rssi, (r.flags & (0x10 << i)) ? "r" : "", p.played, p.concealed, p.gap);
            }
            printf("\n");
            break;
        case wt::FLIGHT_EVENT:
            if (r.event.code == wt::FEV_PONG)
                printf("EVENT,pong,%08lx,rssi=%d,rtt=%ld\n", (unsigned long)r.event.a,
                       static_cast<int8_t>(r.event.b & 0xFF), (long)(r.event.b >> 8));
            else if (r.event.code == wt::FEV_PEER_ONLINE || r.event.code == wt::FEV_PEER_OFFLINE ||
                     r.event.code == wt::FEV_SOS_HEARD)
                printf("EVENT,%s,%08lx\n", event_name(r.event.code), (unsigned long)r.event.a);
            else
                printf("EVENT,%s,%lu,%ld\n", event_name(r.event.code), (unsigned long)r.event.a, (long)r.event.b);
            break;
        default:
            printf("UNKNOWN,%u\n", r.type);
            break;
    }
    if ((++*n & 0x3F) == 0) vTaskDelay(1);  // let the UART drain and other tasks run
    return true;
}

// An open but silent mic (hands-free mode) is not voice: nothing is on the air.
bool voice_active() { return audio::sending() || audio::receiving(); }

}  // namespace

void init() {
    s_log_mtx = xSemaphoreCreateMutex();
    s_pend_cap = 2048;
    s_pend = static_cast<wt::FlightRec*>(heap_caps_malloc(s_pend_cap * sizeof(wt::FlightRec), MALLOC_CAP_SPIRAM));
    if (!s_pend) {  // no PSRAM: a small queue in internal RAM still records the events
        s_pend_cap = 64;
        s_pend = static_cast<wt::FlightRec*>(malloc(s_pend_cap * sizeof(wt::FlightRec)));
        if (!s_pend) s_pend_cap = 0;
    }
    s_store.part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, static_cast<esp_partition_subtype_t>(0x40), "flog");
    if (!s_store.part) {
        ESP_LOGW(TAG, "no 'flog' partition: flight recorder off (flash the new partition table)");
        return;
    }
    if (!s_log.begin(&s_store, s_store.part->size / wt::kFlightSector)) {
        ESP_LOGW(TAG, "flight recorder could not start");
        return;
    }
    s_stored = static_cast<uint32_t>(s_log.count());
    ESP_LOGI(TAG, "flight recorder: %lu records stored, room for %lu (oldest are overwritten)",
             (unsigned long)s_stored, (unsigned long)s_log.capacity());
}

void boot(uint32_t session) {
    const board_io::BootInfo& bi = board_io::boot_info();
    wt::FlightRec r;
    r.type = wt::FLIGHT_BOOT;
    r.boot_info.reason = bi.reason;
    r.boot_info.crashed = bi.crashed;
    r.boot_info.session = session;
    r.boot_info.boots = bi.boots;
    r.boot_info.crashes = bi.crashes;
    push(r);
    s_headset = false;
}

void event(wt::FlightEvent code, uint32_t a, int32_t b) {
    wt::FlightRec r;
    r.type = wt::FLIGHT_EVENT;
    r.event.code = code;
    r.event.a = a;
    r.event.b = b;
    push(r);
}

void tick(uint32_t now) {
    bool voice = voice_active();
    if (voice) s_last_voice_ms = now;
    bool busy = voice || now - s_last_voice_ms < 3000;

    bool headset = usb_headset::spk_ready();
    if (headset != s_headset) {
        s_headset = headset;
        event(headset ? wt::FEV_HEADSET_ON : wt::FEV_HEADSET_OFF);
    }
    if (now - s_last_link_ms >= (busy ? 1000u : 10000u)) {
        s_last_link_ms = now;
        link_record(now);
    }
    portENTER_CRITICAL(&s_pend_mux);
    uint32_t dropped = s_dropped;
    if (dropped && s_pend_n < s_pend_cap) s_dropped = 0;
    else dropped = 0;
    portEXIT_CRITICAL(&s_pend_mux);
    if (dropped) event(wt::FEV_LOG_DROPPED, dropped);

    // Flash only in a pause: nothing sent or received for a second.
    if (!voice && now - s_last_voice_ms >= 1000) write_some(4);
}

void flush_now() { write_some(static_cast<int>(s_pend_cap)); }

void dump() {
    if (!s_log.ready()) {
        printf("flight recorder is off (no 'flog' partition)\n");
        return;
    }
    if (!voice_active()) flush_now();
    printf("flog,boot,t_ms,BOOT,reset,crashed,session,boots,crashes\n"
           "flog,boot,t_ms,PEERS,id0,id1,id2,id3\n"
           "flog,boot,t_ms,LINK,flags(T=sending R=receiving H=headset S=sos),temp_C,volt_mV,heap_min_B,enc_max_ms,rx_drop,tx_fail,"
           "then per peer: rssi_dBm(0=not heard r=via relay),frames_played,frames_lost,longest_gap\n"
           "flog,boot,t_ms,EVENT,name,a,b\n");
    uint32_t n = 0;
    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    s_log.for_each(print_rec, &n);
    xSemaphoreGive(s_log_mtx);
    printf("flog end: %lu records\n", (unsigned long)n);
}

void clear() {
    if (!s_log.ready()) return;
    xSemaphoreTake(s_log_mtx, portMAX_DELAY);
    s_log.clear();
    xSemaphoreGive(s_log_mtx);
    s_stored = 0;
    printf("flight recorder cleared\n");
}

uint32_t stored() { return s_stored; }

void print_status() {
    if (board_io::boot_info().safe_mode) {
        printf("  flight recorder: OFF (safe mode)\n");
        return;
    }
    if (!s_log.ready()) {
        printf("  flight recorder: OFF (no 'flog' partition)\n");
        return;
    }
    portENTER_CRITICAL(&s_pend_mux);
    unsigned waiting = static_cast<unsigned>(s_pend_n);
    portEXIT_CRITICAL(&s_pend_mux);
    uint32_t cap = static_cast<uint32_t>(s_log.capacity());
    printf("  flight recorder: %lu records in flash (room for %lu), %u waiting for a pause; `flog` prints them\n",
           (unsigned long)(s_stored > cap ? cap : s_stored), (unsigned long)cap, waiting);
}

}  // namespace flight_rec
