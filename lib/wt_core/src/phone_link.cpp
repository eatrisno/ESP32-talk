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
// 1..11 printable ASCII characters (as the console's `name`), copied terminated.
bool get_name(const uint8_t* in, size_t n, char out[12]) {
    if (n < 1 || n > 11) return false;
    for (size_t i = 0; i < n; i++)
        if (in[i] < 0x20 || in[i] > 0x7E) return false;
    memset(out, 0, 12);
    memcpy(out, in, n);
    return true;
}

}  // namespace

bool read_command(const uint8_t* in, size_t len, Command& c) {
    if (!in || len < 1) return false;
    c = Command();
    c.type = in[0];
    switch (c.type) {
        case CMD_HELLO:
            if (len < 7) return false;
            c.version = in[1];
            c.member = get32(in + 2);
            return c.member != 0 && get_name(in + 6, len - 6, c.name);
        case CMD_PTT:
        case CMD_SOS:
            if (len != 2 || in[1] > 1) return false;
            c.on = in[1] != 0;
            return true;
        case CMD_POSITION: {
            if (len != 15) return false;
            c.fix = get_fix(in + 1);
            if (c.fix.heading_cdeg != kHeadingUnknown && c.fix.heading_cdeg >= 36000) return false;
            return position_valid(c.fix.lat_e7, c.fix.lon_e7);
        }
        case CMD_PING:
            return len == 1;
        case CMD_SET_NAME:
            return get_name(in + 1, len - 1, c.name);
        case CMD_TEXT: {
            if (len < 6 || len > 5 + kMaxTextBytes) return false;
            c.msg_id = get32(in + 1);
            c.text_len = static_cast<uint8_t>(len - 5);
            memcpy(c.text, in + 5, c.text_len);
            return true;
        }
        default:
            return false;
    }
}

size_t write_text(uint32_t node, uint32_t member, uint32_t msg_id, uint16_t age_s, const uint8_t* text,
                  size_t len, uint8_t* out, size_t max) {
    if (!text || len == 0 || len > kMaxTextBytes || max < kTextEvtHdr + len) return 0;
    out[0] = EVT_TEXT;
    put32(out + 1, node);
    put32(out + 5, member);
    put32(out + 9, msg_id);
    put16(out + 13, age_s);
    memcpy(out + kTextEvtHdr, text, len);
    return kTextEvtHdr + len;
}

size_t write_text_payload(uint32_t sender, uint32_t member, uint32_t msg_id, const uint8_t* text,
                          size_t len, uint8_t* out, size_t max) {
    if (!text || len == 0 || len > kMaxTextBytes || max < kTextHdr + len) return 0;
    put32(out, sender);
    put32(out + 4, member);
    put32(out + 8, msg_id);
    memcpy(out + kTextHdr, text, len);
    return kTextHdr + len;
}

bool read_text_payload(const uint8_t* in, size_t len, uint32_t& sender, uint32_t& member,
                       uint32_t& msg_id, const uint8_t*& text, size_t& text_len) {
    if (!in || len <= kTextHdr || len > kTextHdr + kMaxTextBytes) return false;
    sender = get32(in);
    member = get32(in + 4);
    msg_id = get32(in + 8);
    text = in + kTextHdr;
    text_len = len - kTextHdr;
    return true;
}

bool is_ping(const uint8_t* text, size_t len, uint32_t& target) {
    if (!text || len != kPingLen || (text[0] != kPingAsk && text[0] != kPingAnswer)) return false;
    target = get32(text + 1);
    return true;
}

bool BeaconPolicy::due(uint32_t since_last_ms, bool urgent, bool sos, bool moved, bool voice_on_air) const {
    if (sos) return urgent || since_last_ms >= sos_ms;
    if (voice_on_air && since_last_ms < hold_max_ms) return false;  // also holds an urgent one
    if (urgent) return true;
    return since_last_ms >= (moved ? fast_ms : slow_ms);
}

bool BeaconPolicy::moved(const Fix& last_sent, const Fix& now, bool had_fix, bool has_fix) const {
    if (had_fix != has_fix) return true;
    if (!has_fix) return false;
    int64_t dlat = static_cast<int64_t>(now.lat_e7) - last_sent.lat_e7;
    int64_t dlon = static_cast<int64_t>(now.lon_e7) - last_sent.lon_e7;
    if (dlat < 0) dlat = -dlat;
    if (dlon < 0) dlon = -dlon;
    return dlat >= move_e7 || dlon >= move_e7;
}

bool TextLog::add(uint32_t sender, uint32_t member, uint32_t id, const uint8_t* text, size_t len,
                  uint32_t now_ms) {
    if (!text || len == 0 || len > kMaxTextBytes || sender == 0 || member == 0) return false;
    for (const auto& s : seen_)
        if (s.used && s.member == member && s.id == id) return false;
    seen_[seen_next_] = {member, id, true};
    seen_next_ = (seen_next_ + 1) % kSeen;
    Msg& m = keep_[(next_ - 1) % kKeep];  // overwrites the oldest once the ring is full
    m.serial = next_++;
    m.sender = sender;
    m.member = member;
    m.id = id;
    m.rx_ms = now_ms;
    m.len = static_cast<uint8_t>(len);
    memcpy(m.text, text, len);
    return true;
}

const TextLog::Msg* TextLog::next_after(uint32_t serial) const {
    const Msg* best = nullptr;
    for (const auto& m : keep_)
        if (m.serial > serial && (!best || m.serial < best->serial)) best = &m;
    return best;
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
    if (max < kPeerLen) return 0;
    out[0] = EVT_PEER;
    put32(out + 1, p.id);
    out[5] = p.flags;
    out[6] = static_cast<uint8_t>(p.rssi);
    out[7] = p.hops;
    put16(out + 8, p.age_s);
    put16(out + 10, p.voltage_mv);
    put_name(out + 12, p.name);
    put32(out + 24, p.hops ? p.relay : 0);
    return kPeerLen;
}

size_t write_member(const MemberInfo& m, uint8_t* out, size_t max) {
    const bool fix = (m.flags & kMemberEvtFix) != 0;
    const size_t n = fix ? kMemberFixLen : kMemberLen;
    if (max < n) return 0;
    out[0] = EVT_MEMBER;
    put32(out + 1, m.node);
    put32(out + 5, m.member);
    out[9] = m.flags;
    put16(out + 10, m.age_s);
    put_name(out + 12, m.name);
    if (fix) {
        put_fix(out + 24, m.fix);
        put16(out + 38, m.pos_age_s);
    }
    return n;
}

size_t write_member_gone(uint32_t member, uint8_t* out, size_t max) {
    if (max < 5) return 0;
    out[0] = EVT_MEMBER_GONE;
    put32(out + 1, member);
    return 5;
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

MemberPayload to_payload(uint32_t sender, uint32_t member, const char* name, const Fix* fix,
                         uint8_t flags, uint32_t fix_age_ms) {
    MemberPayload p = {};
    p.sender = sender;
    p.member = member;
    p.flags = flags & (kMemberSos | kMemberTalking);
    p.acc_m = 0xFFFF;
    p.heading_cdeg = kHeadingUnknown;
    if (fix) {
        p.lat_e7 = fix->lat_e7;
        p.lon_e7 = fix->lon_e7;
        p.alt_m = fix->alt_m;
        p.acc_m = fix->acc_m;
        p.heading_cdeg = fix->heading_cdeg;
        p.flags |= kMemberFix;
        uint32_t s = fix_age_ms / 1000;
        p.age_s = static_cast<uint8_t>(s > 255 ? 255 : s);
    }
    if (name) memcpy(p.name, name, strnlen(name, sizeof p.name - 1));
    return p;
}

bool MemberTable::put(const MemberPayload& in, uint32_t now_ms) {
    if (in.member == 0 || in.sender == 0) return false;
    if ((in.flags & kMemberFix) && !position_valid(in.lat_e7, in.lon_e7)) return false;
    Entry* slot = nullptr;
    for (auto& e : e_)
        if (e.used && e.m.member == in.member) { slot = &e; break; }
    if (!slot)
        for (auto& e : e_)
            if (!e.used) { slot = &e; break; }
    if (!slot) {
        slot = &e_[0];
        for (auto& e : e_)
            if (age_ms(now_ms, e.rx_ms) > age_ms(now_ms, slot->rx_ms)) slot = &e;
    }
    slot->used = true;
    slot->m = in;
    slot->m.name[sizeof slot->m.name - 1] = 0;
    slot->rx_ms = now_ms;
    return true;
}

const MemberTable::Entry* MemberTable::find(uint32_t member) const {
    for (const auto& e : e_)
        if (e.used && e.m.member == member) return &e;
    return nullptr;
}

uint16_t MemberTable::fix_age_s(const Entry& e, uint32_t now_ms) {
    uint32_t s = e.m.age_s + age_ms(now_ms, e.rx_ms) / 1000;
    return static_cast<uint16_t>(s > 65535 ? 65535 : s);
}

int MemberTable::prune(uint32_t now_ms, uint32_t max_age_ms, uint32_t* gone, int max) {
    int n = 0;
    for (auto& e : e_) {
        if (!e.used || age_ms(now_ms, e.rx_ms) <= max_age_ms) continue;
        if (n >= max) break;  // the rest go at the next call
        gone[n++] = e.m.member;
        e.used = false;
    }
    return n;
}

void MemberTable::forget(uint32_t member) {
    for (auto& e : e_)
        if (e.used && e.m.member == member) e.used = false;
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
