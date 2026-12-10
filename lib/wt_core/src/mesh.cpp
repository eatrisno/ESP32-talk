#include "mesh.hpp"

#include <cstring>

namespace wt {

Peer* PeerTable::find(uint32_t id) {
    for (auto& p : peers_)
        if (p.used && p.id == id) return &p;
    return nullptr;
}

Peer* PeerTable::slot_for(uint32_t id, uint32_t now_ms) {
    if (Peer* p = find(id)) return p;
    Peer* oldest = nullptr;
    for (auto& p : peers_) {
        if (!p.used) {
            oldest = &p;
            break;
        }
        if (p.pinned) continue;  // never evict paired peers
        if (!oldest || age_ms(now_ms, p.last_ms) > age_ms(now_ms, oldest->last_ms)) oldest = &p;
    }
    // oldest is always non-null: peers_ has kMaxPeers > 0 entries, so at minimum
    // the first entry is taken as either a free slot or the LRU used slot. (D1)
    if (!oldest) return nullptr;  // unreachable with kMaxPeers > 0; guard against future resize
    *oldest = Peer();
    oldest->used = true;
    oldest->id = id;
    return oldest;
}

bool SessionMemory::newer(uint32_t sender, uint32_t session, uint32_t seq, uint32_t now_ms) const {
    for (const auto& x : e_) {
        if (!x.used || x.id != sender) continue;
        if (age_ms(now_ms, x.last_ms) > kForgetMs) return true;
        return session > x.session || (session == x.session && seq > x.seq);
    }
    return true;
}

void SessionMemory::put(uint32_t sender, uint32_t session, uint32_t seq, uint32_t now_ms) {
    E* slot = nullptr;
    for (auto& x : e_)
        if (x.used && x.id == sender) { slot = &x; break; }
    if (!slot)
        for (auto& x : e_)
            if (!x.used) { slot = &x; break; }
    if (!slot) {  // full: forget the sender heard from longest ago
        slot = &e_[0];
        for (auto& x : e_)
            if (age_ms(now_ms, x.last_ms) > age_ms(now_ms, slot->last_ms)) slot = &x;
    }
    bool fresh_slot = !slot->used || slot->id != sender || age_ms(now_ms, slot->last_ms) > kForgetMs;
    if (fresh_slot || session > slot->session || (session == slot->session && seq > slot->seq)) {
        slot->session = session;
        slot->seq = seq;
    }
    slot->id = sender;
    slot->used = true;
    slot->last_ms = now_ms;
}

bool PeerTable::fresh(const Header& h, uint32_t now_ms) const {
    for (const auto& p : peers_)
        if (p.used && p.id == h.sender) return p.replay.fresh(h.session, h.seq);
    // Not in the table (pruned or evicted): without its 64-frame window, accept only frames
    // newer than the newest one remembered. Relayed copies of older frames are dropped.
    return sessions_.newer(h.sender, h.session, h.seq, now_ms);
}

bool PeerTable::accept(const Header& h, uint8_t hops, int8_t rssi, uint32_t now_ms, const uint8_t* mac, uint32_t relay_id) {
    if (!fresh(h, now_ms)) return false;
    Peer* p = find(h.sender);
    bool is_new = (p == nullptr);
    if (!p) {
        p = slot_for(h.sender, now_ms);
        if (!p) return false;
        // New slot: seed the window from memory so frames at or below the remembered seq
        // stay rejected.
        p->replay.accept(h.session, h.seq);
    } else if (!p->replay.accept(h.session, h.seq)) {
        return false;
    }
    sessions_.put(h.sender, h.session, h.seq, now_ms);

    if (hops == 0) {
        p->direct_rssi = rssi;
        p->last_direct_ms = now_ms;
        // Nearest path evaluation:
        // Direct path is prioritized when healthy (>= -82 dBm), if we were already direct,
        // if no relay path exists, or if direct signal is better than relay signal.
        if (rssi >= -82 || p->hops == 0 || (age_ms(now_ms, p->last_ms) > 3000) || rssi >= p->relay_rssi) {
            p->hops = 0;
            p->rssi = rssi;
            p->relay_id = 0;
            if (mac) memcpy(p->mac, mac, 6);
        }
    } else {
        // Relayed path evaluation:
        p->relay_rssi = rssi;
        p->relay_id = relay_id;
        // Seamlessly switch to relay if direct link is absent/stale (> 3s),
        // or if direct link has degraded (<-85 dBm) and relay provides a significantly stronger link (+6 dB)
        bool direct_stale = (p->last_direct_ms == 0 || (age_ms(now_ms, p->last_direct_ms) > 3000));
        bool direct_weak = (p->direct_rssi < -85);
        if (is_new || direct_stale || (direct_weak && rssi > p->direct_rssi + 6)) {
            p->hops = hops;
            p->rssi = rssi;
            if (mac) memcpy(p->mac, mac, 6); // Next-hop MAC is the relay node
        }
    }
    p->last_ms = now_ms;
    return true;
}

void PeerTable::set_name(uint32_t id, const char* name) {
    if (Peer* p = find(id)) {
        strncpy(p->name, name, sizeof(p->name) - 1);
        p->name[sizeof(p->name) - 1] = 0;
    }
}

void PeerTable::set_talking(uint32_t id, bool on) {
    if (Peer* p = find(id)) p->talking = on;
}

void PeerTable::prune(uint32_t now_ms) {
    for (auto& p : peers_)
        if (p.used && !p.pinned && age_ms(now_ms, p.last_ms) > kPeerTimeoutMs) p = Peer();
}

int PeerTable::count() const {
    int n = 0;
    for (const auto& p : peers_) n += p.used;
    return n;
}

bool PeerTable::should_relay(uint32_t sender_id, int8_t rx_rssi, uint32_t now_ms) {
    if (repeater_mode_) {
        // A dedicated repeater forwards everything, however strong the links look to it -- but
        // only while somebody other than the sender is around to hear the copy. With two nodes
        // a relay reaches no one and just doubles the air time.
        for (const auto& p : peers_) {
            if (p.used && p.id != sender_id && age_ms(now_ms, p.last_ms) <= kPeerTimeoutMs) return true;
        }
        return false;
    }

    // Weak below kRelayWeakDbm; once relaying, a link has to reach kRelayStrongDbm to count as
    // good again.
    const int8_t limit = relay_needed_ ? kRelayStrongDbm : kRelayWeakDbm;
    int active_others = 0;
    bool needs_relay = false;
    for (const auto& p : peers_) {
        if (!p.used || p.id == sender_id) continue;
        if (age_ms(now_ms, p.last_ms) > kPeerTimeoutMs) continue;
        active_others++;
        // This other peer is reached via hops, or its downlink/uplink is weak: it needs a relay
        if (p.hops > 0 || p.rssi < limit || (p.uplink_rssi != 0 && p.uplink_rssi < limit)) {
            needs_relay = true;
        }
    }
    // No other active peers around: relaying is pointless
    if (active_others == 0) {
        relay_needed_ = false;
        return false;
    }
    // If the sender was heard weakly, we act as a bridge
    if (rx_rssi < limit) needs_relay = true;
    relay_needed_ = needs_relay;
    return needs_relay;
}

void PeerTable::set_session_floor(uint32_t id, uint32_t session) {
    if (Peer* p = find(id)) p->replay.set_floor(session);
}

uint32_t PeerTable::heard_session(uint32_t id) const {
    for (const auto& p : peers_)
        if (p.used && p.id == id) return p.replay.session();
    return 0;
}

const Peer* PeerTable::get_nearest_peer_path(uint32_t id) const {
    for (const auto& p : peers_) {
        if (p.used && p.id == id) return &p;
    }
    return nullptr;
}

bool PeerTable::has_weak_or_remote_peer(uint32_t now_ms, int8_t weak_rssi_dbm) const {
    for (const auto& p : peers_) {
        if (!p.used) continue;
        if (age_ms(now_ms, p.last_ms) > kPeerTimeoutMs) continue;
        if (p.hops > 0 || p.rssi < weak_rssi_dbm || (p.uplink_rssi != 0 && p.uplink_rssi < weak_rssi_dbm)) {
            return true;
        }
    }
    return false;
}

void PeerTable::seed_pinned(uint32_t id, const uint8_t* mac, const char* name, uint32_t now_ms) {
    Peer* p = find(id);
    const bool was_known = (p != nullptr);
    if (!p) p = slot_for(id, now_ms);
    if (!p) return;
    p->pinned = true;
    p->hops = 0;
    // A freshly seeded paired peer has not been heard yet: mark it stale (unsigned wrap is
    // intentional) so radar/status/unicast don't treat a powered-off peer as present.
    if (!was_known) p->last_ms = now_ms - (kPeerTimeoutMs + 1);
    if (mac) memcpy(p->mac, mac, 6);
    if (name && name[0]) {
        strncpy(p->name, name, sizeof(p->name) - 1);
        p->name[sizeof(p->name) - 1] = 0;
    }
}

void PeerTable::set_whitelist(const uint32_t* ids, int count) {
    whitelist_count_ = 0;
    if (!ids || count <= 0) return;
    for (int i = 0; i < count && whitelist_count_ < kMaxPeers; i++) {
        if (ids[i] != 0) whitelist_[whitelist_count_++] = ids[i];
    }
}

bool PeerTable::is_allowed(uint32_t id) const {
    if (whitelist_count_ == 0) return true;
    for (int i = 0; i < whitelist_count_; i++) {
        if (whitelist_[i] == id) return true;
    }
    return false;
}

bool RelayQueue::push(const uint8_t* frame, size_t len, uint32_t due_ms) {
    Header h;
    if (!read_header(frame, len, h, kMaxFrameV1)) return false;
    if (h.ttl == 0) return false;  // exhausted TTL: never relay
    for (auto& it : items_) {
        if (it.used) continue;
        it.used = true;
        it.due = due_ms;
        it.sender = h.sender;
        it.session = h.session;
        it.seq = h.seq;
        it.len = static_cast<uint16_t>(len);
        memcpy(it.data, frame, len);
        return true;
    }
    return false;  // full: drop the relay, never block the radio
}

void RelayQueue::cancel(const uint8_t* frame, size_t len) {
    Header h;
    if (!read_header(frame, len, h, kMaxFrameV1)) return;
    for (auto& it : items_) {
        if (!it.used || it.sender != h.sender || it.session != h.session || it.seq != h.seq) continue;
        if (it.len != len) continue;
        // Compare all bytes except byte 3 (TTL), which relays decrement legitimately.
        // A forged header with a different TTL cannot therefore cancel real relays.
        if (memcmp(it.data, frame, 3) == 0 && memcmp(it.data + 4, frame + 4, len - 4) == 0)
            it.used = false;
    }
}

size_t RelayQueue::pop_due(uint32_t now_ms, uint8_t* out) {
    Item* best = nullptr;
    for (auto& it : items_)
        if (it.used && static_cast<int32_t>(now_ms - it.due) >= 0 &&
            (!best || static_cast<int32_t>(it.due - best->due) < 0))
            best = &it;
    if (!best) return 0;
    best->used = false;
    memcpy(out, best->data, best->len);
    return best->len;
}

int RelayQueue::size() const {
    int n = 0;
    for (const auto& it : items_) n += it.used;
    return n;
}

TxPriority classify_tx_priority(uint8_t msg_type, size_t plain_len) {
    // Guardrail: >250 B ESP-NOW v2.0 frames are strictly restricted to Bulk priority.
    if (plain_len > kMaxPlainV1) return TxPriority::Bulk;
    switch (msg_type) {
        case MSG_DISTRESS:
        case MSG_CHANNEL_SWITCH:
        case MSG_CONFIG:
        case MSG_PAIR_BEACON:
        case MSG_PAIR_ACK:
        case MSG_PAIR_SYNC:
            return TxPriority::High;
        case MSG_AUDIO:
        case MSG_VOICE:
        case MSG_PING:
        case MSG_PONG:
        case MSG_JOIN:
        case MSG_LEAVE:
        case MSG_RANGE_REQ:
        case MSG_RANGE_RESP:
            return TxPriority::Realtime;
        case MSG_VOICEMAIL:
        case MSG_BEACON:
        default:
            return TxPriority::Bulk;
    }
}

uint32_t compute_retry_backoff_ms(uint8_t attempt, uint32_t rand_val) {
    uint32_t window = 4u;
    if (attempt == 1) window = 8u;
    else if (attempt >= 2) window = 16u;
    return 1u + (rand_val % window);
}

}  // namespace wt
