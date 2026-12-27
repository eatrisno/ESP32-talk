#pragma once
// ESP-NOW v2.0 transport: authenticated frames (<=250 B real-time, <=1470 B bulk),
// 3-tier strict priority queues, send-callback pacing, jittered backoff, flood relay,
// and non-blocking structured packet logging.
#include <cstddef>
#include <cstdint>

#include "mesh.hpp"
#include "protocol.hpp"

namespace radio {

struct Rx {
    wt::Header hdr;
    uint64_t   rx_us;         // esp_timer_get_time() captured in Wi-Fi on_recv()
    uint8_t    hops;          // kDefaultTtl - ttl
    int8_t     rssi;
    int8_t     noise_floor;   // dBm, our receiver's noise floor for this frame
    uint8_t    mac[6];        // 6-byte source MAC of transmitter (direct peer or relay)
    uint32_t   relay_id;      // 0 if direct, or ID of intermediate relay node
    uint8_t    plain[wt::kMaxPlain];
    uint16_t   len;
};

// Called from the radio task for every new authenticated frame (never for duplicates).
using RxHandler = void (*)(const Rx& rx);

enum RateMode {
    RATE_LR_250K = 0,
    RATE_LR_500K = 1,
    RATE_1M_L    = 2
};

enum class PayloadLock : uint8_t {
    Auto       = 0,  // <=1470 B on clean 500k/1M links, <=250 B on LR 250k or high retries
    Fixed250B  = 1,  // baseline lock: cap all frames to <=250 B (v1.0)
    Fixed1470B = 2,  // baseline lock: allow up to 1470 B (v2.0) when esp_now_version >= 2
};

enum class LogMode : uint8_t {
    Off  = 0,
    Csv  = 1,
    Json = 2,
};

struct LogEvent {
    uint64_t timestamp_us;
    uint32_t src_id;
    uint32_t dst_id;       // 0xFFFFFFFF for broadcast, else target/local node ID
    uint32_t seq_id;
    uint16_t payload_len;  // OTA frame length in bytes
    uint16_t lat_us;       // RX callback->task latency (us) or TX air/pacing duration (us)
    int8_t   rssi;         // dBm on RX, 0 on TX
    uint8_t  hop_count;    // hops on RX, 0 on origin TX
    uint8_t  send_status;  // 0 = OK, 1 = FAIL/RETRY_EXHAUSTED
    uint8_t  rate_mode;    // RateMode value
    uint8_t  msg_type;     // wt::MsgType
    uint8_t  direction;    // 0 = TX, 1 = RX, 2 = RELAY
};

bool start(uint8_t channel, uint32_t session, RxHandler on_rx);
bool set_channel(uint8_t channel);
uint8_t channel();
uint32_t self_id();
uint32_t espnow_version();

bool set_rate_mode(RateMode mode);
RateMode rate_mode();
const char* rate_mode_str(RateMode mode);
void set_tx_power_qdbm(int8_t qdbm);

void set_payload_lock(PayloadLock lock);
PayloadLock payload_lock();
void set_bulk_loss_degraded(bool degraded);
size_t max_bulk_plain_bytes();

void set_log_mode(LogMode mode);
LogMode log_mode();
bool pop_log_event(LogEvent& out);

void set_repeater_mode(bool on);
// Bench test only: drop this percentage of received frames at random (0 = off, not saved).
void set_sim_loss(uint8_t percent);
uint8_t sim_loss();
bool is_repeater_mode();

// Encrypts and transmits via High / Real-time / Bulk priority queues. Safe from any task.
bool send(wt::MsgType type, const uint8_t* plain, size_t len);
// Targeted unicast delivery with hardware retries and ACKs
bool send_to(wt::MsgType type, const uint8_t* dest_mac, const uint8_t* plain, size_t len);

wt::PeerTable& peers();   // read from the radio task or under peers_lock()
void peers_lock();
void peers_unlock();
void seed_paired_peer(uint32_t id, const uint8_t* mac, const char* name);
void set_group_whitelist(const uint32_t* ids, int count);
// Anti-replay across reboots for paired peers: sessions below `session` are rejected (0 lifts
// the floor); heard_session() is the session a peer was last heard on (0: not since boot).
void set_session_floor(uint32_t id, uint32_t session);
uint32_t heard_session(uint32_t id);
bool has_weak_or_remote_peer();

struct Stats {
    uint32_t tx, rx, relayed, auth_fail, dup, rx_drop, tx_fail, tx_retries, log_drop;
    // Broadcast frames timed from "handed to the radio" to "sent": how many, their bytes and
    // their total time. Time per frame shows the real on-air rate (LR 250k is ~4x slower per
    // byte than 1 Mbit/s).
    uint32_t tx_timed, tx_timed_bytes, tx_timed_us;
    uint32_t heard;        // frames of this protocol received at all, before any check
    uint32_t not_allowed;  // of those, from a node outside the paired group (ignored)
};
Stats stats();

}  // namespace radio
