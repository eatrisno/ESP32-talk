#include "protocol.hpp"

#include <cstring>

namespace wt {
namespace {

void put32(uint8_t* p, uint32_t v) {
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}
uint32_t get32(const uint8_t* p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

}  // namespace

void write_header(const Header& h, uint8_t* out) {
    out[0] = kMagic;
    out[1] = kProtoVersion;
    out[2] = h.type;
    out[3] = h.ttl;
    put32(out + 4, h.sender);
    put32(out + 8, h.session);
    put32(out + 12, h.seq);
}

bool read_header(const uint8_t* in, size_t len, Header& h, size_t max_frame) {
    if (!in || len < kHeaderLen + kTagLen || len > max_frame || len > kMaxFrameV2) return false;
    if (in[0] != kMagic || in[1] != kProtoVersion) return false;
    h.type = in[2];
    h.ttl = in[3];
    h.sender = get32(in + 4);
    h.session = get32(in + 8);
    h.seq = get32(in + 12);
    return true;
}

void make_nonce(const Header& h, uint8_t nonce[kNonceLen]) {
    put32(nonce, h.sender);
    put32(nonce + 4, h.session);
    put32(nonce + 8, h.seq);
}

void make_aad(const uint8_t* header, uint8_t aad[kHeaderLen]) {
    memcpy(aad, header, kHeaderLen);
    aad[3] = 0;  // ttl is the only field a relay changes
}

size_t write_voicemail_batch(const VoicemailBatchHeader& hdr, const VoicemailBatchItem* items,
                             uint8_t count, uint8_t* out, size_t max) {
    if (!out || !items || count == 0 || count > kMaxVmBatchFrames) return 0;
    size_t need = sizeof(VoicemailBatchHeader) + static_cast<size_t>(count) * sizeof(VoicemailBatchItem);
    if (need > max || need > kMaxPlainV2) return 0;
    VoicemailBatchHeader h = hdr;
    h.magic = kVmBatchMagic;
    h.batch_count = count;
    memcpy(out, &h, sizeof(h));
    memcpy(out + sizeof(h), items, static_cast<size_t>(count) * sizeof(VoicemailBatchItem));
    return need;
}

bool read_voicemail_batch(const uint8_t* in, size_t len, VoicemailBatchHeader& hdr,
                          const VoicemailBatchItem*& items) {
    if (!in || len < sizeof(VoicemailBatchHeader) + sizeof(VoicemailBatchItem) || len > kMaxPlainV2) {
        return false;
    }
    if (in[0] != kVmBatchMagic) return false;
    memcpy(&hdr, in, sizeof(hdr));
    if (hdr.batch_count == 0 || hdr.batch_count > kMaxVmBatchFrames) return false;
    size_t need = sizeof(VoicemailBatchHeader) + static_cast<size_t>(hdr.batch_count) * sizeof(VoicemailBatchItem);
    if (len != need) return false;
    items = reinterpret_cast<const VoicemailBatchItem*>(in + sizeof(VoicemailBatchHeader));
    return true;
}

size_t write_audio(const AudioPayload& a, uint8_t* out, size_t max) {
    if (kAudioHdr + a.data_len > max) return 0;
    out[0] = a.voice_id;
    out[1] = a.frame_no;
    out[2] = a.frame_no >> 8;
    out[3] = static_cast<uint16_t>(a.adpcm_pred);
    out[4] = static_cast<uint16_t>(a.adpcm_pred) >> 8;
    out[5] = a.adpcm_index;
    memcpy(out + kAudioHdr, a.data, a.data_len);
    return kAudioHdr + a.data_len;
}

bool read_audio(const uint8_t* in, size_t len, AudioPayload& a) {
    if (len < kAudioHdr + 1) return false;
    a.voice_id = in[0];
    a.frame_no = static_cast<uint16_t>(in[1] | (in[2] << 8));
    a.adpcm_pred = static_cast<int16_t>(in[3] | (in[4] << 8));
    a.adpcm_index = in[5];
    if (a.adpcm_index > 88) return false;
    a.data = in + kAudioHdr;
    a.data_len = len - kAudioHdr;
    return true;
}

bool ReplayWindow::fresh(uint32_t session, uint32_t seq) const {
    if (session < floor_) return false;
    if (!init_ || session > session_) return true;
    if (session < session_) return false;
    if (seq > top_) return true;
    uint32_t back = top_ - seq;
    return back < 64 && !(bits_ & (1ULL << back));
}

bool ReplayWindow::accept(uint32_t session, uint32_t seq) {
    if (!fresh(session, seq)) return false;
    if (!init_ || session > session_) {
        init_ = true;
        session_ = session;
        top_ = seq;
        bits_ = ~0ULL;  // everything before the first frame heard counts as seen
        return true;
    }
    if (seq > top_) {
        uint32_t shift = seq - top_;
        bits_ = shift >= 64 ? 1 : (bits_ << shift) | 1;
        top_ = seq;
        return true;
    }
    uint32_t back = top_ - seq;
    if (back >= 64) return false;
    uint64_t m = 1ULL << back;
    if (bits_ & m) return false;
    bits_ |= m;
    return true;
}

namespace {
bool coded_len_ok(uint8_t codec, size_t len, const uint8_t* data) {
    if (codec == CODEC_ADPCM) return len == kAdpcmCodedBytes && data[2] <= 88;
    if (codec == CODEC_OPUS) return len >= 1 && len <= kMaxCodedBytes;
    return false;
}
}  // namespace

size_t write_voice(const VoiceFrame& f, const VoiceFrame* copy, int n, uint8_t* out, size_t max) {
    if (!f.data || !coded_len_ok(f.codec, f.len, f.data) || f.codec > 7 || n < 0 || n > 2) return 0;
    unsigned d = 0;
    if (n > 0) d = static_cast<uint16_t>(f.frame_no - copy[0].frame_no);
    if (n > 0 && (d < 1 || d > 7)) return 0;
    for (int i = 0; i < n; i++) {
        const VoiceFrame& c = copy[i];
        if (static_cast<uint16_t>(f.frame_no - c.frame_no) != d * (i + 1) || c.voice_id != f.voice_id ||
            c.codec != f.codec || c.len != f.len || !c.data)
            return 0;
    }
    size_t total = kVoiceHdr + static_cast<size_t>(f.len) * (1 + n);
    if (total > max) return 0;
    out[0] = f.voice_id;
    out[1] = f.frame_no;
    out[2] = f.frame_no >> 8;
    out[3] = static_cast<uint8_t>(f.codec | n << 3 | d << 5);
    memcpy(out + kVoiceHdr, f.data, f.len);
    for (int i = 0; i < n; i++) memcpy(out + kVoiceHdr + f.len * (1 + i), copy[i].data, f.len);
    return total;
}

bool read_voice(const uint8_t* in, size_t len, VoicePacket& p) {
    if (len < kVoiceHdr + 1) return false;
    uint8_t codec = in[3] & 0x07, n = (in[3] >> 3) & 0x03, d = in[3] >> 5;
    if (n > 2 || (n > 0 && d == 0)) return false;
    size_t body = len - kVoiceHdr;
    if (body % (1 + n)) return false;
    size_t flen = body / (1 + n);
    if (flen > kMaxCodedBytes) return false;
    p.frame.voice_id = in[0];
    p.frame.frame_no = static_cast<uint16_t>(in[1] | (in[2] << 8));
    p.frame.codec = codec;
    p.frame.len = static_cast<uint8_t>(flen);
    p.frame.data = in + kVoiceHdr;
    if (!coded_len_ok(codec, flen, p.frame.data)) return false;
    p.copies = n;
    for (int i = 0; i < n; i++) {
        p.copy[i] = p.frame;
        p.copy[i].frame_no = static_cast<uint16_t>(p.frame.frame_no - d * (i + 1));
        p.copy[i].data = in + kVoiceHdr + flen * (1 + i);
        if (!coded_len_ok(codec, flen, p.copy[i].data)) return false;
    }
    return true;
}

VoiceFrame adpcm_frame(const AudioPayload& a, uint8_t out[kAdpcmCodedBytes]) {
    VoiceFrame f;
    f.voice_id = a.voice_id;
    f.frame_no = a.frame_no;
    f.codec = CODEC_ADPCM;
    if (!a.data || a.data_len != kAdpcmBytes) return f;  // len 0: rejected downstream
    out[0] = static_cast<uint16_t>(a.adpcm_pred);
    out[1] = static_cast<uint16_t>(a.adpcm_pred) >> 8;
    out[2] = a.adpcm_index;
    memcpy(out + 3, a.data, kAdpcmBytes);
    f.len = kAdpcmCodedBytes;
    f.data = out;
    return f;
}

}  // namespace wt
