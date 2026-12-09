#pragma once
// Peer table and flood-relay rules. Every node rebroadcasts each new packet once while
// ttl > 1, after a short random delay; if it hears another node relay the same packet
// during that delay it cancels its own copy (counter-based flooding), so a fully
// connected group does not pay for relays it does not need.
#include <cstddef>
#include <cstdint>

#include "protocol.hpp"

namespace wt {

constexpr uint8_t kDefaultTtl = 3;   // origin + up to 2 relays
constexpr int     kMaxPeers = 12;    // was 8; each Peer ~60B, +240B total
// Age of a timestamp taken from the same millisecond clock. Timestamps are written by the radio
// task and read by others: one taken a moment after `now` must count as age 0, not as a ~49-day
// wrap of the unsigned difference (that made live peers look lost or prunable).
inline uint32_t age_ms(uint32_t now, uint32_t t) {
    int32_t d = static_cast<int32_t>(now - t);
    return d > 0 ? static_cast<uint32_t>(d) : 0u;
}
constexpr uint32_t kPeerTimeoutMs = 120000; // 2 minutes: retain known peer MACs for unicast retries
// A node relays for a peer only when that peer's link is weak. LR 250k still decodes near
// -105 dBm, so -92 dBm leaves ~13 dB of fade margin; relaying earlier (it was -78 dBm) doubled
// the air time of every talker while the direct link was still excellent. Once a link counted
// as weak it must recover to kRelayStrongDbm before relaying stops (no flapping at the limit).
constexpr int8_t kRelayWeakDbm = -92;
constexpr int8_t kRelayStrongDbm = -86;

struct Peer {
    bool     used = false;
    uint32_t id = 0;
    uint8_t  mac[6] = {};       // 6-byte next-hop MAC for unicast delivery with hardware retries
    char     name[12] = {};
    int8_t   rssi = 0;          // of the last packet heard directly from this peer
    uint8_t  hops = 0;          // 0 = heard directly
    uint32_t last_ms = 0;
    bool     talking = false;
    uint32_t relay_id = 0;      // ID of intermediate relay node (if hops > 0)
    int8_t   uplink_rssi = 0;   // Piggybacked Uplink RSSI reported by this peer
    int8_t   direct_rssi = 0;   // Direct RSSI when heard directly
    uint32_t last_direct_ms = 0;// Timestamp of last direct packet
    int8_t   relay_rssi = 0;    // RSSI from relay when heard via relay
    uint16_t voltage_mv = 0;    // Peer supply/battery voltage in mV (0 = N/A)
    int8_t   noise_floor = 0;   // receiver noise floor (dBm) when this peer was last heard directly
    bool     pinned = false;    // paired peers survive LRU eviction and timeout pruning
    ReplayWindow replay;
};

// Highest session seen per sender, kept much longer than the peer table so a frame from an
// old session can never be replayed after its sender was pruned or evicted. Entries are
// only written after a frame authenticated, so an attacker without the key cannot fill it.
// Forgotten after kForgetMs of silence. Trade-off: after that, one old frame from that sender
// could be replayed once; but a node whose flash was erased (its session restarts at a new
// random value, possibly lower) is heard again after at most this long.
class SessionMemory {
public:
    // kCap: max unique senders remembered for anti-replay after peer table eviction.
    // Groups are bounded by kMaxPeers (8); 16 provides 2× headroom without wasting ~1 KB. (C3)
    static constexpr int kCap = 16;
    static constexpr uint32_t kForgetMs = 10u * 60u * 1000u;
    // False if (session, seq) is not newer than the newest frame remembered for sender.
    bool newer(uint32_t sender, uint32_t session, uint32_t seq, uint32_t now_ms) const;
    void put(uint32_t sender, uint32_t session, uint32_t seq, uint32_t now_ms);

private:
    struct E { uint32_t id = 0, session = 0, seq = 0, last_ms = 0; bool used = false; };
    E e_[kCap];
};

class PeerTable {
public:
    // Before decrypting: is this (sender, session, seq) new? Cheap filter for floods.
    bool fresh(const Header& h, uint32_t now_ms) const;
    // After the packet authenticated: records it. Returns false if it was a duplicate.
    bool accept(const Header& h, uint8_t hops, int8_t rssi, uint32_t now_ms, const uint8_t* mac = nullptr, uint32_t relay_id = 0);
    void set_name(uint32_t id, const char* name);
    void set_talking(uint32_t id, bool on);
    void prune(uint32_t now_ms);
    Peer* find(uint32_t id);
    const Peer* begin() const { return peers_; }
    const Peer* end() const { return peers_ + kMaxPeers; }
    int count() const;
    bool should_relay(uint32_t sender_id, int8_t rx_rssi, uint32_t now_ms);
    // Floor for a paired peer's session (see ReplayWindow::set_floor). 0 lifts it.
    void set_session_floor(uint32_t id, uint32_t session);
    // Session a peer was last heard on, 0 if not heard since boot.
    uint32_t heard_session(uint32_t id) const;
    bool has_weak_or_remote_peer(uint32_t now_ms, int8_t weak_rssi_dbm = -75) const;
    void set_repeater_mode(bool on) { repeater_mode_ = on; }
    bool is_repeater_mode() const { return repeater_mode_; }
    const Peer* get_nearest_peer_path(uint32_t id) const;

    // Pre-seed a paired peer at boot (pinned, with its MAC ready for unicast).
    void seed_pinned(uint32_t id, const uint8_t* mac, const char* name, uint32_t now_ms);
    // Strict group whitelist: when count > 0, is_allowed() rejects unknown senders.
    void set_whitelist(const uint32_t* ids, int count);
    void clear_whitelist() { whitelist_count_ = 0; }
    bool is_allowed(uint32_t id) const;

private:
    Peer* slot_for(uint32_t id, uint32_t now_ms);
    Peer peers_[kMaxPeers];
    SessionMemory sessions_;
    bool repeater_mode_ = false;
    bool relay_needed_ = false;  // hysteresis state of should_relay()
    uint32_t whitelist_[kMaxPeers] = {};
    int whitelist_count_ = 0;
};

// Pending relays with cancellation. Owned by the radio task.
// Relayed frames (voice, SOS, control, beacons) are strictly <= kMaxFrameV1 (250 B)
// to save ~20 KB of internal SRAM and avoid multi-hop airtime bloat.
class RelayQueue {
public:
    static constexpr int kCap = 16;
    // Schedules frame for relay at due_ms. Frame must already have ttl decremented.
    // Drops frames with ttl == 0 or > kMaxFrameV1.
    bool push(const uint8_t* frame, size_t len, uint32_t due_ms);
    // Someone else already relayed this frame: drop our copy. Only a byte-identical frame
    // (ttl aside) counts, so a forged header cannot cancel relays.
    void cancel(const uint8_t* frame, size_t len);
    // Pops the next due frame. Returns its length or 0.
    size_t pop_due(uint32_t now_ms, uint8_t* out);
    int size() const;

private:
    struct Item {
        bool used = false;
        uint32_t due = 0, sender = 0, session = 0, seq = 0;
        uint16_t len = 0;
        uint8_t data[kMaxFrameV1];
    };
    Item items_[kCap];
};

// Strict TX priority classes (High -> Realtime -> Bulk).
enum class TxPriority : uint8_t {
    High     = 0,  // SOS, channel switch, group config, pairing
    Realtime = 1,  // 40 ms live voice (ADPCM + FEC), ping/pong, talk state, range probes
    Bulk     = 2,  // voicemail (single-frame or >250 B v2.0 batches) and beacons
};

TxPriority classify_tx_priority(uint8_t msg_type, size_t plain_len);

constexpr uint8_t kMaxTxRetries = 3;
// Bounded randomized retry backoff in ms: attempt 0 -> 1..4 ms, 1 -> 1..8 ms, 2+ -> 1..16 ms.
uint32_t compute_retry_backoff_ms(uint8_t attempt, uint32_t rand_val);

}  // namespace wt
