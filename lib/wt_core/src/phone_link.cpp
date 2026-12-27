#include "phone_link.hpp"

#include <cstring>

namespace wt {
namespace phone {
namespace {

void put16(uint8_t* p, uint16_t v) { p[0] = static_cast<uint8_t>(v); p[1] = static_cast<uint8_t>(v >> 8); }
void put32(uint8_t* p, uint32_t v) { put16(p, static_cast<uint16_t>(v)); put16(p + 2, static_cast<uint16_t>(v >> 16)); }
uint16_t get16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t get32(const uint8_t* p) { return get16(p) | (static_cast<uint32_t>(get16(p + 2)) << 16); }

void put_fix(uint8_t* p, const Fix& f) {
    put32(p, static_cast<uint32_t>(f.lat_e7));
    put32(p + 4, static_cast<uint32_t>(f.lon_e7));
    put16(p + 8, static_cast<uint16_t>(f.alt_m));
    put16(p + 10, f.acc_m);
    put16(p + 12, f.heading_cdeg);
}
Fix get_fix(const uint8_t* p) {
    Fix f;
    f.lat_e7 = static_cast<int32_t>(get32(p));
    f.lon_e7 = static_cast<int32_t>(get32(p + 4));
    f.alt_m = static_cast<int16_t>(get16(p + 8));
    f.acc_m = get16(p + 10);
    f.heading_cdeg = get16(p + 12);
    return f;
}
void put_name(uint8_t* p, const char* name) {
    size_t n = strnlen(name, 11);
    memset(p, 0, 12);
    memcpy(p, name, n);
}

}  // namespace

bool read_command(const uint8_t* in, size_t len, Command& c) {
    if (!in || len < 1) return false;
    c = Command();
    c.type = in[0];
    switch (c.type) {
        case CMD_HELLO:
            if (len != 2) return false;
            c.version = in[1];
            return true;
        case CMD_PTT:
        case CMD_SOS:
            if (len != 2 || in[1] > 1) return false;
            c.on = in[1] != 0;
            return true;
        case CMD_POSITION: {
            if (len != 15) return false;
            c.fix = get_fix(in + 1);
            if (c.fix.heading_cdeg != kHeadingUnknown && c.fix.heading_cdeg >= 36000) return false;
            return position_valid(to_payload(0, c.fix, false, 0));
        }
        case CMD_PING:
            return len == 1;
        case CMD_SET_NAME: {
            if (len < 2 || len > 12) return false;
            for (size_t i = 1; i < len; i++)
                if (in[i] < 0x20 || in[i] > 0x7E) return false;  // printable ASCII, as the console
            memcpy(c.name, in + 1, len - 1);
            return true;
        }
        default:
            return false;
    }
}

size_t write_state(const NodeState& s, uint8_t* out, size_t max) {
    if (max < kStateLen) return 0;
    out[0] = EVT_STATE;
    out[1] = kVersion;
    put32(out + 2, s.self_id);
    out[6] = s.channel;
    out[7] = s.flags;
    put16(out + 8, s.voltage_mv);
    put32(out + 10, s.sos_peer);
    put_name(out + 14, s.name);
    return kStateLen;
}

size_t write_peer(const PeerInfo& p, uint8_t* out, size_t max) {
    const bool pos = (p.flags & kPeerHasPos) != 0;
    const size_t n = pos ? kPeerPosLen : kPeerLen;
    if (max < n) return 0;
    out[0] = EVT_PEER;
    put32(out + 1, p.id);
    out[5] = p.flags;
    out[6] = static_cast<uint8_t>(p.rssi);
    out[7] = p.hops;
    put16(out + 8, p.age_s);
    put16(out + 10, p.voltage_mv);
    put_name(out + 12, p.name);
    if (pos) {
        put_fix(out + 24, p.fix);
        put16(out + 38, p.pos_age_s);
    }
    return n;
}

size_t write_peer_gone(uint32_t id, uint8_t* out, size_t max) {
    if (max < 5) return 0;
    out[0] = EVT_PEER_GONE;
    put32(out + 1, id);
    return 5;
}

size_t write_pong(uint32_t id, uint16_t rtt_ms, int8_t rssi, uint8_t hops, uint8_t* out, size_t max) {
    if (max < 9) return 0;
    out[0] = EVT_PONG;
    put32(out + 1, id);
    put16(out + 5, rtt_ms);
    out[7] = static_cast<uint8_t>(rssi);
    out[8] = hops;
    return 9;
}

size_t write_audio(uint8_t seq, const AdpcmState& state, const uint8_t* data, uint8_t* out, size_t max) {
    if (max < kAudioMsgLen) return 0;
    out[0] = seq;
    put16(out + 1, static_cast<uint16_t>(state.predictor));
    out[3] = static_cast<uint8_t>(state.index);
    memcpy(out + kAudioHdrLen, data, kAdpcmBytes);
    return kAudioMsgLen;
}

bool read_audio(const uint8_t* in, size_t len, uint8_t& seq, AdpcmState& state, const uint8_t*& data) {
    if (!in || len != kAudioMsgLen || in[3] > 88) return false;
    seq = in[0];
    state.predictor = static_cast<int16_t>(get16(in + 1));
    state.index = static_cast<int8_t>(in[3]);
    data = in + kAudioHdrLen;
    return true;
}

PositionPayload to_payload(uint32_t sender, const Fix& f, bool sos, uint32_t fix_age_ms) {
    PositionPayload p = {};
    p.sender = sender;
    p.lat_e7 = f.lat_e7;
    p.lon_e7 = f.lon_e7;
    p.alt_m = f.alt_m;
    p.acc_m = f.acc_m;
    p.heading_cdeg = f.heading_cdeg;
    p.flags = sos ? kPosFlagSos : 0;
    uint32_t s = fix_age_ms / 1000;
    p.age_s = static_cast<uint8_t>(s > 255 ? 255 : s);
    return p;
}

bool PositionTable::put(const PositionPayload& p, uint32_t now_ms) {
    if (!position_valid(p) || p.sender == 0) return false;
    Entry* slot = nullptr;
    for (auto& e : e_)
        if (e.used && e.pos.sender == p.sender) { slot = &e; break; }
    if (!slot)
        for (auto& e : e_)
            if (!e.used) { slot = &e; break; }
    if (!slot) {
        slot = &e_[0];
        for (auto& e : e_)
            if (age_ms(now_ms, e.rx_ms) > age_ms(now_ms, slot->rx_ms)) slot = &e;
    }
    slot->used = true;
    slot->pos = p;
    slot->rx_ms = now_ms;
    return true;
}

const PositionTable::Entry* PositionTable::find(uint32_t id) const {
    for (const auto& e : e_)
        if (e.used && e.pos.sender == id) return &e;
    return nullptr;
}

uint16_t PositionTable::age_s(const Entry& e, uint32_t now_ms) {
    uint32_t s = e.pos.age_s + age_ms(now_ms, e.rx_ms) / 1000;
    return static_cast<uint16_t>(s > 65535 ? 65535 : s);
}

void PositionTable::forget(uint32_t id) {
    for (auto& e : e_)
        if (e.used && e.pos.sender == id) e.used = false;
}

void MicBuffer::push(const int16_t* pcm, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (count_ == kCap) {  // cannot happen while the limit below holds; keep the ring safe
            head_ = (head_ + 1) % kCap;
            count_--;
        }
        buf_[(head_ + count_) % kCap] = pcm[i];
        count_++;
    }
    if (count_ > kMaxSamples) {  // reader stalled or the phone runs fast: keep the newest audio
        size_t drop = count_ - kStartSamples;
        head_ = (head_ + drop) % kCap;
        count_ -= drop;
        dropped_ += static_cast<uint32_t>(drop);
    }
}

bool MicBuffer::pull(int16_t out[kChunk]) {
    if (!playing_ && count_ >= kStartSamples) playing_ = true;
    if (playing_ && count_ < kChunk) {
        playing_ = false;  // ran dry (or the over ended): wait for a full start level again
        count_ = 0;
        underruns_++;
    }
    if (!playing_) {
        memset(out, 0, kChunk * sizeof(int16_t));
        return false;
    }
    for (size_t i = 0; i < kChunk; i++) out[i] = buf_[(head_ + i) % kCap];
    head_ = (head_ + kChunk) % kCap;
    count_ -= kChunk;
    return true;
}

}  // namespace phone
}  // namespace wt
