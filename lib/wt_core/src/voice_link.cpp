#include "voice_link.hpp"

#include <cstring>

namespace wt {

bool FecPairer::push(const AudioPayload& a, AudioFecPayload& out) {
    if (!a.data || a.data_len != kAdpcmBytes) {
        have_ = false;
        return false;
    }
    if (!have_ || a.voice_id != voice_) {
        memcpy(data_, a.data, kAdpcmBytes);
        voice_ = a.voice_id;
        frame_ = a.frame_no;
        pred_ = a.adpcm_pred;
        index_ = a.adpcm_index;
        have_ = true;
        return false;
    }
    for (size_t i = 0; i < kAdpcmBytes; i++) parity_[i] = data_[i] ^ a.data[i];
    out.voice_id = a.voice_id;
    out.frame_a = frame_;
    out.frame_b = a.frame_no;
    out.pred_a = pred_;
    out.index_a = index_;
    out.pred_b = a.adpcm_pred;
    out.index_b = a.adpcm_index;
    out.parity = parity_;
    out.parity_len = kAdpcmBytes;
    have_ = false;
    return true;
}

void VoiceSender::reset() {
    count_ = 0;
    head_ = 0;
    fec_.reset();
}

int VoiceSender::on_frame(const AudioPayload& a, VoicePkt out[2]) {
    if (count_ > 0 && a.voice_id != voice_) reset();  // a new over: copies of the old one are moot
    voice_ = a.voice_id;
    int n = 0;
    if (mode_ == Mode::Resend && count_ == kResendDelayFrames) {
        out[n] = ring_[head_];  // oldest stored frame goes out first
        out[n++].redundant = true;
        count_--;
        head_ = (head_ + 1) % kResendDelayFrames;
    }
    VoicePkt& f = out[n++];
    f.type = MSG_AUDIO;
    f.redundant = false;
    f.len = static_cast<uint8_t>(write_audio(a, f.data, sizeof f.data));
    if (mode_ == Mode::Resend) {
        ring_[(head_ + count_) % kResendDelayFrames] = f;
        count_++;
    } else if (mode_ == Mode::Parity) {
        AudioFecPayload fp;
        if (fec_.push(a, fp)) {
            VoicePkt& p = out[n++];
            p.type = MSG_AUDIO_FEC;
            p.redundant = true;
            p.len = static_cast<uint8_t>(write_audio_fec(fp, p.data, sizeof p.data));
        }
    }
    return n;
}

int VoiceSender::flush(VoicePkt& out) {
    if (count_ == 0) return 0;
    out = ring_[head_];
    out.redundant = true;
    count_--;
    head_ = (head_ + 1) % kResendDelayFrames;
    return 1;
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

void StreamStats::on_fec(uint16_t frame_a, uint16_t frame_b) {
    if (!started_) return;
    // Parity is sent right after frame b, so b may be newer than anything heard (b was lost).
    advance_to(frame_b);
    int ba = back_of(frame_a), bb = back_of(frame_b);
    if (ba < 0 || ba >= kWindow || bb < 0 || bb >= kWindow) return;
    bool ha = has(ba), hb = has(bb);
    if (ha == hb) return;  // both here (nothing to do) or both lost (cannot recover)
    set(ha ? bb : ba);
    recovered_++;
}

}  // namespace wt
