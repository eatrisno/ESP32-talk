#include "voice_link.hpp"

#include <cstring>

namespace wt {

const VoiceFrame* VoiceSender::stored(uint16_t frame_no) {
    for (int i = 0; i < count_; i++) {
        Stored& x = ring_[(head_ + i) % kMaxCopyAge];
        if (x.f.frame_no == frame_no) {
            x.f.data = x.bytes;
            return &x.f;
        }
    }
    return nullptr;
}

int VoiceSender::on_frame(const VoiceFrame& f, VoicePkt out[2]) {
    if (count_ > 0 && f.voice_id != voice_) reset();  // a new over: copies of the old one are moot
    voice_ = f.voice_id;
    int n = 0;
    VoiceFrame copies[kCopies];
    int nc = 0;
    for (int i = 1; i <= kCopies; i++) {
        const VoiceFrame* c = stored(static_cast<uint16_t>(f.frame_no - i * kCopyDelayFrames));
        if (!c) break;
        copies[nc++] = *c;
    }
    VoicePkt& p = out[n];
    p.type = MSG_VOICE;
    p.redundant = false;
    p.len = static_cast<uint8_t>(write_voice(f, copies, nc, p.data, sizeof p.data));
    if (!p.len && nc > 0) {
        // Too large together (ADPCM): the oldest copy alone, first, then the frame alone.
        VoicePkt& c = out[n];
        c.type = MSG_VOICE;
        c.redundant = true;
        c.len = static_cast<uint8_t>(write_voice(copies[nc - 1], nullptr, 0, c.data, sizeof c.data));
        if (c.len) n++;
        VoicePkt& q = out[n];
        q.type = MSG_VOICE;
        q.redundant = false;
        q.len = static_cast<uint8_t>(write_voice(f, nullptr, 0, q.data, sizeof q.data));
        if (q.len) n++;
    } else if (p.len) {
        n++;
    }
    if (f.data && f.len <= kMaxCodedBytes) {
        if (count_ == kMaxCopyAge) {  // forget the oldest
            head_ = (head_ + 1) % kMaxCopyAge;
            count_--;
        }
        Stored& s = ring_[(head_ + count_) % kMaxCopyAge];
        s.f = f;
        memcpy(s.bytes, f.data, f.len);
        s.f.data = s.bytes;
        count_++;
    }
    return n;
}

int VoiceSender::flush(VoicePkt& out) {
    // End of an over: the last frames have not had all their copies yet; send each once more.
    while (count_ > 0) {
        Stored& old = ring_[head_];
        old.f.data = old.bytes;
        count_--;
        head_ = (head_ + 1) % kMaxCopyAge;
        out.type = MSG_VOICE;
        out.redundant = true;
        out.len = static_cast<uint8_t>(write_voice(old.f, nullptr, 0, out.data, sizeof out.data));
        if (out.len) return 1;
    }
    return 0;
}

void StreamStats::advance_to(uint16_t frame_no) {
    if (!started_) {
        started_ = true;
        newest_ = frame_no;
        bits_ = 0;
        expected_ = 1;
        return;
    }
    int d = static_cast<int16_t>(frame_no - newest_);
    if (d <= 0) return;
    bits_ = d >= kWindow ? 0 : bits_ << d;
    newest_ = frame_no;
    expected_ += static_cast<uint32_t>(d);
}

void StreamStats::on_frame(uint16_t frame_no) {
    advance_to(frame_no);
    int back = back_of(frame_no);
    if (back < 0 || back >= kWindow) return;  // older than the window: ignore
    if (has(back)) {
        dups_++;
        return;
    }
    set(back);
    received_++;
    if (back > 0) late_++;
    if (back == 0) {
        // Missing run just before the newest frame (positions before the stream start excluded).
        uint16_t run = 0;
        for (int i = 1; i < kWindow && static_cast<uint32_t>(i) < expected_ && !has(i); i++) run++;
        if (run > max_gap_) max_gap_ = run;
    }
}

}  // namespace wt
