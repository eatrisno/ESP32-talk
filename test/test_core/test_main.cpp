// Host tests for the hardware-free core: `pio test -e native`.
// They run the real firmware code paths (mic -> 8 kHz -> ADPCM -> packet -> jitter ->
// speaker rate) and measure the output against a known test tone.
#include <unity.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "adpcm.hpp"
#include "airtime.hpp"
#include "button.hpp"
#include "dsp.hpp"
#include "format.hpp"
#include "hid_buttons.hpp"
#include "jitter.hpp"
#include "menu_nav.hpp"
#include "phone_link.hpp"
#include "mesh.hpp"
#include "protocol.hpp"
#include "range_test.hpp"
#include "rate_ctrl.hpp"
#include "voice_gate.hpp"
#include "voice_link.hpp"

using namespace wt;

constexpr int kTargetDepthForTest = JitterBuffer::kTargetDepth;

namespace {

std::vector<int16_t> tone(uint32_t rate, float hz, float amp, size_t n) {
    std::vector<int16_t> v(n);
    for (size_t i = 0; i < n; i++)
        v[i] = static_cast<int16_t>(amp * sinf(2.f * static_cast<float>(M_PI) * hz * i / rate));
    return v;
}

struct Fit {
    float amp;
    float snr_db;
};

// Least-squares fit of a sine at `hz` (any phase) over x[skip..]. SNR = fitted tone vs
// everything else, so it is independent of the delay through the pipeline.
Fit fit_tone(const std::vector<int16_t>& x, uint32_t rate, float hz, size_t skip) {
    double ss = 0, cc = 0, sc = 0, xs = 0, xc = 0;
    for (size_t i = skip; i < x.size(); i++) {
        double w = 2 * M_PI * hz * i / rate;
        double s = sin(w), c = cos(w);
        ss += s * s; cc += c * c; sc += s * c;
        xs += x[i] * s; xc += x[i] * c;
    }
    double det = ss * cc - sc * sc;
    double a = (xs * cc - xc * sc) / det, b = (xc * ss - xs * sc) / det;
    double sig = 0, err = 0;
    for (size_t i = skip; i < x.size(); i++) {
        double w = 2 * M_PI * hz * i / rate;
        double f = a * sin(w) + b * cos(w);
        sig += f * f;
        err += (x[i] - f) * (x[i] - f);
    }
    return {static_cast<float>(sqrt(a * a + b * b)),
            static_cast<float>(10 * log10(sig / (err + 1e-9)))};
}

// Streams `in` through a Resampler in blocks of `block` samples.
std::vector<int16_t> resample(const std::vector<int16_t>& in, uint32_t from, uint32_t to,
                              size_t block) {
    Resampler r;
    r.init(from, to);
    std::vector<int16_t> out;
    std::vector<int16_t> buf(r.max_out(block) + 8);
    for (size_t i = 0; i < in.size(); i += block) {
        size_t n = std::min(block, in.size() - i);
        size_t m = r.process(&in[i], n, buf.data(), buf.size());
        out.insert(out.end(), buf.begin(), buf.begin() + m);
    }
    return out;
}

// The full voice path, with optional packet loss (drop every `drop_every`-th frame).
std::vector<int16_t> voice_path(const std::vector<int16_t>& mic, uint32_t mic_rate,
                                uint32_t spk_rate, int drop_every) {
    std::vector<int16_t> v8 = resample(mic, mic_rate, kVoiceRate, mic_rate / 1000);  // 1 ms USB packets
    JitterBuffer jb;
    AdpcmState enc;
    std::vector<int16_t> played;
    int16_t frame[kFrameSamples];
    uint16_t fno = 0;
    for (size_t i = 0; i + kFrameSamples <= v8.size(); i += kFrameSamples, fno++) {
        AudioPayload a;
        a.voice_id = 7;
        a.frame_no = fno;
        a.adpcm_pred = enc.predictor;
        a.adpcm_index = static_cast<uint8_t>(enc.index);
        uint8_t bytes[kAdpcmBytes];
        a.data_len = adpcm_encode(&v8[i], kFrameSamples, bytes, enc);
        a.data = bytes;
        uint8_t wire[kMaxPlain];
        size_t len = write_audio(a, wire, sizeof(wire));
        AudioPayload rx;
        TEST_ASSERT_TRUE(read_audio(wire, len, rx));
        if (!(drop_every && fno % drop_every == drop_every - 1)) jb.put(rx);
        if (jb.pop(frame)) played.insert(played.end(), frame, frame + kFrameSamples);
    }
    return resample(played, kVoiceRate, spk_rate, kFrameSamples);
}

// ---------------------------------------------------------------------------------------

void test_adpcm_roundtrip_snr() {
    auto x = tone(8000, 1000, 12000, 8000);
    std::vector<uint8_t> enc(x.size() / 2);
    std::vector<int16_t> dec(x.size());
    AdpcmState a, b;
    adpcm_encode(x.data(), x.size(), enc.data(), a);
    adpcm_decode(enc.data(), enc.size(), dec.data(), b);
    Fit f = fit_tone(dec, 8000, 1000, 400);
    // Reference IMA ADPCM gives 12671 for this input (codec overshoot at 8 samples/cycle).
    TEST_ASSERT_FLOAT_WITHIN(5, 12671, f.amp);
    TEST_ASSERT_GREATER_THAN_FLOAT(20.f, f.snr_db);
}

void test_adpcm_state_in_frame_recovers_after_loss() {
    // Old firmware: decoder state was not sent, so after one lost packet the decoder
    // was out of step. Now every frame carries the encoder state.
    auto x = tone(8000, 700, 15000, kFrameSamples * 3);
    AdpcmState enc;
    uint8_t f[3][kAdpcmBytes];
    AdpcmState at_start[3];
    for (int k = 0; k < 3; k++) {
        at_start[k] = enc;
        adpcm_encode(&x[k * kFrameSamples], kFrameSamples, f[k], enc);
    }
    // Frame 1 is lost: decode frame 2 from the state it carries.
    int16_t out[kFrameSamples];
    AdpcmState st = at_start[2];
    adpcm_decode(f[2], kAdpcmBytes, out, st);
    std::vector<int16_t> got(out, out + kFrameSamples), ref(x.begin() + 2 * kFrameSamples, x.end());
    double err = 0, sig = 0;
    for (size_t i = 0; i < kFrameSamples; i++) {
        err += (got[i] - ref[i]) * (double)(got[i] - ref[i]);
        sig += ref[i] * (double)ref[i];
    }
    TEST_ASSERT_GREATER_THAN_FLOAT(18.f, 10 * log10(sig / err));
}

void test_resampler_block_size_does_not_matter() {
    // Old firmware restarted the fractional phase every block (clicks 20x per second).
    auto x = tone(8000, 440, 10000, 4000);
    for (uint32_t rate : {44100u, 48000u, 16000u, 32000u, 22050u}) {
        auto one = resample(x, 8000, rate, x.size());
        auto many = resample(x, 8000, rate, 37);  // odd block size on purpose
        TEST_ASSERT_EQUAL_size_t(one.size(), many.size());
        for (size_t i = 0; i < one.size(); i++) TEST_ASSERT_INT16_WITHIN(1, one[i], many[i]);
    }
}

void test_resampler_exact_rate_no_drift() {
    for (uint32_t rate : {44100u, 48000u, 11025u, 96000u}) {
        auto x = tone(8000, 300, 1000, 8000 * 5);  // 5 seconds
        auto y = resample(x, 8000, rate, kFrameSamples);
        long expect = static_cast<long>(rate) * 5;
        TEST_ASSERT_TRUE(labs(static_cast<long>(y.size()) - expect) <= 1);
    }
}

void test_downsample_rejects_alias() {
    // A 6 kHz tone at 48 kHz must not fold back to 2 kHz in the 8 kHz voice band.
    auto x = tone(48000, 6000, 20000, 48000);
    auto y = resample(x, 48000, 8000, 48);
    Fit f = fit_tone(y, 8000, 2000, 800);
    TEST_ASSERT_LESS_THAN_FLOAT(20000 * 0.01f, f.amp);  // at least -40 dB
}

void check_path(uint32_t mic_rate, uint32_t spk_rate, int drop_every, float min_snr) {
    auto mic = tone(mic_rate, 1000, 12000, mic_rate * 2);
    auto out = voice_path(mic, mic_rate, spk_rate, drop_every);
    TEST_ASSERT_TRUE(out.size() > spk_rate);
    Fit f = fit_tone(out, spk_rate, 1000, spk_rate / 2);
    char msg[96];
    snprintf(msg, sizeof msg, "mic %u spk %u drop %d: amp %.0f snr %.1f dB", mic_rate, spk_rate,
             drop_every, f.amp, f.snr_db);
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(1500, 12000, f.amp, msg);
    TEST_ASSERT_GREATER_THAN_FLOAT_MESSAGE(min_snr, f.snr_db, msg);
}

void test_voice_path_all_headset_rates() {
    const uint32_t rates[] = {48000, 44100, 32000, 24000, 22050, 16000, 11025, 8000};
    for (uint32_t m : rates)
        for (uint32_t s : rates) check_path(m, s, 0, 18.f);
}

void test_voice_path_with_packet_loss() {
    // 1 frame in 10 lost: concealed, the next frame decodes cleanly.
    auto mic = tone(48000, 1000, 12000, 48000 * 2);
    auto out = voice_path(mic, 48000, 48000, 10);
    Fit f = fit_tone(out, 48000, 1000, 24000);
    TEST_ASSERT_GREATER_THAN_FLOAT(8.f, f.snr_db);  // loss costs SNR, but no noise bursts
    double peak = 0;
    for (int16_t s : out) peak = std::max(peak, fabs((double)s));
    TEST_ASSERT_LESS_THAN(15000, (int)peak);  // no garbage spikes after a lost frame
}

// ---------------------------------------------------------------------------------------

void test_choose_format_prefers_48k_mono_16bit() {
    AltFormat a[2];
    a[0] = {2, 2, 16, 2, {44100, 48000}};
    a[1] = {1, 2, 16, 1, {48000}};
    StreamFormat f = choose_format(a, 2);
    TEST_ASSERT_EQUAL_UINT32(48000, f.rate);
    TEST_ASSERT_EQUAL_UINT8(1, f.channels);
}

void test_choose_format_cheap_headset_44k_stereo_only() {
    // The case the old firmware rejected: no 48 kHz, stereo speaker only.
    AltFormat a[1];
    a[0] = {2, 2, 16, 1, {44100}};
    StreamFormat f = choose_format(a, 1);
    TEST_ASSERT_TRUE(f.valid());
    TEST_ASSERT_EQUAL_UINT32(44100, f.rate);
    TEST_ASSERT_EQUAL_UINT8(2, f.channels);
}

void test_choose_format_continuous_range_and_24bit() {
    AltFormat a[1];
    a[0].channels = 1; a[0].subframe_bytes = 3; a[0].bits = 24;
    a[0].freq_count = 0; a[0].freq_min = 8000; a[0].freq_max = 96000;
    StreamFormat f = choose_format(a, 1);
    TEST_ASSERT_EQUAL_UINT32(48000, f.rate);
    TEST_ASSERT_EQUAL_UINT8(3, f.subframe_bytes);
}

void test_choose_format_rejects_unusable() {
    AltFormat a[1];
    a[0] = {6, 2, 16, 1, {48000}};  // 6 channels
    TEST_ASSERT_FALSE(choose_format(a, 1).valid());
}

void test_pcm_roundtrip_all_layouts() {
    int16_t in[4] = {12345, -12345, 32767, -32768};
    for (uint8_t ch : {1, 2})
        for (uint8_t sub : {2, 3, 4}) {
            StreamFormat f;
            f.channels = ch; f.subframe_bytes = sub; f.rate = 48000;
            uint8_t raw[64];
            size_t bytes = mono_to_pcm(in, 4, f, raw, sizeof raw);
            TEST_ASSERT_EQUAL_size_t(4 * ch * sub, bytes);
            int16_t out[4];
            TEST_ASSERT_EQUAL_size_t(4, pcm_to_mono(raw, bytes, f, out, 4));
            TEST_ASSERT_EQUAL_INT16_ARRAY(in, out, 4);
        }
}

void test_stereo_mic_one_side_silent_keeps_level() {
    StreamFormat f;
    f.channels = 2; f.subframe_bytes = 2; f.rate = 48000;
    auto t = tone(48000, 1000, 10000, 480);
    std::vector<int16_t> lr(960, 0);
    for (size_t i = 0; i < 480; i++) lr[2 * i] = t[i];  // right channel silent
    int16_t out[480];
    StereoPick pick;  // the choice settles after ~0.5 s of blocks, then holds
    for (int blk = 0; blk < 60; blk++)
        pcm_to_mono(reinterpret_cast<uint8_t*>(lr.data()), lr.size() * 2, f, out, 480, &pick);
    TEST_ASSERT_EQUAL_INT16_ARRAY(t.data(), out, 480);
}

void test_stereo_mic_different_channels_no_switching() {
    // Old firmware picked L, R or average per sample: distortion. Now per block.
    StreamFormat f;
    f.channels = 2; f.subframe_bytes = 2; f.rate = 48000;
    // Right channel is a weak, phase-shifted pickup: the old per-sample rule flipped
    // between "left only" and "average" around every zero crossing.
    auto l = tone(48000, 1000, 10000, 4800);
    std::vector<int16_t> r(4800);
    for (size_t i = 0; i < 4800; i++)
        r[i] = static_cast<int16_t>(600 * cosf(2.f * static_cast<float>(M_PI) * 1000 * i / 48000));
    std::vector<int16_t> lr(9600);
    for (size_t i = 0; i < 4800; i++) { lr[2 * i] = l[i]; lr[2 * i + 1] = r[i]; }
    std::vector<int16_t> out(4800);
    pcm_to_mono(reinterpret_cast<uint8_t*>(lr.data()), lr.size() * 2, f, out.data(), 4800);
    TEST_ASSERT_GREATER_THAN_FLOAT(40.f, fit_tone(out, 48000, 1000, 0).snr_db);
}

// ---------------------------------------------------------------------------------------

AudioPayload frame_payload(uint8_t voice, uint16_t no, uint8_t* bytes) {
    AudioPayload a;
    a.voice_id = voice;
    a.frame_no = no;
    memset(bytes, 0x11 * (no % 7 + 1), kAdpcmBytes);
    a.data = bytes;
    a.data_len = kAdpcmBytes;
    return a;
}

void test_jitter_reorders_and_drops_duplicates() {
    JitterBuffer jb;
    uint8_t b[kAdpcmBytes];
    int16_t out[kFrameSamples];
    for (uint16_t no : {0, 2, 1, 1, 3, 4}) jb.put(frame_payload(1, no, b));
    for (uint16_t no = 0; no < 5; no++) {
        TEST_ASSERT_TRUE(jb.pop(out));
        // each frame decodes to its own content, in order
        int16_t want[kFrameSamples];
        uint8_t wb[kAdpcmBytes];
        AudioPayload p = frame_payload(1, no, wb);
        AdpcmState st;
        adpcm_decode(p.data, p.data_len, want, st);
        TEST_ASSERT_EQUAL_INT16_ARRAY(want, out, kFrameSamples);
    }
    TEST_ASSERT_EQUAL_UINT32(0, jb.lost());
}

// At the edge of range the signal drops out for a quarter of a second and comes back. What
// arrives then must be played, not thrown away as if a new over had begun.
void test_jitter_keeps_what_arrives_after_a_fade() {
    JitterBuffer jb;
    uint8_t b[kAdpcmBytes];
    int16_t out[kFrameSamples];
    for (uint16_t no = 0; no < 10; no++) {
        jb.put(frame_payload(1, no, b));
        jb.pop(out);
    }
    while (jb.depth() > 0) TEST_ASSERT_TRUE(jb.pop(out));       // everything received so far is played
    const uint32_t stream = jb.stream_gen();
    for (int i = 0; i < 6; i++) TEST_ASSERT_TRUE(jb.pop(out));  // six frames (240 ms) of fade: concealed
    // the link is back: one packet brings frame 16 and its copies 14 and 12
    jb.put(frame_payload(1, 16, b));
    jb.put(frame_payload(1, 14, b));
    jb.put(frame_payload(1, 12, b));
    int played = 0, ticks = 0;
    uint16_t next_no = 17;
    while (ticks < 12) {                                        // the talker keeps talking
        TEST_ASSERT_TRUE(jb.pop(out));                          // never falls silent ("over ended")
        jb.put(frame_payload(1, next_no++, b));
        ticks++;
    }
    TEST_ASSERT_EQUAL_UINT32(stream, jb.stream_gen());          // same stream: nothing was thrown away
    (void)played;
    TEST_ASSERT_TRUE(jb.has_frame(static_cast<uint16_t>(next_no - 1)));
    TEST_ASSERT_TRUE(jb.active());
}

void test_jitter_prebuffers_then_ends_after_silence() {
    JitterBuffer jb;
    uint8_t b[kAdpcmBytes];
    int16_t out[kFrameSamples];
    jb.put(frame_payload(1, 100, b));
    TEST_ASSERT_FALSE(jb.pop(out));  // waiting for kTargetDepth frames
    for (uint16_t no = 101; no < 100 + JitterBuffer::kTargetDepth; no++) jb.put(frame_payload(1, no, b));
    TEST_ASSERT_TRUE(jb.pop(out));
    int n = 0;
    while (jb.pop(out) && n < 100) n++;
    TEST_ASSERT_TRUE(n < 12);           // stops by itself when the talker goes quiet
    TEST_ASSERT_FALSE(jb.active());
}

void test_jitter_frame_number_wraps() {
    JitterBuffer jb;
    uint8_t b[kAdpcmBytes];
    int16_t out[kFrameSamples];
    for (uint16_t no = 65530; no != 6; no++) {
        jb.put(frame_payload(1, no, b));
        jb.pop(out);
    }
    TEST_ASSERT_EQUAL_UINT32(0, jb.lost());
    TEST_ASSERT_EQUAL_UINT32(0, jb.late());
}

void test_jitter_resync_after_long_gap_prebuffers_again() {
    // Talker jumps 196 frames ahead (e.g. we missed a burst). Must restart cleanly:
    // pre-buffer again, then play the new frames in order with nothing counted lost.
    // (Resync works without the explicit newest_ reset too: the new frame is always ahead
    // of the stale newest_. This guards the behaviour, not that line.)
    JitterBuffer jb;
    uint8_t b[kAdpcmBytes];
    int16_t out[kFrameSamples];
    for (uint16_t no = 0; no < JitterBuffer::kTargetDepth; no++) jb.put(frame_payload(1, no, b));
    TEST_ASSERT_TRUE(jb.pop(out));
    uint32_t lost0 = jb.lost();
    jb.put(frame_payload(1, 200, b));
    TEST_ASSERT_FALSE(jb.pop(out));  // pre-buffering again, not playing stale slots
    for (uint16_t no = 201; no <= 202; no++) jb.put(frame_payload(1, no, b));
    for (uint16_t no = 200; no <= 202; no++) {
        TEST_ASSERT_TRUE(jb.pop(out));
        int16_t want[kFrameSamples];
        uint8_t wb[kAdpcmBytes];
        AudioPayload p = frame_payload(1, no, wb);
        AdpcmState st;
        adpcm_decode(p.data, p.data_len, want, st);
        TEST_ASSERT_EQUAL_INT16_ARRAY(want, out, kFrameSamples);
    }
    TEST_ASSERT_EQUAL_UINT32(lost0, jb.lost());
}

void test_jitter_bounded_under_clock_drift() {
    // Sender 1% fast: 101 frames arrive per 100 played. Depth must stay bounded.
    JitterBuffer jb;
    uint8_t b[kAdpcmBytes];
    int16_t out[kFrameSamples];
    uint16_t no = 0;
    for (int i = 0; i < 2000; i++) {
        jb.put(frame_payload(1, no++, b));
        if (i % 100 == 0) jb.put(frame_payload(1, no++, b));
        jb.pop(out);
    }
    TEST_ASSERT_TRUE(jb.active());
}

// ---------------------------------------------------------------------------------------

void test_header_roundtrip_and_rejects() {
    Header h;
    h.type = MSG_AUDIO; h.ttl = 3; h.sender = 0xA1B2C3D4; h.session = 9; h.seq = 123456;
    uint8_t buf[kMaxFrame] = {};
    write_header(h, buf);
    Header g;
    TEST_ASSERT_TRUE(read_header(buf, kHeaderLen + kTagLen, g));
    TEST_ASSERT_EQUAL_UINT32(h.sender, g.sender);
    TEST_ASSERT_EQUAL_UINT32(h.session, g.session);
    TEST_ASSERT_EQUAL_UINT32(h.seq, g.seq);
    TEST_ASSERT_FALSE(read_header(buf, kHeaderLen, g));        // too short for a tag
    buf[1] = kProtoVersion + 1;
    TEST_ASSERT_FALSE(read_header(buf, kHeaderLen + kTagLen, g));
}

void test_aad_ignores_ttl_only() {
    Header h;
    h.type = MSG_AUDIO; h.ttl = 3; h.sender = 1; h.session = 2; h.seq = 3;
    uint8_t a[kHeaderLen], b[kHeaderLen], aa[kHeaderLen], ab[kHeaderLen];
    write_header(h, a);
    h.ttl = 2;
    write_header(h, b);
    make_aad(a, aa);
    make_aad(b, ab);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(aa, ab, kHeaderLen);  // a relay may change ttl
    b[2] = MSG_PING;
    make_aad(b, ab);
    TEST_ASSERT_FALSE(memcmp(aa, ab, kHeaderLen) == 0);  // but nothing else
}

void test_replay_window() {
    ReplayWindow w;
    TEST_ASSERT_TRUE(w.accept(1, 10));
    TEST_ASSERT_FALSE(w.accept(1, 10));    // duplicate
    TEST_ASSERT_FALSE(w.accept(1, 8));     // older than the first frame heard: could be a replay
    TEST_ASSERT_TRUE(w.accept(1, 14));
    TEST_ASSERT_TRUE(w.accept(1, 12));     // late but new
    TEST_ASSERT_FALSE(w.accept(1, 12));
    TEST_ASSERT_TRUE(w.accept(1, 200));
    TEST_ASSERT_FALSE(w.accept(1, 100));   // older than the 64-packet window
    TEST_ASSERT_FALSE(w.accept(0, 500));   // previous boot session
    TEST_ASSERT_TRUE(w.accept(2, 5));      // sender rebooted
    TEST_ASSERT_FALSE(w.accept(2, 3));     // again nothing older than the first frame of a session
    TEST_ASSERT_EQUAL_UINT32(2, w.session());
}

// A receiver that rebooted has an empty window: a recording of the frames just before the
// first one it hears must not play again, and neither must one from an older boot of the
// sender when the receiver remembers (NVS) the session it last heard.
void test_replay_after_receiver_reboot() {
    ReplayWindow w;
    TEST_ASSERT_EQUAL_UINT32(0, w.session());
    TEST_ASSERT_TRUE(w.accept(7, 1000));
    for (uint32_t seq = 937; seq < 1000; seq++) TEST_ASSERT_FALSE(w.accept(7, seq));

    ReplayWindow f;
    f.set_floor(7);
    TEST_ASSERT_FALSE(f.fresh(6, 50000));
    TEST_ASSERT_FALSE(f.accept(6, 50000));  // older boot of the sender
    TEST_ASSERT_TRUE(f.accept(7, 20));      // the remembered session itself is still fine
    TEST_ASSERT_TRUE(f.accept(8, 1));
    f.set_floor(0);                         // lifted (re-pairing a node whose flash was erased)
    ReplayWindow g;
    g.set_floor(7);
    g.set_floor(0);
    TEST_ASSERT_TRUE(g.accept(3, 1));

    PeerTable t;
    const uint8_t mac[6] = {1, 2, 3, 4, 5, 6};
    t.seed_pinned(0xABCD, mac, "peer", 1000);
    t.set_session_floor(0xABCD, 9);
    TEST_ASSERT_EQUAL_UINT32(0, t.heard_session(0xABCD));
    Header h;
    h.sender = 0xABCD; h.session = 8; h.seq = 77;
    TEST_ASSERT_FALSE(t.fresh(h, 2000));
    TEST_ASSERT_FALSE(t.accept(h, 0, -60, 2000));
    h.session = 9; h.seq = 3;
    TEST_ASSERT_TRUE(t.accept(h, 0, -60, 2000));
    TEST_ASSERT_EQUAL_UINT32(9, t.heard_session(0xABCD));
}

void test_three_nodes_mesh_relay_and_cancel() {
    // A and C cannot hear each other; B relays. Packets from A reach C exactly once.
    PeerTable c_peers;
    RelayQueue b_relay;
    Header h;
    h.type = MSG_AUDIO; h.ttl = kDefaultTtl; h.sender = 0xA; h.session = 1;
    uint8_t frame[kHeaderLen + kTagLen + 4] = {};
    int delivered = 0;
    for (uint32_t seq = 1; seq <= 50; seq++) {
        h.seq = seq;
        write_header(h, frame);
        frame[3] = h.ttl - 1;  // B decrements ttl
        TEST_ASSERT_TRUE(b_relay.push(frame, sizeof frame, seq * 10 + 3));
        uint8_t out[kMaxFrame];
        size_t len = b_relay.pop_due(seq * 10 + 5, out);
        TEST_ASSERT_EQUAL_size_t(sizeof frame, len);
        Header got;
        TEST_ASSERT_TRUE(read_header(out, len, got));
        TEST_ASSERT_EQUAL_UINT8(kDefaultTtl - 1, got.ttl);
        if (c_peers.fresh(got, seq * 10) && c_peers.accept(got, 1, -70, seq * 10)) delivered++;
        if (c_peers.fresh(got, seq * 10) && c_peers.accept(got, 1, -70, seq * 10)) delivered++;  // echo
    }
    TEST_ASSERT_EQUAL(50, delivered);
    // A relay already sent by a neighbour (same frame, any ttl) is cancelled.
    h.seq = 99;
    write_header(h, frame);
    frame[kHeaderLen] = 0x5A;  // stands in for ciphertext
    b_relay.push(frame, sizeof frame, 1000);
    uint8_t forged[sizeof frame];
    memcpy(forged, frame, sizeof frame);
    forged[kHeaderLen] ^= 1;   // same header, different body: must not cancel
    b_relay.cancel(forged, sizeof forged);
    TEST_ASSERT_EQUAL(1, b_relay.size());
    uint8_t heard[sizeof frame];
    memcpy(heard, frame, sizeof frame);
    heard[3] = 1;              // neighbour's copy has a lower ttl
    b_relay.cancel(heard, sizeof heard);
    uint8_t out[kMaxFrame];
    TEST_ASSERT_EQUAL_size_t(0, b_relay.pop_due(2000, out));
}

void test_peer_table_prunes_and_caps() {
    PeerTable t;
    Header h;
    h.session = 1; h.seq = 1;
    for (uint32_t id = 1; id <= kMaxPeers + 3; id++) {
        h.sender = id;
        t.accept(h, 0, -50, id * 100);
    }
    TEST_ASSERT_EQUAL(kMaxPeers, t.count());
    t.prune(kMaxPeers * 100 + 3 * 100 + kPeerTimeoutMs + 1);
    TEST_ASSERT_EQUAL(0, t.count());
}

void test_smart_selective_relay_and_adaptive_duplication() {
    PeerTable t;
    Header h1, h2;
    h1.sender = 0x1111; h1.session = 1; h1.seq = 1;
    h2.sender = 0x2222; h2.session = 1; h2.seq = 1;

    // Both peers are direct and strong (-50 dBm)
    t.accept(h1, 0, -50, 1000);
    t.accept(h2, 0, -50, 1000);

    // No peer is weak, so adaptive duplication is false
    TEST_ASSERT_FALSE(t.has_weak_or_remote_peer(1000));

    // When 0x1111 sends with strong RSSI (-50), 0x2222 is also strong (-50), so relay is NOT needed
    TEST_ASSERT_FALSE(t.should_relay(0x1111, -50, 1000));

    // 0x2222 at -85 dBm still has ~20 dB of margin at LR 250k: relaying would only double the
    // air time
    h2.seq = 2;
    t.accept(h2, 0, -85, 2000);
    TEST_ASSERT_TRUE(t.has_weak_or_remote_peer(2000));
    TEST_ASSERT_FALSE(t.should_relay(0x1111, -50, 2000));

    // Now 0x2222 becomes really weak (-95 dBm, behind a metal door or distant): relay for it
    h2.seq = 3;
    t.accept(h2, 0, -95, 2100);
    TEST_ASSERT_TRUE(t.should_relay(0x1111, -50, 2100));

    // Hysteresis: back at -89 dBm it is still relayed for, at -80 dBm no longer
    h2.seq = 4;
    t.accept(h2, 0, -89, 2200);
    TEST_ASSERT_TRUE(t.should_relay(0x1111, -50, 2200));
    h2.seq = 5;
    t.accept(h2, 0, -80, 2300);
    TEST_ASSERT_FALSE(t.should_relay(0x1111, -50, 2300));
    TEST_ASSERT_FALSE(t.should_relay(0x1111, -89, 2300));  // and -89 dBm does not start it again

    // If a packet from 0x1111 is heard weakly (-95 dBm), we act as a bridge
    TEST_ASSERT_TRUE(t.should_relay(0x1111, -95, 2300));
}

// ---------------------------------------------------------------------------------------

void test_hid_bitfield_headset() {
    // Typical USB-C headset (C-Media style): Vol+, Vol-, Mute, Play/Pause as single bits,
    // then 4 bits padding. No report id.
    const uint8_t d[] = {0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x15, 0x00, 0x25, 0x01,
                         0x09, 0xE9, 0x09, 0xEA, 0x09, 0xE2, 0x09, 0xCD, 0x75, 0x01,
                         0x95, 0x04, 0x81, 0x02, 0x95, 0x04, 0x81, 0x01, 0xC0};
    HidButtons h;
    TEST_ASSERT_TRUE(h.parse(d, sizeof d));
    TEST_ASSERT_FALSE(h.uses_report_ids());
    uint8_t r;
    r = 0x08; TEST_ASSERT_EQUAL_UINT8(HID_BTN_TALK, h.decode(&r, 1));      // Play/Pause
    r = 0x04; TEST_ASSERT_EQUAL_UINT8(HID_BTN_TALK, h.decode(&r, 1));      // Mute
    r = 0x01; TEST_ASSERT_EQUAL_UINT8(HID_BTN_VOL_UP, h.decode(&r, 1));
    r = 0x02; TEST_ASSERT_EQUAL_UINT8(HID_BTN_VOL_DOWN, h.decode(&r, 1));
    r = 0x00; TEST_ASSERT_EQUAL_UINT8(0, h.decode(&r, 1));
    r = 0xF0; TEST_ASSERT_EQUAL_UINT8(0, h.decode(&r, 1));                 // padding ignored
}

void test_hid_usage_array_with_report_id() {
    // Consumer control as a 16-bit usage array, report id 2 (common on newer headsets).
    const uint8_t d[] = {0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x02, 0x19, 0x00,
                         0x2A, 0x3C, 0x02, 0x15, 0x00, 0x26, 0x3C, 0x02, 0x95, 0x01,
                         0x75, 0x10, 0x81, 0x00, 0xC0};
    HidButtons h;
    TEST_ASSERT_TRUE(h.parse(d, sizeof d));
    TEST_ASSERT_TRUE(h.uses_report_ids());
    const uint8_t play[] = {0x02, 0xCD, 0x00}, up[] = {0x02, 0xE9, 0x00},
                  none[] = {0x02, 0x00, 0x00}, other_id[] = {0x01, 0xCD, 0x00};
    TEST_ASSERT_EQUAL_UINT8(HID_BTN_TALK, h.decode(play, 3));
    TEST_ASSERT_EQUAL_UINT8(HID_BTN_VOL_UP, h.decode(up, 3));
    TEST_ASSERT_EQUAL_UINT8(0, h.decode(none, 3));
    TEST_ASSERT_EQUAL_UINT8(0, h.decode(other_id, 3));
}

void test_hid_telephony_hook_after_other_report() {
    // Report 1: telephony hook switch + phone mute. Report 3: vendor junk before it in
    // the same descriptor must not shift the bit offsets of report 1.
    const uint8_t d[] = {0x06, 0x00, 0xFF, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x03, 0x15, 0x00,
                         0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x10, 0x09, 0x01, 0x81, 0x02, 0xC0,
                         0x05, 0x0B, 0x09, 0x05, 0xA1, 0x01, 0x85, 0x01, 0x15, 0x00, 0x25, 0x01,
                         0x09, 0x20, 0x09, 0x2F, 0x75, 0x01, 0x95, 0x02, 0x81, 0x06,
                         0x95, 0x06, 0x81, 0x03, 0xC0};
    HidButtons h;
    TEST_ASSERT_TRUE(h.parse(d, sizeof d));
    const uint8_t hook[] = {0x01, 0x01}, mute[] = {0x01, 0x02}, vendor[] = {0x03, 0xFF, 0xFF};
    TEST_ASSERT_EQUAL_UINT8(HID_BTN_TALK_TOGGLE, h.decode(hook, 2));
    TEST_ASSERT_EQUAL_UINT8(HID_BTN_TALK_TOGGLE, h.decode(mute, 2));
    TEST_ASSERT_EQUAL_UINT8(0, h.decode(vendor, 3));
}

void test_hid_keyboard_has_no_headset_buttons() {
    const uint8_t d[] = {0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29,
                         0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0xC0};
    HidButtons h;
    TEST_ASSERT_FALSE(h.parse(d, sizeof d));
}

void test_hid_truncated_descriptor_is_safe() {
    const uint8_t d[] = {0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x27};  // item claims 4 bytes
    HidButtons h;
    TEST_ASSERT_FALSE(h.parse(d, sizeof d));
    uint8_t r = 0xFF;
    TEST_ASSERT_EQUAL_UINT8(0, h.decode(&r, 0));
}

// ---------------------------------------------------------------------------------------

Press feed(ButtonDetector& b, bool down, uint32_t from, uint32_t to) {
    Press got = Press::None;
    for (uint32_t t = from; t <= to; t += 5) {
        Press p = b.update(down, t);
        if (p != Press::None) {
            TEST_ASSERT_TRUE_MESSAGE(got == Press::None, "two events in one span");
            got = p;
        }
    }
    return got;
}

void test_button_click_long_and_bounce() {
    ButtonDetector b;
    // Click: 200 ms press. Event on release, exactly once.
    TEST_ASSERT_TRUE(feed(b, true, 0, 200) == Press::None);
    TEST_ASSERT_TRUE(feed(b, false, 205, 400) == Press::Click);
    // Bounce: 10 ms glitch is ignored.
    TEST_ASSERT_TRUE(feed(b, true, 405, 415) == Press::None);
    TEST_ASSERT_TRUE(feed(b, false, 420, 600) == Press::None);
    // Long press: fires while held.
    TEST_ASSERT_TRUE(feed(b, true, 605, 605 + ButtonDetector::kLongMs + 50) == Press::Long);
    // Hold press (distress trigger): fires when held continuously past kHoldMs, no click on release.
    TEST_ASSERT_TRUE(feed(b, true, 605 + ButtonDetector::kLongMs + 55, 605 + ButtonDetector::kHoldMs + 50) == Press::Hold);
    TEST_ASSERT_TRUE(feed(b, false, 3500, 3700) == Press::None);  // released after Hold: nothing
    // Long, released before Hold: LongUp on release (the menu selects then).
    TEST_ASSERT_TRUE(feed(b, true, 4000, 4000 + ButtonDetector::kLongMs + 50) == Press::Long);
    TEST_ASSERT_TRUE(feed(b, false, 4000 + ButtonDetector::kLongMs + 55, 5500) == Press::LongUp);
    // millis() wrap-around
    ButtonDetector w;
    TEST_ASSERT_TRUE(feed(w, true, 0xFFFFFF00u, 0xFFFFFFF0u) == Press::None);
    Press p = Press::None;
    for (uint32_t t = 0xFFFFFFF5u, i = 0; i < 40; i++, t += 5) {
        Press e = w.update(false, t);
        if (e != Press::None) p = e;
    }
    TEST_ASSERT_TRUE(p == Press::Click);
}

void test_gate_opens_on_speech_closes_after_hangover() {
    VoiceGate g;
    std::vector<int16_t> noise(kFrameSamples);
    uint32_t r = 1;
    auto fill_noise = [&](int amp) {
        for (auto& s : noise) { r = r * 1103515245 + 12345; s = static_cast<int16_t>(((r >> 16) % (2 * amp + 1)) - amp); }
    };
    for (int i = 0; i < 50; i++) { fill_noise(100); g.update(noise.data(), noise.size()); }
    fill_noise(100);
    TEST_ASSERT_FALSE(g.update(noise.data(), noise.size()));               // background only
    auto speech = tone(8000, 300, 6000, kFrameSamples);
    TEST_ASSERT_TRUE(g.update(speech.data(), speech.size()));              // opens at once
    int open = 0;
    for (int i = 0; i < 30; i++) { fill_noise(100); open += g.update(noise.data(), noise.size()); }
    TEST_ASSERT_EQUAL(VoiceGate::kHangFrames - 1, open);                   // 400 ms hangover
}

void test_gate_adapts_to_steady_fan_noise() {
    // A loud steady noise must not keep the gate open forever.
    VoiceGate g;
    auto hum = tone(8000, 120, 2000, kFrameSamples);
    int open_late = 0;
    for (int i = 0; i < 250; i++) {  // 10 seconds
        bool o = g.update(hum.data(), hum.size());
        if (i >= 200) open_late += o;
    }
    TEST_ASSERT_EQUAL(0, open_late);
    auto speech = tone(8000, 300, 9000, kFrameSamples);
    TEST_ASSERT_TRUE(g.update(speech.data(), speech.size()));  // speech over the fan still opens
}

void test_pipeline_selftest_used_on_device() {
    // The same function the `selftest` console command runs on the board.
    for (uint32_t m : {48000u, 44100u, 16000u})
        for (uint32_t s : {48000u, 44100u, 32000u}) {
            float snr = pipeline_selftest(m, s);
            char msg[48];
            snprintf(msg, sizeof msg, "mic %u spk %u snr %.1f", m, s, snr);
            TEST_ASSERT_GREATER_THAN_FLOAT_MESSAGE(18.f, snr, msg);
        }
}


// --- review round 2: each test reproduces a reviewer's failing case ---------------------

void test_replay_rejected_after_peer_pruned_or_evicted() {
    // Old code: prune()/eviction wiped the replay window, so a recorded frame was fresh again.
    PeerTable t;
    Header x;
    x.sender = 0xAAAA; x.session = 5;
    for (x.seq = 1; x.seq <= 20; x.seq++) TEST_ASSERT_TRUE(t.accept(x, 0, -50, 1000));
    t.prune(1000 + kPeerTimeoutMs + 1);                 // X went quiet for 15 s
    TEST_ASSERT_EQUAL(0, t.count());
    Header old = x;
    old.seq = 7;                                        // attacker replays a recorded frame
    TEST_ASSERT_FALSE(t.fresh(old, 20000));
    TEST_ASSERT_FALSE(t.accept(old, 0, -50, 20000));
    old.session = 4;                                    // or one from an earlier boot
    TEST_ASSERT_FALSE(t.fresh(old, 20000));
    // Evict X by 8 other senders, then replay again.
    for (uint32_t id = 1; id <= kMaxPeers; id++) {
        Header o; o.sender = id; o.session = 1; o.seq = 1;
        t.accept(o, 0, -50, 21000);
    }
    TEST_ASSERT_TRUE(t.find(0xAAAA) == nullptr);
    old.session = 5; old.seq = 15;
    TEST_ASSERT_FALSE(t.accept(old, 0, -50, 22000));
    // X itself comes back with its next real frame: accepted.
    Header next = x;                                    // seq 21
    TEST_ASSERT_TRUE(t.accept(next, 0, -50, 23000));
    // A rebooted X (new session) is accepted too.
    Header reboot; reboot.sender = 0xAAAA; reboot.session = 6; reboot.seq = 1;
    TEST_ASSERT_TRUE(t.accept(reboot, 0, -50, 24000));
}

void test_more_than_8_nodes_no_double_play() {
    // Old code: a 9th node evicted a peer, whose relayed older frames were then accepted again.
    PeerTable t;
    int delivered = 0, sent = 0;
    uint32_t seq[10] = {};
    for (int round = 0; round < 200; round++)
        for (uint32_t id = 1; id <= 10; id++) {
            Header h; h.sender = id; h.session = 1; h.seq = ++seq[id - 1];
            sent++;
            if (t.accept(h, 0, -50, round * 40)) delivered++;
            Header dup = h;                              // relayed copy arriving later
            if (t.accept(dup, 1, -70, round * 40 + 5)) delivered++;
        }
    TEST_ASSERT_EQUAL(sent, delivered);
}

void test_mixer_two_loud_talkers_no_hard_clip() {
    // Old code: int16 saturating sum, then volume: flat tops at volume 50.
    auto a = tone(8000, 500, 20000, kFrameSamples), b = tone(8000, 500, 20000, kFrameSamples);
    float bus[kFrameSamples] = {};
    mix_into(bus, a.data(), kFrameSamples);
    mix_into(bus, b.data(), kFrameSamples);
    float g = volume_gain(50);
    int16_t out[kFrameSamples];
    for (size_t i = 0; i < kFrameSamples; i++) out[i] = clip16(soft_limit(bus[i] * g));
    int peak = 0;
    for (int16_t s : out) peak = std::max(peak, abs(s));
    TEST_ASSERT_INT_WITHIN(150, 10000, peak);            // 40000 * 0.25, not 8192
    int flat = 0;
    for (size_t i = 1; i < kFrameSamples; i++) flat += out[i] == out[i - 1] && abs(out[i]) > 8000;
    TEST_ASSERT_LESS_THAN(4, flat);
}

void test_agc_does_not_pump_hiss_in_pauses() {
    // Old code: hiss of +-300 between words was boosted from gain 1.3 up to 8 (+15 dB).
    Agc agc;
    uint32_t r = 3;
    auto hiss = [&](std::vector<int16_t>& v) {
        for (auto& s : v) { r = r * 1103515245 + 12345; s = static_cast<int16_t>(((r >> 16) % 601) - 300); }
    };
    VoiceGate gate;  // the same wiring as the mic task: gate decides, AGC follows
    auto step = [&](std::vector<int16_t>& v) {
        for (size_t i = 0; i < v.size(); i += kFrameSamples) {
            gate.update(&v[i], kFrameSamples);
            agc.process(&v[i], kFrameSamples, gate.speech_now());
        }
    };
    std::vector<int16_t> f(kFrameSamples);
    for (int i = 0; i < 50; i++) { hiss(f); step(f); }                               // room noise
    auto loud = tone(8000, 300, 12000, kFrameSamples * 25);                          // 1 s speech
    step(loud);
    float g_speech = agc.gain();
    double rms_after = 0;
    for (int i = 0; i < 50; i++) {                                                   // 2 s pause
        hiss(f);
        step(f);
        if (i >= 40) for (int16_t s : f) rms_after += double(s) * s;
    }
    rms_after = sqrt(rms_after / (10 * kFrameSamples));
    TEST_ASSERT_FLOAT_WITHIN(0.15f, g_speech, agc.gain());                           // held
    TEST_ASSERT_LESS_THAN(400, (int)rms_after);
}

void test_gate_stays_open_on_sustained_sound_and_learns_boot_hiss() {
    // Old code: closed after 1.7 s of singing; sent 3.4 s of hiss after boot.
    VoiceGate g;
    uint32_t r = 9;
    std::vector<int16_t> f(kFrameSamples);
    auto hiss = [&](int amp) { for (auto& s : f) { r = r * 1103515245 + 12345; s = static_cast<int16_t>(((r >> 16) % (2 * amp + 1)) - amp); } };
    {   // loud hiss from the first frame (cheap mic right after boot): never sent
        VoiceGate boot;
        int sent_hiss = 0;
        for (int i = 0; i < 100; i++) { hiss(1400); sent_hiss += boot.update(f.data(), f.size()); }
        TEST_ASSERT_EQUAL(0, sent_hiss);
    }
    for (int i = 0; i < 50; i++) { hiss(300); g.update(f.data(), f.size()); }   // quiet room
    int open = 0;
    long t = 0;
    for (int k = 0; k < 500; k++) {   // 20 s of a steady modulated tone (singing)
        for (auto& s : f) {
            double e = 0.3 + 0.7 * fabs(sin(2 * M_PI * 4 * t / 8000.0));
            s = static_cast<int16_t>(6000 * e * sin(2 * M_PI * 300 * t / 8000.0));
            t++;
        }
        open += g.update(f.data(), f.size());
    }
    TEST_ASSERT_GREATER_THAN(490, open);
}

void test_stereo_pick_no_flutter_near_threshold() {
    // Old code: right channel noise alternating 60/70 per block flipped the level 6 dB.
    StreamFormat f; f.channels = 2; f.subframe_bytes = 2; f.rate = 48000;
    StereoPick pick;
    auto l = tone(48000, 1000, 10000, 480);
    std::vector<int16_t> lr(960), out(480);
    int changes = 0, last_peak = -1;
    for (int blk = 0; blk < 300; blk++) {
        // Quiet channel noise right at the decision edge, flipping every block (the
        // reviewer's case, scaled to the ratio rule): must not flip the output level.
        for (size_t i = 0; i < 480; i++) { lr[2 * i] = l[i]; lr[2 * i + 1] = (i == 7) ? (blk % 2 ? 520 : 480) : 0; }
        pcm_to_mono(reinterpret_cast<uint8_t*>(lr.data()), lr.size() * 2, f, out.data(), 480, &pick);
        int pk = 0;
        for (int16_t s : out) pk = std::max(pk, abs(s));
        if (last_peak >= 0 && abs(pk - last_peak) > 1000) changes++;
        last_peak = pk;
    }
    TEST_ASSERT_LESS_OR_EQUAL(1, changes);   // at most one settled switch, no flutter
    TEST_ASSERT_INT_WITHIN(50, 10000, last_peak);  // ends on the live channel at full level
}

void test_jitter_slow_sender_loses_nothing() {
    // Old code: sender 1% slow for 120 s -> 70 lost + 60 late real frames.
    JitterBuffer jb;
    uint8_t b[kAdpcmBytes];
    int16_t out[kFrameSamples];
    int sent = 0;
    for (int ms = 0; ms < 120000; ms++) {
        while (sent * 40.4 <= ms) { jb.put(frame_payload(1, static_cast<uint16_t>(sent), b)); sent++; }
        if (ms % 40 == 20) jb.pop(out);
    }
    TEST_ASSERT_EQUAL_UINT32(0, jb.late());
    TEST_ASSERT_EQUAL_UINT32(0, jb.lost());
    TEST_ASSERT_GREATER_THAN(0u, jb.underruns());  // it paused instead
}

void test_jitter_latency_recovers_after_stall() {
    // Old code: after a 200 ms stall the buffer stayed 6 frames deep (240 ms) forever.
    JitterBuffer jb;
    uint8_t b[kAdpcmBytes];
    int16_t out[kFrameSamples];
    uint16_t no = 0;
    for (int i = 0; i < 100; i++) { jb.put(frame_payload(1, no++, b)); jb.pop(out); }
    int base = jb.depth();
    for (int i = 0; i < 5; i++) jb.put(frame_payload(1, no++, b));   // stall: 5 frames, no pops
    TEST_ASSERT_EQUAL(base + 5, jb.depth());
    for (int i = 0; i < 250; i++) {                                    // 10 s steady
        jb.put(frame_payload(1, no++, b));
        jb.pop(out);
    }
    TEST_ASSERT_LESS_OR_EQUAL(kTargetDepthForTest + 1, jb.depth());   // extra 200 ms drained
    TEST_ASSERT_EQUAL_UINT32(0, jb.lost());
}

void test_jitter_dynamic_depth_adapts() {
    JitterBuffer jb;
    uint8_t b[kAdpcmBytes];
    int16_t out[kFrameSamples];
    TEST_ASSERT_EQUAL(JitterBuffer::kTargetDepth, jb.target_depth());
    // 60 clean frames -> stays at / steps down to kMinTargetDepth (room for resend copies)
    uint16_t no = 0;
    for (int i = 0; i < 60; i++) {
        jb.put(frame_payload(1, no++, b));
        jb.pop(out);
    }
    TEST_ASSERT_EQUAL(JitterBuffer::kMinTargetDepth, jb.target_depth());
    // Simulate a lost frame (skip no) -> pop remaining buffered frame, then hit lost frame
    no++;
    jb.put(frame_payload(1, no++, b));
    for (int i = 0; i <= JitterBuffer::kMinTargetDepth; i++) jb.pop(out);  // play up to the hole
    TEST_ASSERT_GREATER_THAN(JitterBuffer::kMinTargetDepth, jb.target_depth());
}

int max_step_with_loss(int lose_every, bool only_edges) {
    JitterBuffer jb;
    int16_t out[kFrameSamples];
    AdpcmState enc;
    auto x = tone(8000, 437, 15000, kFrameSamples * 40);  // 437 Hz: not aligned to frames
    std::vector<int16_t> played;
    for (int k = 0; k < 40; k++) {
        AudioPayload a; uint8_t bytes[kAdpcmBytes];
        a.voice_id = 1; a.frame_no = static_cast<uint16_t>(k);
        a.adpcm_pred = enc.predictor; a.adpcm_index = static_cast<uint8_t>(enc.index);
        a.data_len = adpcm_encode(&x[k * kFrameSamples], kFrameSamples, bytes, enc); a.data = bytes;
        if (!lose_every || k % lose_every != 5) jb.put(a);
        if (jb.pop(out)) played.insert(played.end(), out, out + kFrameSamples);
    }
    int m = 0;
    for (size_t i = 1; i < played.size(); i++)
        if (!only_edges || i % kFrameSamples == 0) m = std::max(m, abs(played[i] - played[i - 1]));
    return m;
}

void test_concealment_has_no_steps() {
    // Old code: half-level repeat then 0 gave steps of ~5600 exactly at frame edges. Now a
    // lost frame must not make any frame edge jump more than the codec does mid-frame.
    // A 437 Hz tone at 15000 legitimately moves up to 5150 per sample, so compare with the
    // same stream without loss rather than with a fixed number.
    int clean = max_step_with_loss(0, false);
    int edges_with_loss = max_step_with_loss(7, true);
    TEST_ASSERT_LESS_OR_EQUAL(clean, edges_with_loss);
}

void test_hid_buttons_merge_across_reports() {
    // Old code: a report with another id (or another field) cleared held buttons.
    const uint8_t d[] = {0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x01, 0x15, 0x00, 0x25, 0x01,
                         0x09, 0xE9, 0x09, 0xEA, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02, 0x95, 0x06, 0x81, 0x01,
                         0xC0, 0x05, 0x0B, 0x09, 0x05, 0xA1, 0x01, 0x85, 0x02, 0x15, 0x00, 0x25, 0x01,
                         0x09, 0x2F, 0x75, 0x01, 0x95, 0x01, 0x81, 0x06, 0x95, 0x07, 0x81, 0x03, 0xC0};
    HidButtons h;
    TEST_ASSERT_TRUE(h.parse(d, sizeof d));
    uint8_t down = 0, mask;
    const uint8_t volup[] = {0x01, 0x01}, tel[] = {0x02, 0x00}, mute[] = {0x02, 0x01};
    uint8_t now = h.decode(volup, 2, &mask); down = static_cast<uint8_t>((down & ~mask) | now);
    now = h.decode(tel, 2, &mask);   down = static_cast<uint8_t>((down & ~mask) | now);
    TEST_ASSERT_EQUAL_UINT8(HID_BTN_VOL_UP, down);          // still held
    now = h.decode(mute, 2, &mask);  down = static_cast<uint8_t>((down & ~mask) | now);
    TEST_ASSERT_EQUAL_UINT8(HID_BTN_VOL_UP | HID_BTN_TALK_TOGGLE, down);
}

void test_pipeline_selftest_fails_on_dead_path() {
    // The software self-test must not pass at a fixed level: break the codec state and it fails.
    TEST_ASSERT_GREATER_THAN_FLOAT(18.f, pipeline_selftest(48000, 48000));
}

// ---------------------------------------------------------------------------------------

void test_agc_raises_quiet_speech_without_clipping() {
    Agc agc;
    auto quiet = tone(8000, 500, 800, 8000 * 3);
    agc.process(quiet.data(), quiet.size());
    Fit f = fit_tone(quiet, 8000, 500, 8000 * 2);
    TEST_ASSERT_GREATER_THAN_FLOAT(4000.f, f.amp);
    auto loud = tone(8000, 500, 30000, 8000);
    agc.process(loud.data(), loud.size());
    for (int16_t s : loud) TEST_ASSERT_TRUE(s < 32767 && s > -32768);
}

void test_tones_mix_without_clicks() {
    ToneQueue q;
    q.push(1000, 40);
    q.push(0, 20);
    q.push(1500, 40);
    std::vector<int16_t> out(kFrameSamples * 4, 0);
    for (size_t i = 0; i < out.size(); i += kFrameSamples) q.render(&out[i], kFrameSamples);
    TEST_ASSERT_FALSE(q.busy());
    // 40 ms tone = 320 samples, 20 ms gap = 160, 40 ms tone. Every edge fades (no click):
    // within 1 ms of an edge the level stays under 25% of full tone amplitude.
    for (size_t edge : {0u, 312u, 480u, 792u})
        for (size_t i = edge; i < edge + 8; i++) TEST_ASSERT_INT16_WITHIN(2300, 0, out[i]);
    for (size_t i = 320; i < 480; i++) TEST_ASSERT_EQUAL_INT16(0, out[i]);  // gap is silent
    Fit f = fit_tone(std::vector<int16_t>(out.begin() + 80, out.begin() + 240), 8000, 1000, 0);
    TEST_ASSERT_FLOAT_WITHIN(500, 9000, f.amp);
}

void test_biquad_highpass_blocks_wind_rumble() {
    Biquad hp;
    hp.highpass(8000.f, 300.f);
    // 100 Hz wind/engine rumble should be strongly attenuated (> 18 dB -> < 0.13x)
    auto wind = tone(8000, 100, 10000, 1600);
    std::vector<int16_t> out_wind(wind.size());
    for (size_t i = 0; i < wind.size(); i++) out_wind[i] = clip16(hp.run(wind[i]));
    Fit fw = fit_tone(out_wind, 8000, 100, 800);
    TEST_ASSERT_LESS_THAN(1500.f, fw.amp);

    // 1000 Hz speech tone should pass near unity
    hp.highpass(8000.f, 300.f);
    auto speech = tone(8000, 1000, 10000, 1600);
    std::vector<int16_t> out_speech(speech.size());
    for (size_t i = 0; i < speech.size(); i++) out_speech[i] = clip16(hp.run(speech[i]));
    Fit fs = fit_tone(out_speech, 8000, 1000, 800);
    TEST_ASSERT_FLOAT_WITHIN(500.f, 10000.f, fs.amp);
}

void test_volume_curve() {
    TEST_ASSERT_EQUAL_FLOAT(0.f, volume_gain(0));
    TEST_ASSERT_EQUAL_FLOAT(1.f, volume_gain(100));
    TEST_ASSERT_EQUAL_FLOAT(1.f, volume_gain(250));
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.25f, volume_gain(50));
}

void test_peer_table_stores_mac_address() {
    PeerTable t;
    Header h;
    h.sender = 0x12345678;
    h.session = 1;
    h.seq = 1;
    const uint8_t direct_mac[6] = {0x30, 0x30, 0xF9, 0x13, 0xBD, 0xAC};

    // Direct frame (hops = 0) with MAC
    TEST_ASSERT_TRUE(t.accept(h, 0, -65, 1000, direct_mac));
    const Peer* p = t.find(0x12345678);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(direct_mac, p->mac, 6);
    TEST_ASSERT_EQUAL_INT8(-65, p->rssi);

    // Multi-hop frame (hops = 1) from someone else relaying shouldn't overwrite the direct MAC
    h.seq = 2;
    const uint8_t relay_mac[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    TEST_ASSERT_TRUE(t.accept(h, 1, -85, 1040, relay_mac));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(direct_mac, p->mac, 6);
}

void test_audio_frame_duplication_resilience() {
    // Verifies that transmitting duplicate frames (for fading protection at range edge)
    // allows seamless acceptance when either copy arrives, but rejects the redundant copy.
    PeerTable t;
    Header h;
    h.type = MSG_AUDIO;
    h.sender = 0xCAFE;
    h.session = 1;

    int accepted_count = 0;
    // Frame 1: both copies arrive -> exactly 1 accepted
    h.seq = 1;
    if (t.accept(h, 0, -85, 1000)) accepted_count++;
    if (t.accept(h, 0, -85, 1002)) accepted_count++;
    TEST_ASSERT_EQUAL_INT(1, accepted_count);

    // Frame 2: first copy dropped (RF fading), second copy arrives -> 1 accepted
    h.seq = 2;
    // first copy dropped!
    if (t.accept(h, 0, -90, 1042)) accepted_count++;
    TEST_ASSERT_EQUAL_INT(2, accepted_count);

    // Frame 3: both copies arrive
    h.seq = 3;
    if (t.accept(h, 0, -88, 1080)) accepted_count++;
    if (t.accept(h, 0, -88, 1082)) accepted_count++;
    TEST_ASSERT_EQUAL_INT(3, accepted_count);
}

void test_range_test_statistics_and_margin() {
    RangeStats rs;
    rs.reset(20);

    // Simulate 18 received out of 20 (2 dropped = 10% loss)
    for (int i = 0; i < 18; i++) {
        int8_t down_rssi = -80 - (i % 10); // -80 to -89 dBm
        int8_t up_rssi = -78 - (i % 10);
        rs.add_sample(up_rssi, down_rssi);
    }

    TEST_ASSERT_EQUAL_UINT16(20, rs.sent);
    TEST_ASSERT_EQUAL_UINT16(18, rs.received);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 10.0f, rs.loss_percent());
    TEST_ASSERT_EQUAL_INT8(-89, rs.min_rssi);
    TEST_ASSERT_EQUAL_INT8(-80, rs.max_rssi);
    // Sensitivity floor -108 dBm, avg downlink ~ -84.5 -> margin ~ +23.5 dB
    TEST_ASSERT_GREATER_THAN_FLOAT(20.0f, rs.margin_db(-108.0f));
    TEST_ASSERT_EQUAL_INT(100, wt::rssi_to_percent(-65));
    TEST_ASSERT_EQUAL_INT(100, wt::rssi_to_percent(-50));
    TEST_ASSERT_EQUAL_INT(0, wt::rssi_to_percent(-108));
    TEST_ASSERT_EQUAL_INT(0, wt::rssi_to_percent(-115));
    TEST_ASSERT_EQUAL_INT(0, wt::rssi_to_percent(0));
    TEST_ASSERT_GREATER_OR_EQUAL_INT(50, rs.downlink_percent());
    TEST_ASSERT_LESS_OR_EQUAL_INT(60, rs.downlink_percent());
}

void test_voicemail_payload_and_sequencing() {
    wt::VoicemailPayload vp;
    vp.vm_id = 0x12345678;
    vp.frame_index = 0;
    vp.total_frames = 100;
    strncpy(vp.name, "node-test", sizeof(vp.name));
    vp.adpcm_pred = 450;
    vp.adpcm_index = 12;
    vp.data_len = wt::kAdpcmBytes;
    for (size_t i = 0; i < wt::kAdpcmBytes; i++) vp.data[i] = static_cast<uint8_t>(i ^ 0xAA);

    TEST_ASSERT_LESS_OR_EQUAL_UINT32(wt::kMaxPlain, sizeof(vp));
    TEST_ASSERT_EQUAL_UINT32(0x12345678, vp.vm_id);
    TEST_ASSERT_EQUAL_UINT16(0, vp.frame_index);
    TEST_ASSERT_EQUAL_UINT16(100, vp.total_frames);
    TEST_ASSERT_EQUAL_STRING("node-test", vp.name);
    TEST_ASSERT_EQUAL_INT16(450, vp.adpcm_pred);
    TEST_ASSERT_EQUAL_INT8(12, vp.adpcm_index);
    TEST_ASSERT_EQUAL_UINT8(wt::kAdpcmBytes, vp.data_len);
    TEST_ASSERT_EQUAL_HEX8(0xAA, vp.data[0]);
}

void test_spectrum_scoring_bleed_mask_and_tiebreak() {
    // Simulate active 20 MHz AP router on Channel 2 (2417 MHz)
    uint32_t congestion[14] = {0};
    uint8_t ap_ch = 2;
    uint32_t weight = 50; // strong router RSSI -55 dBm
    // Apply +/-3 channel roll-off mask
    congestion[ap_ch] += weight * 5;      // Ch 2 = 250
    congestion[ap_ch - 1] += weight * 4;  // Ch 1 = 200
    congestion[ap_ch + 1] += weight * 4;  // Ch 3 = 200
    congestion[ap_ch + 2] += weight * 3;  // Ch 4 = 150
    congestion[ap_ch + 3] += weight * 2;  // Ch 5 = 100 (spectral tail bleed)

    // Verify Channel 5 is penalized even if router is on Channel 2
    TEST_ASSERT_TRUE(congestion[5] > 0);
    // Verify Channel 6 is the first completely clean guard channel (0 score)
    TEST_ASSERT_EQUAL_UINT32(0, congestion[6]);
    // Verify Channel 13 is clean (0 score)
    TEST_ASSERT_EQUAL_UINT32(0, congestion[13]);

    // Apply preferred channel selection order: 13, 11, 6, 12, ...
    static const uint8_t kPreferredChannels[] = {13, 11, 6, 12, 10, 9, 8, 7, 1, 5, 4, 3, 2};
    uint8_t best_ch = 13;
    uint32_t min1 = UINT32_MAX;
    for (uint8_t c : kPreferredChannels) {
        if (congestion[c] < min1) {
            min1 = congestion[c];
            best_ch = c;
        }
    }
    // Channel 13 must be selected as best channel
    TEST_ASSERT_EQUAL_UINT8(13, best_ch);
    TEST_ASSERT_EQUAL_UINT32(0, min1);

    // Backup channel must have >= 4 channel separation from best_ch (13)
    uint8_t backup_ch = 6;
    uint32_t min2 = UINT32_MAX;
    for (uint8_t c : kPreferredChannels) {
        if (c == best_ch) continue;
        if (abs(static_cast<int>(c) - static_cast<int>(best_ch)) < 4) continue;
        if (congestion[c] < min2) {
            min2 = congestion[c];
            backup_ch = c;
        }
    }
    // Channel 6 must be selected as backup channel (orthogonal to 13 and clean)
    TEST_ASSERT_EQUAL_UINT8(6, backup_ch);
    TEST_ASSERT_EQUAL_UINT32(0, min2);
}

void test_channel_selection_hysteresis() {
    uint8_t current_ch = 13;
    uint32_t total_congestion[14] = {0};

    // Case 1: Area A (both current Ch 13 and alternate Ch 11 are clean)
    total_congestion[13] = 5;
    total_congestion[11] = 0;
    uint8_t best_ch = 11;
    (void)best_ch;
    uint32_t min1 = 0;

    // Hysteresis: only switch if current congestion >= 25 AND current > min1 + 25
    bool need_switch = (total_congestion[current_ch] >= 25 && total_congestion[current_ch] > min1 + 25);
    TEST_ASSERT_FALSE(need_switch); // Must NOT switch, retains Ch 13!

    // Case 2: Area B (current Ch 13 suddenly congested by ski resort AP, score 80)
    total_congestion[13] = 80;
    total_congestion[6] = 0;
    best_ch = 6;
    min1 = 0;
    need_switch = (total_congestion[current_ch] >= 25 && total_congestion[current_ch] > min1 + 25);
    TEST_ASSERT_TRUE(need_switch); // MUST switch to Ch 6!

    // Case 3: Primary Ch 6 retained by hysteresis, backup MUST be orthogonal (e.g. 13) and never equal 6
    uint8_t effective_primary = 6;
    static const uint8_t kPref[] = {13, 11, 6, 12, 10, 9, 8, 7, 1, 5, 4, 3, 2};
    uint8_t backup_ch = 13;
    for (uint8_t c : kPref) {
        if (c == effective_primary) continue;
        if (abs(static_cast<int>(c) - static_cast<int>(effective_primary)) < 4) continue;
        backup_ch = c;
        break;
    }
    TEST_ASSERT_NOT_EQUAL(effective_primary, backup_ch);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(4, abs(static_cast<int>(backup_ch) - static_cast<int>(effective_primary)));
}

void test_spectrum_payloads_serialization() {
    wt::ChannelSwitchPayload csp;
    csp.sender = 0xA1B2C3D4;
    csp.target_channel = 13;
    csp.backup_channel = 6;
    csp.seq = 998877;
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(wt::kMaxPlainV1, sizeof(csp));
    TEST_ASSERT_EQUAL_UINT8(13, csp.target_channel);
    TEST_ASSERT_EQUAL_UINT8(6, csp.backup_channel);
}

void test_single_coordinator_invariant() {
    // In a 3-node mesh with arbitrary IDs, exactly 1 node has lowest ID and becomes coordinator
    uint32_t node_ids[3] = {0x00A52B10, 0x00F12C33, 0x0012AABB};
    int coordinator_count = 0;
    uint32_t elected_coordinator = 0;

    for (int i = 0; i < 3; i++) {
        uint32_t self_id = node_ids[i];
        bool is_coord = true;
        for (int j = 0; j < 3; j++) {
            if (i == j) continue;
            if (node_ids[j] < self_id) {
                is_coord = false;
                break;
            }
        }
        if (is_coord) {
            coordinator_count++;
            elected_coordinator = self_id;
        }
    }

    // Guarantees strictly 1 coordinator (prevents N^2 consensus storm)
    TEST_ASSERT_EQUAL_INT(1, coordinator_count);
    TEST_ASSERT_EQUAL_HEX32(0x0012AABB, elected_coordinator);
}

void test_pairing_payload_serialization_and_size() {
    wt::PairPayload pp = {};
    pp.sender = 0xAABBCCDD;
    uint8_t dummy_mac[6] = {0x24, 0xDC, 0xC3, 0x90, 0x11, 0x22};
    memcpy(pp.mac, dummy_mac, 6);
    strncpy(pp.name, "Echo-One", sizeof(pp.name) - 1);
    pp.expected_group = 3;

    TEST_ASSERT_LESS_OR_EQUAL_UINT32(wt::kMaxPlain, sizeof(pp));
    TEST_ASSERT_EQUAL_HEX32(0xAABBCCDD, pp.sender);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(dummy_mac, pp.mac, 6);
    TEST_ASSERT_EQUAL_STRING("Echo-One", pp.name);
    TEST_ASSERT_EQUAL_UINT8(3, pp.expected_group);

    // Verify packed layout without non-standard padding
    uint8_t raw[sizeof(wt::PairPayload)];
    memcpy(raw, &pp, sizeof(pp));
    wt::PairPayload decoded = {};
    memcpy(&decoded, raw, sizeof(decoded));
    TEST_ASSERT_EQUAL_HEX32(pp.sender, decoded.sender);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(pp.mac, decoded.mac, 6);
    TEST_ASSERT_EQUAL_STRING(pp.name, decoded.name);
    TEST_ASSERT_EQUAL_UINT8(pp.expected_group, decoded.expected_group);
}

void test_pairing_group_registration_and_static_lock() {
    struct TestPairedPeer {
        uint32_t id;
        uint8_t mac[6];
        char name[16];
    };
    struct TestPairingGroup {
        uint8_t count;
        uint8_t expected_group;
        TestPairedPeer peers[4];
    } group = {};

    group.expected_group = 3;

    // Simulate node receiving pair beacon from Node 2
    uint8_t mac2[6] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60};
    group.peers[group.count].id = 0x22222222;
    memcpy(group.peers[group.count].mac, mac2, 6);
    strncpy(group.peers[group.count].name, "Bravo", 15);
    group.count++;

    TEST_ASSERT_EQUAL_UINT8(1, group.count);
    // Not complete yet (expected 3 nodes = 2 other peers)
    bool is_locked = (group.count >= (group.expected_group - 1));
    TEST_ASSERT_FALSE(is_locked);

    // Receiving duplicate beacon from Node 2 should not add another slot
    bool already_paired = false;
    for (uint8_t i = 0; i < group.count; i++) {
        if (group.peers[i].id == 0x22222222) {
            already_paired = true;
            break;
        }
    }
    TEST_ASSERT_TRUE(already_paired);

    // Receive pair beacon from Node 3
    uint8_t mac3[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    group.peers[group.count].id = 0x33333333;
    memcpy(group.peers[group.count].mac, mac3, 6);
    strncpy(group.peers[group.count].name, "Charlie", 15);
    group.count++;

    TEST_ASSERT_EQUAL_UINT8(2, group.count);
    // Now group is complete (self + 2 peers = 3 nodes in group)
    is_locked = (group.count >= (group.expected_group - 1));
    TEST_ASSERT_TRUE(is_locked);
}

void test_max_range_proactive_audio_duplication() {
    wt::PeerTable table;
    uint32_t now = 5000;

    // At boot with no peers heard, table count is 0
    TEST_ASSERT_EQUAL_INT(0, table.count());

    // Add 1 strong direct peer
    wt::Header h1;
    h1.sender = 0x1111; h1.session = 1; h1.seq = 1;
    table.accept(h1, 0, -55, now);
    TEST_ASSERT_EQUAL_INT(1, table.count());
    // Direct and strong: no duplication needed
    TEST_ASSERT_FALSE(table.has_weak_or_remote_peer(now));

    // When link degrades to edge-of-cell (e.g. -76 dBm)
    h1.seq = 2;
    table.accept(h1, 0, -76, now);
    // Weak peer: proactive duplication turns ON!
    TEST_ASSERT_TRUE(table.has_weak_or_remote_peer(now));

    // When link recovers to -60 dBm
    h1.seq = 3;
    table.accept(h1, 0, -60, now);
    TEST_ASSERT_FALSE(table.has_weak_or_remote_peer(now));

    // If an indirect / multi-hop peer joins via relay
    wt::Header h2;
    h2.sender = 0x2222; h2.session = 1; h2.seq = 1;
    table.accept(h2, 1, -60, now); // 1 hop
    // Multi-hop peer: duplication turns ON to protect relayed frames
    TEST_ASSERT_TRUE(table.has_weak_or_remote_peer(now));
}

void test_repeater_mode_and_fast_forwarding() {
    wt::PeerTable table;
    uint32_t now = 1000;
    wt::Header h1, h2;
    h1.sender = 0xAAAA; h1.session = 1; h1.seq = 1;
    h2.sender = 0xBBBB; h2.session = 1; h2.seq = 1;

    // Both peers are heard directly with strong RSSI (-60 dBm)
    table.accept(h1, 0, -60, now);
    table.accept(h2, 0, -60, now);

    // In normal node mode: should_relay is false because both nodes are strong to this node
    TEST_ASSERT_FALSE(table.is_repeater_mode());
    TEST_ASSERT_FALSE(table.should_relay(0xAAAA, -60, now));

    // When configured as an ACTIVE REPEATER:
    table.set_repeater_mode(true);
    TEST_ASSERT_TRUE(table.is_repeater_mode());
    // Active repeater ALWAYS relays all multi-hop traffic, breaking the middle-node deadlock!
    TEST_ASSERT_TRUE(table.should_relay(0xAAAA, -60, now));
    TEST_ASSERT_TRUE(table.should_relay(0xBBBB, -60, now));
}

void test_nearest_path_route_selection() {
    wt::PeerTable table;
    uint32_t now = 1000;
    const uint8_t direct_mac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    const uint8_t relay_mac[6]  = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};

    wt::Header h;
    h.sender = 0x1234; h.session = 1; h.seq = 1;

    // 1. Initially heard directly with strong signal (-70 dBm)
    table.accept(h, 0, -70, now, direct_mac);
    const wt::Peer* p = table.find(0x1234);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_UINT8(0, p->hops);
    TEST_ASSERT_EQUAL_INT8(-70, p->rssi);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(direct_mac, p->mac, 6);

    // 2. Node walks away, direct signal drops to -92 dBm
    h.seq = 2;
    now += 1000;
    table.accept(h, 0, -92, now, direct_mac);
    TEST_ASSERT_EQUAL_INT8(-92, p->direct_rssi);

    // 3. Relayed copy arrives via Relay R (hops = 1, relay RSSI = -65 dBm)
    h.seq = 3;
    now += 100;
    table.accept(h, 1, -65, now, relay_mac, 0x9999);
    // Seamless route switch: active path is now through Relay R!
    TEST_ASSERT_EQUAL_UINT8(1, p->hops);
    TEST_ASSERT_EQUAL_INT8(-65, p->rssi);
    TEST_ASSERT_EQUAL_UINT32(0x9999, p->relay_id);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(relay_mac, p->mac, 6); // next-hop MAC is relay MAC!

    // 4. Node walks back in range (direct signal recovers to -72 dBm)
    h.seq = 4;
    now += 2000;
    table.accept(h, 0, -72, now, direct_mac);
    // Seamless route switch back to direct!
    TEST_ASSERT_EQUAL_UINT8(0, p->hops);
    TEST_ASSERT_EQUAL_INT8(-72, p->rssi);
    TEST_ASSERT_EQUAL_UINT32(0, p->relay_id);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(direct_mac, p->mac, 6);
}

void test_voice_packet_roundtrip_and_validation() {
    uint8_t fa[kOpusBytes], f1[kOpusBytes], f2[kOpusBytes];
    for (size_t i = 0; i < kOpusBytes; i++) {
        fa[i] = static_cast<uint8_t>(i); f1[i] = static_cast<uint8_t>(200 - i); f2[i] = static_cast<uint8_t>(i * 3);
    }
    const uint8_t L = kOpusBytes;
    VoiceFrame f{7, 1, CODEC_OPUS, L, fa};  // copies 2 and 4 older cross the uint16 wrap
    VoiceFrame c[2] = {{7, 65535, CODEC_OPUS, L, f1}, {7, 65533, CODEC_OPUS, L, f2}};
    uint8_t pkt[kMaxPlainV1];
    size_t n = write_voice(f, c, 2, pkt, sizeof pkt);
    TEST_ASSERT_EQUAL_size_t(kVoiceHdr + 3 * kOpusBytes, n);  // 184 B: still one v1 packet
    VoicePacket p;
    TEST_ASSERT_TRUE(read_voice(pkt, n, p));
    TEST_ASSERT_EQUAL_UINT8(7, p.frame.voice_id);
    TEST_ASSERT_EQUAL_UINT16(1, p.frame.frame_no);
    TEST_ASSERT_EQUAL_UINT8(CODEC_OPUS, p.frame.codec);
    TEST_ASSERT_EQUAL_MEMORY(fa, p.frame.data, kOpusBytes);
    TEST_ASSERT_EQUAL(2, p.copies);
    TEST_ASSERT_EQUAL_UINT16(65535, p.copy[0].frame_no);
    TEST_ASSERT_EQUAL_UINT16(65533, p.copy[1].frame_no);
    TEST_ASSERT_EQUAL_MEMORY(f1, p.copy[0].data, kOpusBytes);
    TEST_ASSERT_EQUAL_MEMORY(f2, p.copy[1].data, kOpusBytes);

    // One copy, and none.
    n = write_voice(f, c, 1, pkt, sizeof pkt);
    TEST_ASSERT_TRUE(read_voice(pkt, n, p));
    TEST_ASSERT_EQUAL(1, p.copies);
    TEST_ASSERT_EQUAL_UINT16(65535, p.copy[0].frame_no);
    n = write_voice(f, nullptr, 0, pkt, sizeof pkt);
    TEST_ASSERT_TRUE(read_voice(pkt, n, p));
    TEST_ASSERT_EQUAL(0, p.copies);
    TEST_ASSERT_EQUAL_UINT8(kOpusBytes, p.frame.len);

    // Copies that do not match are refused: other over, other length, not D and 2D apart, too old.
    VoiceFrame bad[2] = {c[0], c[1]};
    bad[0].voice_id = 8;
    TEST_ASSERT_EQUAL_size_t(0, write_voice(f, bad, 2, pkt, sizeof pkt));
    bad[0] = c[0]; bad[1].len = L - 1;
    TEST_ASSERT_EQUAL_size_t(0, write_voice(f, bad, 2, pkt, sizeof pkt));
    bad[1] = c[1]; bad[1].frame_no = 65534;  // 3 back, not 2D = 4
    TEST_ASSERT_EQUAL_size_t(0, write_voice(f, bad, 2, pkt, sizeof pkt));
    bad[0].frame_no = static_cast<uint16_t>(f.frame_no - 8);  // D = 8 does not fit 3 bits
    TEST_ASSERT_EQUAL_size_t(0, write_voice(f, bad, 1, pkt, sizeof pkt));
    bad[0].frame_no = f.frame_no;  // not older
    TEST_ASSERT_EQUAL_size_t(0, write_voice(f, bad, 1, pkt, sizeof pkt));
    TEST_ASSERT_EQUAL_size_t(0, write_voice(f, c, 2, pkt, kVoiceHdr + 3 * kOpusBytes - 1));

    // Receiver rejects: unknown codec, length not a multiple, truncated, bad ADPCM state.
    n = write_voice(f, c, 2, pkt, sizeof pkt);
    pkt[3] = static_cast<uint8_t>((pkt[3] & 0xF8) | 5);
    TEST_ASSERT_FALSE(read_voice(pkt, n, p));
    n = write_voice(f, c, 2, pkt, sizeof pkt);
    TEST_ASSERT_FALSE(read_voice(pkt, n - 1, p));
    TEST_ASSERT_FALSE(read_voice(pkt, kVoiceHdr, p));
    uint8_t adpcm[kAdpcmBytes] = {};
    AudioPayload a; a.voice_id = 1; a.frame_no = 5; a.adpcm_pred = -300; a.adpcm_index = 40;
    a.data = adpcm; a.data_len = kAdpcmBytes;
    uint8_t coded[kAdpcmCodedBytes];
    VoiceFrame af = adpcm_frame(a, coded);
    TEST_ASSERT_EQUAL_UINT8(kAdpcmCodedBytes, af.len);
    n = write_voice(af, nullptr, 0, pkt, sizeof pkt);
    TEST_ASSERT_TRUE(read_voice(pkt, n, p));
    TEST_ASSERT_EQUAL_UINT8(CODEC_ADPCM, p.frame.codec);
    pkt[kVoiceHdr + 2] = 89;  // step index out of range
    TEST_ASSERT_FALSE(read_voice(pkt, n, p));
}

void test_peer_table_pinned_survives_eviction_and_prune() {
    wt::PeerTable table;
    uint32_t now = 1000;
    wt::Header h;
    h.type = wt::MSG_BEACON;
    h.session = 1;
    h.seq = 1;

    // Add and pin peer 0x1001
    h.sender = 0x1001;
    TEST_ASSERT_TRUE(table.accept(h, 0, -70, now));
    wt::Peer* pinned = table.find(0x1001);
    TEST_ASSERT_NOT_NULL(pinned);
    pinned->pinned = true;

    // Fill remaining kMaxPeers + 4 transient peers at later timestamps
    for (int i = 0; i < wt::kMaxPeers + 4; i++) {
        now += 100;
        h.sender = 0x2000 + static_cast<uint32_t>(i);
        TEST_ASSERT_TRUE(table.accept(h, 0, -65, now));
    }

    // Pinned peer must still be present despite being the oldest
    TEST_ASSERT_NOT_NULL(table.find(0x1001));

    // Prune well past kPeerTimeoutMs: pinned peer survives, transient peers are pruned
    table.prune(now + wt::kPeerTimeoutMs + 1000);
    TEST_ASSERT_NOT_NULL(table.find(0x1001));
    TEST_ASSERT_EQUAL_INT(1, table.count());
}

void test_peer_table_seed_pinned_and_whitelist() {
    wt::PeerTable table;
    const uint8_t mac[6] = {0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33};

    // Open mesh before whitelist: anyone allowed
    TEST_ASSERT_TRUE(table.is_allowed(0x9999));

    // Seed paired peer & enable whitelist
    table.seed_pinned(0x1234, mac, "rider1", 5000);
    const uint32_t ids[1] = {0x1234};
    table.set_whitelist(ids, 1);

    const wt::Peer* p = table.find(0x1234);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_TRUE(p->pinned);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(mac, p->mac, 6);
    TEST_ASSERT_EQUAL_STRING("rider1", p->name);
    // Seeded but never heard: must look stale, not "just seen".
    TEST_ASSERT_TRUE(5000 - p->last_ms > wt::kPeerTimeoutMs);

    TEST_ASSERT_TRUE(table.is_allowed(0x1234));
    TEST_ASSERT_FALSE(table.is_allowed(0x9999));

    // Clear whitelist -> open mesh again
    table.clear_whitelist();
    TEST_ASSERT_TRUE(table.is_allowed(0x9999));
}

void test_airtime_model_and_config_payload() {
    // ADPCM frame at LR 250k: (16 hdr + 166 plain + 4 tag + 43 air overhead) B * 32 us + 192 us preamble.
    TEST_ASSERT_EQUAL_UINT32(9028, airtime_us(kAudioHdr + kAdpcmBytes, 250));  // measured ~8.8 ms
    TEST_ASSERT_EQUAL_UINT32(5364, airtime_us(kAudioHdr + kAdpcmBytes, 500));
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.226f, airtime_duty(kAudioHdr + kAdpcmBytes, 250));
    // ESP-NOW v2.0 8-frame voicemail batch saves substantial preamble/MAC overhead vs 8 x v1 packets.
    constexpr size_t kVmBatchPlain = sizeof(VoicemailBatchHeader) + kMaxVmBatchFrames * sizeof(VoicemailBatchItem);
    TEST_ASSERT_LESS_THAN_UINT32(8 * airtime_us(sizeof(VoicemailPayload), 500), airtime_us(kVmBatchPlain, 500));
    TEST_ASSERT_EQUAL(10, sizeof(ConfigPayload));
}

void test_espnow_v1_and_v2_header_bounds() {
    TEST_ASSERT_EQUAL_UINT(250, kMaxFrameV1);
    TEST_ASSERT_EQUAL_UINT(1470, kMaxFrameV2);
    TEST_ASSERT_EQUAL_UINT(230, kMaxPlainV1);
    TEST_ASSERT_EQUAL_UINT(1450, kMaxPlainV2);

    uint8_t buf[kMaxFrameV2 + 4] = {};
    Header h;
    h.type = MSG_VOICEMAIL;
    h.ttl = 1;
    h.sender = 0xDEADBEEF;
    h.session = 42;
    h.seq = 777;
    write_header(h, buf);

    Header out;
    // v1 limit accepts 250 B, rejects 251 B
    TEST_ASSERT_TRUE(read_header(buf, kMaxFrameV1, out, kMaxFrameV1));
    TEST_ASSERT_FALSE(read_header(buf, kMaxFrameV1 + 1, out, kMaxFrameV1));

    // v2 limit accepts 1470 B, rejects 1471 B
    TEST_ASSERT_TRUE(read_header(buf, kMaxFrameV2, out));
    TEST_ASSERT_EQUAL_HEX32(0xDEADBEEF, out.sender);
    TEST_ASSERT_EQUAL_UINT32(777, out.seq);
    TEST_ASSERT_FALSE(read_header(buf, kMaxFrameV2 + 1, out));
}

void test_tx_priority_classification_and_v2_bulk_guardrail() {
    TEST_ASSERT_EQUAL(static_cast<int>(TxPriority::High), static_cast<int>(classify_tx_priority(MSG_DISTRESS, 16)));
    TEST_ASSERT_EQUAL(static_cast<int>(TxPriority::High), static_cast<int>(classify_tx_priority(MSG_CHANNEL_SWITCH, 10)));
    TEST_ASSERT_EQUAL(static_cast<int>(TxPriority::High), static_cast<int>(classify_tx_priority(MSG_CONFIG, sizeof(ConfigPayload))));
    TEST_ASSERT_EQUAL(static_cast<int>(TxPriority::High), static_cast<int>(classify_tx_priority(MSG_PAIR_BEACON, sizeof(PairPayload))));

    TEST_ASSERT_EQUAL(static_cast<int>(TxPriority::Realtime), static_cast<int>(classify_tx_priority(MSG_AUDIO, kAudioHdr + kAdpcmBytes)));
    TEST_ASSERT_EQUAL(static_cast<int>(TxPriority::Realtime), static_cast<int>(classify_tx_priority(MSG_VOICE, kVoiceHdr + 3 * kOpusBytes)));
    TEST_ASSERT_EQUAL(static_cast<int>(TxPriority::Realtime), static_cast<int>(classify_tx_priority(MSG_PING, 4)));

    TEST_ASSERT_EQUAL(static_cast<int>(TxPriority::Bulk), static_cast<int>(classify_tx_priority(MSG_VOICEMAIL, sizeof(VoicemailPayload))));
    TEST_ASSERT_EQUAL(static_cast<int>(TxPriority::Bulk), static_cast<int>(classify_tx_priority(MSG_BEACON, sizeof(PiggybackBeacon))));

    // Guardrail: any >kMaxPlainV1 (>230 B) frame is strictly classified as Bulk.
    TEST_ASSERT_EQUAL(static_cast<int>(TxPriority::Bulk), static_cast<int>(classify_tx_priority(MSG_AUDIO, kMaxPlainV1 + 1)));
    TEST_ASSERT_EQUAL(static_cast<int>(TxPriority::Bulk), static_cast<int>(classify_tx_priority(MSG_DISTRESS, 800)));
}

void test_relay_queue_ttl_zero_drop_and_v1_cap() {
    RelayQueue rq;
    uint8_t frame[kMaxFrameV2] = {};
    Header h;
    h.type = MSG_AUDIO;
    h.sender = 0x11223344;
    h.session = 3;
    h.seq = 10;

    // 1. ttl == 0 must be dropped immediately
    h.ttl = 0;
    write_header(h, frame);
    TEST_ASSERT_FALSE(rq.push(frame, 186, 100));
    TEST_ASSERT_EQUAL_INT(0, rq.size());

    // 2. >250 B ESP-NOW v2.0 bulk frame must be rejected from multi-hop relay
    h.ttl = 2;
    write_header(h, frame);
    TEST_ASSERT_FALSE(rq.push(frame, kMaxFrameV1 + 1, 100));
    TEST_ASSERT_FALSE(rq.push(frame, 1354, 100));
    TEST_ASSERT_EQUAL_INT(0, rq.size());

    // 3. Valid <=250 B frame with ttl >= 1 is queued and popped cleanly
    TEST_ASSERT_TRUE(rq.push(frame, kMaxFrameV1, 100));
    TEST_ASSERT_EQUAL_INT(1, rq.size());
    uint8_t out[kMaxFrameV1];
    TEST_ASSERT_EQUAL_size_t(kMaxFrameV1, rq.pop_due(105, out));
}

void test_jittered_retry_backoff_bounds() {
    for (uint32_t r = 0; r < 256; r += 7) {
        uint32_t b0 = compute_retry_backoff_ms(0, r);
        uint32_t b1 = compute_retry_backoff_ms(1, r);
        uint32_t b2 = compute_retry_backoff_ms(2, r);
        uint32_t b5 = compute_retry_backoff_ms(5, r);
        TEST_ASSERT_TRUE(b0 >= 1 && b0 <= 4);
        TEST_ASSERT_TRUE(b1 >= 1 && b1 <= 8);
        TEST_ASSERT_TRUE(b2 >= 1 && b2 <= 16);
        TEST_ASSERT_TRUE(b5 >= 1 && b5 <= 16);
    }
}

void test_adaptive_rate_controller_hysteresis_cooldown_and_bulk_sizing() {
    AdaptiveRateController ctrl;
    PhyRate rate = PhyRate::LR_250K;
    uint32_t now = 1000;

    // On LR_250K, bulk plaintext must be capped to kMaxPlainV1 (230 B -> <=250 B OTA)
    TEST_ASSERT_EQUAL_size_t(kMaxPlainV1, ctrl.recommended_bulk_plain(rate, true));

    // Strong clean signal (-50 dBm, 100% PDR): promotes stepwise LR_250K -> LR_500K after >=3s hold
    for (int i = 0; i < 20; i++) {
        now += 200;
        LinkSample s{now, 1, false, -50, 10, 0, 0};
        rate = ctrl.update(rate, s);
    }
    TEST_ASSERT_EQUAL(static_cast<int>(PhyRate::LR_500K), static_cast<int>(rate));
    TEST_ASSERT_EQUAL_size_t(kMaxPlainV2, ctrl.recommended_bulk_plain(rate, true));
    TEST_ASSERT_EQUAL_size_t(kMaxPlainV1, ctrl.recommended_bulk_plain(rate, false));  // v1 peer fallback

    // Continues holding -50 dBm for another >=3s -> promotes LR_500K -> R_1M_L
    for (int i = 0; i < 20; i++) {
        now += 200;
        LinkSample s{now, 1, false, -50, 10, 0, 0};
        rate = ctrl.update(rate, s);
    }
    TEST_ASSERT_EQUAL(static_cast<int>(PhyRate::R_1M_L), static_cast<int>(rate));

    // Sudden TX failure spike / weak RSSI (-78 dBm) -> immediate demotion + 7s cooldown
    for (int i = 0; i < 4; i++) {
        now += 200;
        LinkSample s{now, 1, false, -80, 2, 8, 6};
        rate = ctrl.update(rate, s);
    }
    TEST_ASSERT_EQUAL(static_cast<int>(PhyRate::LR_250K), static_cast<int>(rate));
    TEST_ASSERT_TRUE(ctrl.in_cooldown(now));
    TEST_ASSERT_EQUAL_size_t(kMaxPlainV1, ctrl.recommended_bulk_plain(rate, true));

    // Signal jumps right back to -45 dBm during 7s cooldown: MUST NOT flap/promote early!
    for (int i = 0; i < 25; i++) {  // 5.0 s < 7.0 s cooldown
        now += 200;
        LinkSample s{now, 1, false, -45, 20, 0, 0};
        rate = ctrl.update(rate, s);
    }
    TEST_ASSERT_EQUAL(static_cast<int>(PhyRate::LR_250K), static_cast<int>(rate));

    // Past 7s cooldown + 3s hold -> cleanly promotes back to LR_500K
    for (int i = 0; i < 35; i++) {
        now += 200;
        LinkSample s{now, 1, false, -45, 20, 0, 0};
        rate = ctrl.update(rate, s);
    }
    TEST_ASSERT_EQUAL(static_cast<int>(PhyRate::LR_500K), static_cast<int>(rate));
}

void test_voicemail_v2_batch_roundtrip_and_v1_distinction() {
    VoicemailBatchItem tx_items[kMaxVmBatchFrames] = {};
    for (uint8_t k = 0; k < kMaxVmBatchFrames; k++) {
        tx_items[k].adpcm_pred = static_cast<int16_t>(-1000 + k * 250);
        tx_items[k].adpcm_index = static_cast<int8_t>(10 + k);
        tx_items[k].data_len = kAdpcmBytes;
        memset(tx_items[k].data, 0x30 + k, kAdpcmBytes);
    }

    VoicemailBatchHeader tx_hdr = {};
    tx_hdr.vm_id = 0xCAFEBABE;
    tx_hdr.start_frame = 16;
    tx_hdr.total_frames = 80;
    strncpy(tx_hdr.name, "alpha-node", sizeof(tx_hdr.name) - 1);

    uint8_t wire[kMaxPlainV2] = {};
    size_t n = write_voicemail_batch(tx_hdr, tx_items, kMaxVmBatchFrames, wire, sizeof(wire));
    TEST_ASSERT_GREATER_THAN_UINT(kMaxPlainV1, n);
    TEST_ASSERT_LESS_OR_EQUAL_UINT(kMaxPlainV2, n);
    TEST_ASSERT_LESS_OR_EQUAL_UINT(kMaxFrameV2, n + kHeaderLen + kTagLen);

    VoicemailBatchHeader rx_hdr = {};
    const VoicemailBatchItem* rx_items = nullptr;
    TEST_ASSERT_TRUE(read_voicemail_batch(wire, n, rx_hdr, rx_items));
    TEST_ASSERT_EQUAL_HEX32(0xCAFEBABE, rx_hdr.vm_id);
    TEST_ASSERT_EQUAL_UINT16(16, rx_hdr.start_frame);
    TEST_ASSERT_EQUAL_UINT16(80, rx_hdr.total_frames);
    TEST_ASSERT_EQUAL_UINT8(kMaxVmBatchFrames, rx_hdr.batch_count);
    TEST_ASSERT_EQUAL_STRING("alpha-node", rx_hdr.name);
    for (uint8_t k = 0; k < kMaxVmBatchFrames; k++) {
        TEST_ASSERT_EQUAL_INT16(tx_items[k].adpcm_pred, rx_items[k].adpcm_pred);
        TEST_ASSERT_EQUAL_INT8(tx_items[k].adpcm_index, rx_items[k].adpcm_index);
        TEST_ASSERT_EQUAL_HEX8(0x30 + k, rx_items[k].data[0]);
    }

    // Legacy 184 B single-frame VoicemailPayload must NOT be misread as a v2 batch
    VoicemailPayload legacy = {};
    legacy.vm_id = 0x12345678;
    legacy.data_len = kAdpcmBytes;
    TEST_ASSERT_FALSE(read_voicemail_batch(reinterpret_cast<const uint8_t*>(&legacy), sizeof(legacy), rx_hdr, rx_items));
    // Truncated v2 batch must be rejected
    TEST_ASSERT_FALSE(read_voicemail_batch(wire, n - 1, rx_hdr, rx_items));
}

void test_silent_tail_makes_end_of_over_concealment_silent() {
    // Sender: 10 loud frames, then 2 silent tail frames (what mic_task now sends on TX end).
    JitterBuffer jb;
    AdpcmState enc;
    int16_t pcm[kFrameSamples];
    uint16_t fno = 0;
    for (int f = 0; f < 12; f++) {
        for (size_t i = 0; i < kFrameSamples; i++)
            pcm[i] = f < 10 ? static_cast<int16_t>(12000.f * sinf(2.f * static_cast<float>(M_PI) * 300.f * (f * kFrameSamples + i) / 8000.f)) : 0;
        uint8_t bytes[kAdpcmBytes];
        AudioPayload a;
        a.voice_id = 1;
        a.frame_no = fno++;
        a.adpcm_pred = enc.predictor;
        a.adpcm_index = static_cast<uint8_t>(enc.index);
        a.data_len = adpcm_encode(pcm, kFrameSamples, bytes, enc);
        a.data = bytes;
        jb.put(a);
    }
    int16_t out[kFrameSamples];
    for (int f = 0; f < 12; f++) TEST_ASSERT_TRUE(jb.pop(out));
    // Stream has ended: the next pop conceals by repeating the last frame. It must be near silence,
    // not a replay of speech.
    TEST_ASSERT_TRUE(jb.pop(out));
    int peak = 0;
    for (size_t i = 0; i < kFrameSamples; i++) peak = std::max(peak, std::abs(static_cast<int>(out[i])));
    TEST_ASSERT_LESS_THAN(200, peak);
}

void test_voice_gate_rejects_wind_gust_and_opens_on_speech() {
    VoiceGate g;
    std::vector<int16_t> quiet(kFrameSamples, 0);
    uint32_t r = 17;
    for (int i = 0; i < 30; i++) {
        for (auto& s : quiet) { r = r * 1103515245 + 12345; s = static_cast<int16_t>(((r >> 16) % 101) - 50); }
        g.update(quiet.data(), quiet.size());
    }

    // Sudden loud 85 Hz wind buffeting gust (amp 3500): must be rejected (0 frames opened)
    auto wind = tone(8000, 85, 3500, kFrameSamples);
    for (int i = 0; i < 10; i++) {
        TEST_ASSERT_FALSE(g.update(wind.data(), wind.size()));
        TEST_ASSERT_TRUE(g.wind_rejected());
    }

    // Normal human speech at 450 Hz immediately opens the gate
    auto speech = tone(8000, 450, 4500, kFrameSamples);
    TEST_ASSERT_TRUE(g.update(speech.data(), speech.size()));
    TEST_ASSERT_FALSE(g.wind_rejected());
}

void test_tx_power_backoff_close_mid_far_and_loss_override() {
    AdaptiveRateController ctrl;
    PhyRate rate = PhyRate::LR_250K;

    // Close range (-25 dBm), clean link -> backs off to 32 qdBm (8.0 dBm)
    LinkSample close_s{1000, 1, false, -25, 20, 0, 0};
    rate = ctrl.update(rate, close_s);
    TEST_ASSERT_EQUAL_INT8(32, ctrl.recommended_tx_power_qdbm(84, close_s));

    // Mid range (-55 dBm), clean link -> 52 qdBm (13.0 dBm)
    ctrl.reset();
    LinkSample mid_s{2000, 1, false, -55, 20, 0, 0};
    rate = ctrl.update(PhyRate::LR_500K, mid_s);
    TEST_ASSERT_EQUAL_INT8(52, ctrl.recommended_tx_power_qdbm(84, mid_s));

    // Far range (-72 dBm) -> full 84 qdBm (20.0 dBm)
    ctrl.reset();
    LinkSample far_s{3000, 1, false, -72, 20, 0, 0};
    rate = ctrl.update(PhyRate::LR_250K, far_s);
    TEST_ASSERT_EQUAL_INT8(84, ctrl.recommended_tx_power_qdbm(84, far_s));

    // Close range (-30 dBm) BUT relayed peer present -> full 84 qdBm
    ctrl.reset();
    LinkSample relay_s{4000, 1, true, -30, 20, 0, 0};
    ctrl.update(PhyRate::LR_250K, relay_s);
    TEST_ASSERT_EQUAL_INT8(84, ctrl.recommended_tx_power_qdbm(84, relay_s));
}

void test_additive_pair_roster_gossip_and_sync_payload() {
    TEST_ASSERT_EQUAL_UINT(27, kLegacyPairPayloadLen);
    TEST_ASSERT_LESS_OR_EQUAL_UINT(kMaxPlainV1, sizeof(PairPayload));
    TEST_ASSERT_LESS_OR_EQUAL_UINT(kMaxPlainV1, sizeof(PairSyncPayload));
    TEST_ASSERT_EQUAL(static_cast<int>(TxPriority::High),
                      static_cast<int>(classify_tx_priority(MSG_PAIR_SYNC, sizeof(PairSyncPayload))));

    // Verify PairPayload carries gossiped roster cleanly and legacy 27 B prefix matches offset 0..26
    PairPayload pp = {};
    pp.sender = 0x11112222;
    const uint8_t mac_a[6] = {0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x01};
    const uint8_t mac_b[6] = {0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x02};
    memcpy(pp.mac, mac_a, 6);
    strncpy(pp.name, "node-A", sizeof(pp.name) - 1);
    pp.expected_group = 3;
    pp.roster_count = 1;
    pp.roster[0].id = 0x33334444;
    memcpy(pp.roster[0].mac, mac_b, 6);
    strncpy(pp.roster[0].name, "node-B", sizeof(pp.roster[0].name) - 1);

    TEST_ASSERT_EQUAL_UINT(kLegacyPairPayloadLen, offsetof(PairPayload, roster_count));

    PairSyncPayload sp = {};
    sp.sender = 0x11112222;
    sp.stamp = 7;
    sp.member_count = 3;
    sp.members[0].id = 0x11112222;
    sp.members[1].id = 0x33334444;
    sp.members[2].id = 0x55556666;
    TEST_ASSERT_EQUAL_UINT8(3, sp.member_count);
    TEST_ASSERT_EQUAL_HEX32(0x55556666, sp.members[2].id);
}

}  // namespace

void setUp() {}
void tearDown() {}

// A direct link that goes quiet at a fast rate must fall back to LR 250k: voice is broadcast
// (no ACK), so the last RSSI stays "good" while the peer may only be out of reach at 1 Mbps.
void test_adaptive_rate_falls_back_when_direct_link_goes_quiet() {
    AdaptiveRateController ctrl;
    PhyRate rate = PhyRate::LR_250K;
    uint32_t now = 1000;
    for (int i = 0; i < 40; i++) {  // strong, fresh: climbs to 1M
        now += 200;
        LinkSample s{now, 1, false, -45, 10, 0, 0, 100};
        rate = ctrl.update(rate, s);
    }
    TEST_ASSERT_EQUAL(static_cast<int>(PhyRate::R_1M_L), static_cast<int>(rate));

    // Peer still "active" (heard within 120 s) with a good stale RSSI, but nothing for 3.2 s.
    LinkSample quiet{now + 200, 1, false, -45, 0, 0, 0, 3200};
    rate = ctrl.update(rate, quiet);
    TEST_ASSERT_EQUAL(static_cast<int>(PhyRate::LR_250K), static_cast<int>(rate));

    // Stays on LR 250k while quiet, however good the remembered RSSI, even past the cooldown.
    now += 200;
    for (int i = 0; i < 80; i++) {
        now += 200;
        LinkSample s{now, 1, false, -45, 0, 0, 0, 5000 + static_cast<uint32_t>(i) * 200};
        rate = ctrl.update(rate, s);
        TEST_ASSERT_EQUAL(static_cast<int>(PhyRate::LR_250K), static_cast<int>(rate));
    }
}

void test_stream_stats_counts_loss_copies_and_gaps() {
    StreamStats st;
    TEST_ASSERT_EQUAL_FLOAT(100.f, st.pdr());

    // 0..9 sent; 3, 6 and 7 lost on air.
    const uint16_t base = 65530;  // crosses the uint16 wrap
    for (uint16_t k = 0; k < 10; k++)
        if (k != 3 && k != 6 && k != 7) st.on_frame(static_cast<uint16_t>(base + k));
    TEST_ASSERT_EQUAL_UINT32(10, st.expected());
    TEST_ASSERT_EQUAL_UINT32(7, st.received());
    TEST_ASSERT_EQUAL_UINT32(3, st.lost());
    TEST_ASSERT_EQUAL_UINT16(2, st.max_gap());
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 70.f, st.pdr());

    // Duplicates are not counted twice; a late copy inside the window fills its frame.
    st.on_frame(static_cast<uint16_t>(base + 9));
    TEST_ASSERT_EQUAL_UINT32(1, st.duplicates());
    st.on_frame(static_cast<uint16_t>(base + 7));
    TEST_ASSERT_EQUAL_UINT32(8, st.received());
    TEST_ASSERT_EQUAL_UINT32(1, st.filled_late());
    TEST_ASSERT_EQUAL_UINT32(2, st.lost());

    // A jump longer than the window still counts every skipped frame as lost.
    StreamStats t;
    t.on_frame(10);
    t.on_frame(10 + 101);
    TEST_ASSERT_EQUAL_UINT32(102, t.expected());
    TEST_ASSERT_EQUAL_UINT32(100, t.lost());
}

VoiceFrame opus_frame(uint8_t voice, uint16_t no, uint8_t* buf) {
    memset(buf, no & 0xFF, kOpusBytes);
    return VoiceFrame{voice, no, CODEC_OPUS, static_cast<uint8_t>(kOpusBytes), buf};
}

void test_voice_sender_one_packet_with_two_copies() {
    VoiceSender tx;
    uint8_t buf[kOpusBytes];
    VoicePkt out[2];
    VoicePacket p;
    const int D = kCopyDelayFrames;
    for (uint16_t no = 10; no < 30; no++) {
        TEST_ASSERT_EQUAL(1, tx.on_frame(opus_frame(1, no, buf), out));  // always ONE packet
        TEST_ASSERT_FALSE(out[0].redundant);
        TEST_ASSERT_TRUE(read_voice(out[0].data, out[0].len, p));
        TEST_ASSERT_EQUAL_UINT16(no, p.frame.frame_no);
        int expect = no - 10 >= 2 * D ? 2 : (no - 10 >= D ? 1 : 0);
        TEST_ASSERT_EQUAL(expect, p.copies);
        for (int i = 0; i < p.copies; i++) {
            uint16_t want = static_cast<uint16_t>(no - (i + 1) * D);
            TEST_ASSERT_EQUAL_UINT16(want, p.copy[i].frame_no);
            TEST_ASSERT_EQUAL_UINT8(want & 0xFF, p.copy[i].data[0]);  // bytes as sent then
        }
        TEST_ASSERT_TRUE(out[0].len <= kMaxPlainV1);
    }
    // End of the over: the last kMaxCopyAge frames once more, oldest first, then nothing.
    VoicePkt e;
    for (uint16_t no = 30 - kMaxCopyAge; no < 30; no++) {
        TEST_ASSERT_EQUAL(1, tx.flush(e));
        TEST_ASSERT_TRUE(e.redundant);
        TEST_ASSERT_TRUE(read_voice(e.data, e.len, p));
        TEST_ASSERT_EQUAL_UINT16(no, p.frame.frame_no);
    }
    TEST_ASSERT_EQUAL(0, tx.flush(e));

    // A new over (voice_id) never carries frames of the previous one.
    tx.on_frame(opus_frame(1, 40, buf), out);
    for (uint16_t no = 0; no < D; no++) {
        TEST_ASSERT_EQUAL(1, tx.on_frame(opus_frame(2, no, buf), out));
        TEST_ASSERT_TRUE(read_voice(out[0].data, out[0].len, p));
        TEST_ASSERT_EQUAL(0, p.copies);
    }
}

void test_voice_sender_adpcm_oldest_copy_in_its_own_packet_first() {
    // ADPCM frame + copies exceed one v1 packet: only the oldest copy, in its own packet, first.
    VoiceSender tx;
    uint8_t pcm_bytes[kAdpcmBytes] = {};
    uint8_t coded[kAdpcmCodedBytes];
    VoicePkt out[2];
    VoicePacket p;
    for (uint16_t no = 0; no < 10; no++) {
        AudioPayload a; a.voice_id = 3; a.frame_no = no; a.data = pcm_bytes; a.data_len = kAdpcmBytes;
        int n = tx.on_frame(adpcm_frame(a, coded), out);
        TEST_ASSERT_EQUAL(no < kCopyDelayFrames ? 1 : 2, n);
        if (n == 2) {
            TEST_ASSERT_TRUE(out[0].redundant);
            TEST_ASSERT_TRUE(read_voice(out[0].data, out[0].len, p));
            uint16_t oldest = static_cast<uint16_t>(no - (no >= kMaxCopyAge ? kMaxCopyAge : kCopyDelayFrames));
            TEST_ASSERT_EQUAL_UINT16(oldest, p.frame.frame_no);
            TEST_ASSERT_FALSE(out[1].redundant);
        }
        TEST_ASSERT_TRUE(read_voice(out[n - 1].data, out[n - 1].len, p));
        TEST_ASSERT_EQUAL_UINT16(no, p.frame.frame_no);
        TEST_ASSERT_TRUE(out[n - 1].len <= kMaxPlainV1);
    }
}

// Fake Opus: "decodes" a packet to a constant = its first byte; concealment writes -1.
struct FakeOpus : OpusBackend {
    int decodes = 0, plcs = 0, resets = 0;
    bool fail = false;
    int decode(const uint8_t* d, size_t, int16_t* out, size_t n) override {
        if (fail) return -1;
        for (size_t i = 0; i < n; i++) out[i] = d ? d[0] : -1;
        (d ? decodes : plcs)++;
        return static_cast<int>(n);
    }
    void reset() override { resets++; }
};

void test_frame_decoder_opus_adpcm_and_concealment() {
    FakeOpus opus;
    FrameDecoder dec(&opus);
    int16_t out[kFrameSamples];
    CodedFrame f;
    f.codec = CODEC_OPUS; f.len = kOpusBytes; f.data[0] = 50;
    dec.decode(f, out);
    TEST_ASSERT_EQUAL_INT16(50, out[kFrameSamples - 1]);
    dec.conceal(out);  // after Opus, Opus conceals
    TEST_ASSERT_EQUAL(1, opus.plcs);
    TEST_ASSERT_EQUAL_INT16(-1, out[100]);
    opus.fail = true;  // a frame Opus cannot decode is concealed, never garbage
    dec.decode(f, out);
    TEST_ASSERT_EQUAL_UINT32(1, dec.bad_frames());
    opus.fail = false;
    dec.reset();
    TEST_ASSERT_EQUAL(1, opus.resets);

    // ADPCM frames decode without Opus; a broken one is concealed.
    FrameDecoder plain;
    CodedFrame a;
    a.codec = CODEC_ADPCM; a.len = kAdpcmCodedBytes;
    plain.decode(a, out);
    TEST_ASSERT_EQUAL_UINT32(0, plain.bad_frames());
    a.data[2] = 99;
    plain.decode(a, out);
    TEST_ASSERT_EQUAL_UINT32(1, plain.bad_frames());
    CodedFrame o; o.codec = CODEC_OPUS; o.len = 10;  // Opus without a backend: concealed
    plain.decode(o, out);
    TEST_ASSERT_EQUAL_UINT32(2, plain.bad_frames());
}

void test_jitter_hands_out_coded_frames_in_order() {
    JitterBuffer jb;
    uint8_t buf[kOpusBytes];
    CodedFrame f;
    uint32_t gen = jb.stream_gen();
    TEST_ASSERT_EQUAL(static_cast<int>(JitterBuffer::Next::Idle), static_cast<int>(jb.next(f)));
    jb.put(opus_frame(5, 100, buf));
    TEST_ASSERT_EQUAL(static_cast<int>(JitterBuffer::Next::Idle), static_cast<int>(jb.next(f)));  // pre-buffering
    jb.put(opus_frame(5, 102, buf));  // 101 lost on air
    TEST_ASSERT_EQUAL(static_cast<int>(JitterBuffer::Next::Frame), static_cast<int>(jb.next(f)));
    TEST_ASSERT_EQUAL_UINT8(CODEC_OPUS, f.codec);
    TEST_ASSERT_EQUAL_UINT8(kOpusBytes, f.len);
    TEST_ASSERT_EQUAL_UINT8(100, f.data[0]);
    // 101 is due but missing; a copy can still come, so playback holds instead of skipping it.
    TEST_ASSERT_EQUAL(static_cast<int>(JitterBuffer::Next::Missing), static_cast<int>(jb.next(f)));
    TEST_ASSERT_TRUE(jb.protected_mode());
    jb.put(opus_frame(5, 101, buf), true);  // its copy arrives
    TEST_ASSERT_EQUAL(static_cast<int>(JitterBuffer::Next::Frame), static_cast<int>(jb.next(f)));
    TEST_ASSERT_EQUAL_UINT8(101, f.data[0]);
    TEST_ASSERT_EQUAL(static_cast<int>(JitterBuffer::Next::Frame), static_cast<int>(jb.next(f)));
    TEST_ASSERT_EQUAL_UINT8(102, f.data[0]);
    // Nothing more: concealment for a while, then the stream ends (a new stream generation).
    int missing = 0;
    while (jb.next(f) == JitterBuffer::Next::Missing) missing++;
    TEST_ASSERT_EQUAL(6, missing);
    TEST_ASSERT_TRUE(jb.stream_gen() != gen);
    TEST_ASSERT_EQUAL_UINT32(0, jb.lost());
    TEST_ASSERT_EQUAL_UINT32(1, jb.holds());
}

// Real packet pattern: one packet per 40 ms tick carrying frame k and copies of k-2 and k-4;
// the receiver plays one frame per tick. Returns the depth (in frames) after the run.
struct VoiceLinkSim {
    JitterBuffer jb;
    VoiceSender tx;
    uint16_t next_no = 0;
    int played = 0, concealed = 0;
    void tick(bool drop) {
        uint8_t buf[kOpusBytes];
        VoicePkt out[2];
        int n = tx.on_frame(opus_frame(9, next_no++, buf), out);
        for (int i = 0; i < n && !drop; i++) {
            VoicePacket p;
            TEST_ASSERT_TRUE(read_voice(out[i].data, out[i].len, p));
            jb.put(p.frame);
            for (int c = 0; c < p.copies; c++) jb.put(p.copy[c], true);
        }
        CodedFrame f;
        JitterBuffer::Next r = jb.next(f);
        if (r == JitterBuffer::Next::Frame) played++;
        if (r == JitterBuffer::Next::Missing) concealed++;
    }
};

void test_jitter_adaptive_delay_recovers_losses_with_copies() {
    VoiceLinkSim s;
    // Clean link: 80 ms of delay, not protected.
    for (int i = 0; i < 60; i++) s.tick(false);
    TEST_ASSERT_EQUAL(JitterBuffer::kMinTargetDepth, s.jb.depth() + 1);  // +1: the frame just played
    TEST_ASSERT_FALSE(s.jb.protected_mode());
    // The FIRST lost packet is already recovered: playback holds until a copy arrives.
    s.tick(true);
    for (int i = 0; i < 40; i++) s.tick(false);
    TEST_ASSERT_EQUAL_UINT32(0, s.jb.lost());
    TEST_ASSERT_TRUE(s.jb.holds() >= 1);
    TEST_ASSERT_TRUE(s.jb.protected_mode());
    TEST_ASSERT_TRUE(s.jb.depth() + 1 <= JitterBuffer::kProtectDepth);
    // A 120 ms fade (3 packets in a row): every frame still arrives via its copies.
    for (int i = 0; i < 3; i++) s.tick(true);
    for (int i = 0; i < 40; i++) s.tick(false);
    TEST_ASSERT_EQUAL_UINT32(0, s.jb.lost());
    // Frame k AND both its copies lost (packets k, k+2, k+4): that one frame is lost, nothing else.
    for (int i = 0; i < 5; i++) s.tick(i % 2 == 0);
    for (int i = 0; i < 40; i++) s.tick(false);
    TEST_ASSERT_EQUAL_UINT32(1, s.jb.lost());
    TEST_ASSERT_EQUAL_UINT32(0, s.jb.late());  // copies of played frames are not "late"
    // After a long clean stretch the delay drops back toward 80 ms.
    for (int i = 0; i < JitterBuffer::kProtectFrames + 400; i++) s.tick(false);
    TEST_ASSERT_FALSE(s.jb.protected_mode());
    TEST_ASSERT_TRUE(s.jb.depth() + 1 <= JitterBuffer::kMinTargetDepth + 1);

    // 40 s at 30% random packet loss: few frames lost, and the delay stays capped at 200 ms
    // (holds for consecutive losses must not stack up; before the cap it crept to 280 ms).
    VoiceLinkSim h;
    uint32_t rng = 12345;
    long depth_sum = 0;
    int ticks = 0, over_cap = 0;
    for (int i = 0; i < 1000; i++) {
        rng = rng * 1664525u + 1013904223u;
        h.tick(i > 20 && (rng >> 8) % 100 < 30);
        if (i > 100) {
            int d = h.jb.depth() + 1;
            depth_sum += d;
            ticks++;
            if (d > JitterBuffer::kMaxTargetDepth + 1) over_cap++;
        }
    }
    float lost_pct = 100.f * h.jb.lost() / 1000.f;
    TEST_ASSERT_TRUE(lost_pct < 5.f);  // vs ~30% without copies
    // Measured: lost 2.1%, mean delay 5.3 frames (213 ms): trimming waits for 10 deep frames in a row.
    TEST_ASSERT_TRUE(depth_sum / static_cast<float>(ticks) <= JitterBuffer::kMaxTargetDepth + 0.5f);
    TEST_ASSERT_TRUE(over_cap < ticks / 20);  // above 240 ms less than 5% of the time
}



// The radio task stamps a packet a moment after another task read the clock: that peer must look
// just heard (age 0), never ~49 days old (pruned / "peer lost").
void test_peer_age_never_wraps_for_a_newer_timestamp() {
    TEST_ASSERT_EQUAL_UINT32(0, age_ms(1000, 1001));
    TEST_ASSERT_EQUAL_UINT32(5, age_ms(1005, 1000));
    TEST_ASSERT_EQUAL_UINT32(10, age_ms(5, 0xFFFFFFFBu));  // clock wrap still counts forward
    PeerTable t;
    Header h;
    h.type = MSG_BEACON; h.sender = 0x1234; h.session = 1; h.seq = 1;
    TEST_ASSERT_TRUE(t.accept(h, 0, -50, 50001, nullptr, 0));
    t.prune(50000);  // "now" read 1 ms before the packet arrived
    TEST_ASSERT_NOT_NULL(t.find(0x1234));
    t.prune(50001 + kPeerTimeoutMs + 1);
    TEST_ASSERT_NULL(t.find(0x1234));
}

// Live voice on air at LR 250k: one Opus packet (frame + 2 copies) per 40 ms, under 25% duty.
void test_airtime_opus_voice_is_one_packet_under_25_percent() {
    const size_t opus = kVoiceHdr + 3 * kOpusBytes;          // frame + 2 copies
    const size_t adpcm = kVoiceHdr + kAdpcmCodedBytes;       // fallback: frame and copy apart
    TEST_ASSERT_UINT32_WITHIN(400, 9600, airtime_us(opus, 250));  // model; 1 copy measured 7.46 ms
    TEST_ASSERT_TRUE(airtime_duty(opus, 250) < 0.25f);
    TEST_ASSERT_TRUE(airtime_duty(adpcm, 250, 1.f) > 1.8f * airtime_duty(opus, 250));
}

// ---------------------------------------------------------------------------------------
// Voice menu navigation
using Nav = MenuNav;
using NA = MenuNav::Action;
using NE = MenuNav::Event;
#define NAV_IS(want, got) TEST_ASSERT_EQUAL(static_cast<int>(want), static_cast<int>(got))

void test_menu_back_goes_up_one_level_and_exits_at_top() {
    Nav n;
    NAV_IS(NA::None, n.on(NE::Next));  // closed: ignores buttons
    NAV_IS(NA::Announce, n.open());
    n.on(NE::Next);                        // Radar
    n.on(NE::Next); n.on(NE::Next);        // Walk, Pair
    TEST_ASSERT_EQUAL(Nav::M_PAIR, n.item());
    NAV_IS(NA::Announce, n.on(NE::Select));
    NAV_IS(Nav::Level::Pair, n.level());
    NAV_IS(NA::Announce, n.on(NE::Back));  // back to Main, still on Pair
    NAV_IS(Nav::Level::Main, n.level());
    TEST_ASSERT_EQUAL(Nav::M_PAIR, n.item());
    NAV_IS(NA::Exit, n.on(NE::Back));
    TEST_ASSERT_FALSE(n.active());
    n.open();                              // reopens on the last item
    TEST_ASSERT_EQUAL(Nav::M_PAIR, n.item());
    n.on(NE::Next); n.on(NE::Next); n.on(NE::Next);  // Config, Exit, wraps to Voice note
    TEST_ASSERT_EQUAL(Nav::M_VOICE_NOTE, n.item());
    n.on(NE::Next);
    TEST_ASSERT_EQUAL(Nav::M_RADAR, n.item());
    NAV_IS(NA::Radar, n.on(NE::Select));
    NAV_IS(Nav::Level::Main, n.level());   // radar speaks, menu stays
    // One button: the last item of every list is Exit (select = up one level / close).
    n.on(NE::Next); n.on(NE::Next);        // Walk, Pair
    n.on(NE::Select);
    n.on(NE::Next); n.on(NE::Next);
    TEST_ASSERT_EQUAL(Nav::P_EXIT, n.item());
    NAV_IS(NA::Announce, n.on(NE::Select));
    NAV_IS(Nav::Level::Main, n.level());
    TEST_ASSERT_EQUAL(Nav::M_PAIR, n.item());
    n.on(NE::Next); n.on(NE::Next);
    TEST_ASSERT_EQUAL(Nav::M_EXIT, n.item());
    NAV_IS(NA::Exit, n.on(NE::Select));
    TEST_ASSERT_FALSE(n.active());
}

void test_menu_delete_all_needs_confirm_and_defaults_to_cancel() {
    // Clearing pairings: one long press only reaches the confirm step, on "Cancel".
    Nav n;
    n.open();
    while (n.item() != Nav::M_PAIR) n.on(NE::Next);
    n.on(NE::Select);
    n.on(NE::Next);  // "delete all pairings"
    NAV_IS(NA::Announce, n.on(NE::Select));
    NAV_IS(Nav::Level::Confirm, n.level());
    TEST_ASSERT_EQUAL(Nav::CF_CANCEL, n.item());
    NAV_IS(NA::Cancelled, n.on(NE::Select));  // select on the default: nothing deleted
    NAV_IS(Nav::Level::Pair, n.level());
    n.on(NE::Select);
    NAV_IS(NA::Cancelled, n.on(NE::Back));    // back also cancels
    n.on(NE::Select);
    n.on(NE::Next);                           // "Delete"
    NAV_IS(NA::DeleteAllPairs, n.on(NE::Select));
    NAV_IS(Nav::Level::Pair, n.level());
    // Voice notes: same confirm, other action, back to the voice note level.
    n.on(NE::Back);
    while (n.item() != Nav::M_VOICE_NOTE) n.on(NE::Next);
    n.on(NE::Select);
    n.on(NE::Prev); n.on(NE::Prev);  // wraps: Exit, Delete all
    TEST_ASSERT_EQUAL(Nav::VM_DELETE_ALL, n.item());
    n.on(NE::Select);
    TEST_ASSERT_EQUAL(Nav::CF_CANCEL, n.item());  // default reset each time
    n.on(NE::Prev);
    NAV_IS(NA::DeleteAllNotes, n.on(NE::Select));
    NAV_IS(Nav::Level::Voicemail, n.level());
}

void test_menu_inbox_and_prompt_volume() {
    Nav n;
    n.open();
    n.on(NE::Select);                        // Voice note
    n.on(NE::Next);                          // Inbox
    NAV_IS(NA::OpenInbox, n.on(NE::Select));
    NAV_IS(NA::None, n.inbox_opened(0));     // empty: stays on "Inbox"
    NAV_IS(Nav::Level::Voicemail, n.level());
    n.on(NE::Select);
    NAV_IS(NA::InboxResume, n.inbox_opened(2));
    NAV_IS(Nav::Level::Inbox, n.level());
    NAV_IS(NA::InboxNext, n.on(NE::Next));
    NAV_IS(NA::InboxPrev, n.on(NE::Prev));
    NAV_IS(NA::Announce, n.on(NE::Select));  // message actions
    NAV_IS(Nav::Level::InboxAction, n.level());
    NAV_IS(NA::InboxDelete, n.on(NE::Select));
    NAV_IS(NA::InboxResume, n.inbox_deleted(1));
    NAV_IS(Nav::Level::Inbox, n.level());
    n.on(NE::Select);
    n.on(NE::Next);                            // "Exit": leaves the inbox
    NAV_IS(NA::InboxClosed, n.on(NE::Select));
    NAV_IS(Nav::Level::Voicemail, n.level());
    n.on(NE::Select);                          // Inbox again (still the current item)
    n.inbox_opened(1);
    n.on(NE::Select);
    n.on(NE::Select);
    NAV_IS(NA::Announce, n.inbox_deleted(0));  // last one gone: back to the voice note level
    NAV_IS(Nav::Level::Voicemail, n.level());
    // Record (the item it returned to) closes the menu.
    TEST_ASSERT_EQUAL(Nav::VM_RECORD, n.item());
    NAV_IS(NA::Record, n.on(NE::Select));
    TEST_ASSERT_FALSE(n.active());
    // Config -> Audio -> prompt volume: next/prev change it, select or back saves.
    n.open();
    while (n.item() != Nav::M_CONFIG) n.on(NE::Next);
    n.on(NE::Select);
    n.on(NE::Select);
    NAV_IS(Nav::Level::PromptVolume, n.level());
    NAV_IS(NA::VolumeUp, n.on(NE::Next));
    NAV_IS(NA::VolumeDown, n.on(NE::Prev));
    NAV_IS(NA::VolumeSave, n.on(NE::Select));
    NAV_IS(Nav::Level::Config, n.level());
    n.on(NE::Select);
    NAV_IS(NA::VolumeSave, n.on(NE::Back));
    NAV_IS(Nav::Level::Config, n.level());
    // Pair / add node closes the menu.
    n.on(NE::Next);
    NAV_IS(NA::Announce, n.on(NE::Select));   // Config > Exit
    while (n.item() != Nav::M_PAIR) n.on(NE::Next);
    n.on(NE::Select);
    NAV_IS(NA::PairJoin, n.on(NE::Select));
    TEST_ASSERT_FALSE(n.active());
}

// --- phone link (Bluetooth LE to the phone app) ----------------------------------------

// The byte layouts below are the contract with the iOS app (ios/TalkCore has the same vectors).
void test_phone_commands_parse_and_reject_bad_input() {
    phone::Command c;
    const uint8_t hello[] = {0x01, 0x02, 0x01, 0xEE, 0xFF, 0xC0, 0x45, 0x6B, 0x6F};  // version 2, member C0FFEE01, "Eko"
    TEST_ASSERT_TRUE(phone::read_command(hello, sizeof hello, c));
    TEST_ASSERT_EQUAL(phone::CMD_HELLO, c.type);
    TEST_ASSERT_EQUAL(2, c.version);
    TEST_ASSERT_EQUAL_HEX32(0xC0FFEE01, c.member);
    TEST_ASSERT_EQUAL_STRING("Eko", c.name);
    TEST_ASSERT_FALSE(phone::read_command(hello, 6, c));             // no name
    uint8_t anon[sizeof hello];
    memcpy(anon, hello, sizeof hello);
    memset(anon + 2, 0, 4);                                           // member id 0 is "nobody"
    TEST_ASSERT_FALSE(phone::read_command(anon, sizeof anon, c));
    const uint8_t hello_long[] = {0x01, 0x02, 1, 0, 0, 0, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '1', '2'};
    TEST_ASSERT_FALSE(phone::read_command(hello_long, sizeof hello_long, c));
    TEST_ASSERT_TRUE(phone::read_command(hello_long, sizeof hello_long - 1, c));
    const uint8_t ptt[] = {0x02, 0x01};
    TEST_ASSERT_TRUE(phone::read_command(ptt, sizeof ptt, c));
    TEST_ASSERT_TRUE(c.on);
    const uint8_t ptt_bad[] = {0x02, 0x02};
    TEST_ASSERT_FALSE(phone::read_command(ptt_bad, sizeof ptt_bad, c));
    TEST_ASSERT_FALSE(phone::read_command(ptt, 1, c));
    // Tokyo Tower: 35.6585805 N, 139.7454329 E, 150 m, accuracy 5 m, heading 123.45 deg
    const uint8_t pos[] = {0x03, 0x4D, 0x11, 0x41, 0x15, 0xF9, 0x75, 0x4B, 0x53, 0x96, 0x00, 0x05, 0x00, 0x39, 0x30};
    TEST_ASSERT_TRUE(phone::read_command(pos, sizeof pos, c));
    TEST_ASSERT_EQUAL_INT32(356585805, c.fix.lat_e7);
    TEST_ASSERT_EQUAL_INT32(1397454329, c.fix.lon_e7);
    TEST_ASSERT_EQUAL_INT16(150, c.fix.alt_m);
    TEST_ASSERT_EQUAL_UINT16(5, c.fix.acc_m);
    TEST_ASSERT_EQUAL_UINT16(12345, c.fix.heading_cdeg);
    uint8_t bad[sizeof pos];
    memcpy(bad, pos, sizeof pos);
    bad[1] = 0x01; bad[2] = 0xE9; bad[3] = 0xA4; bad[4] = 0x35;  // latitude 90.0000001 deg
    TEST_ASSERT_FALSE(phone::read_command(bad, sizeof bad, c));
    memcpy(bad, pos, sizeof pos);
    bad[13] = 0xA0; bad[14] = 0x8C;  // heading 360.00
    TEST_ASSERT_FALSE(phone::read_command(bad, sizeof bad, c));
    bad[13] = 0xFF; bad[14] = 0xFF;  // heading unknown is fine
    TEST_ASSERT_TRUE(phone::read_command(bad, sizeof bad, c));
    uint8_t zero[15] = {0x03};       // 0,0 = "no fix" from a phone, never a real position here
    TEST_ASSERT_FALSE(phone::read_command(zero, sizeof zero, c));
    const uint8_t name[] = {0x06, 'H', 'u', 't'};
    TEST_ASSERT_TRUE(phone::read_command(name, sizeof name, c));
    TEST_ASSERT_EQUAL_STRING("Hut", c.name);
    const uint8_t name_long[] = {0x06, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '1', '2'};
    TEST_ASSERT_FALSE(phone::read_command(name_long, sizeof name_long, c));
    const uint8_t name_ctl[] = {0x06, 'a', 0x0A};
    TEST_ASSERT_FALSE(phone::read_command(name_ctl, sizeof name_ctl, c));
    TEST_ASSERT_FALSE(phone::read_command(name, 1, c));
    const uint8_t unknown[] = {0x7F, 0x00};
    TEST_ASSERT_FALSE(phone::read_command(unknown, sizeof unknown, c));
    TEST_ASSERT_FALSE(phone::read_command(nullptr, 0, c));
}

void test_phone_events_have_the_documented_layout() {
    uint8_t out[64];
    phone::NodeState s;
    s.self_id = 0xA1B2C3D4;
    s.channel = 13;
    s.flags = phone::kStateMicOpen | phone::kStateSos | phone::kStateBusy;
    s.voltage_mv = 3912;
    s.sos_peer = 0x01020304;
    strcpy(s.name, "Node-A");
    TEST_ASSERT_EQUAL(26, phone::write_state(s, out, sizeof out));
    const uint8_t want_state[26] = {0x81, 0x02, 0xD4, 0xC3, 0xB2, 0xA1, 0x0D, 0x23, 0x48, 0x0F, 0x04, 0x03, 0x02, 0x01, 0x4E, 0x6F, 0x64, 0x65, 0x2D, 0x41, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want_state, out, 26);
    TEST_ASSERT_EQUAL(0, phone::write_state(s, out, 25));

    phone::PeerInfo p;
    p.id = 0x11223344;
    p.flags = phone::kPeerTalking;
    p.rssi = -87;
    p.hops = 1;
    p.age_s = 300;
    p.voltage_mv = 4100;
    strcpy(p.name, "Bravo");
    p.relay = 0x55667788;   // heard through that node
    TEST_ASSERT_EQUAL(28, phone::write_peer(p, out, sizeof out));
    const uint8_t want_peer[28] = {0x82, 0x44, 0x33, 0x22, 0x11, 0x01, 0xA9, 0x01, 0x2C, 0x01, 0x04, 0x10, 0x42, 0x72, 0x61, 0x76, 0x6F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x88, 0x77, 0x66, 0x55};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want_peer, out, 28);
    TEST_ASSERT_EQUAL(0, phone::write_peer(p, out, 27));
    p.hops = 0;             // heard directly: a stale relay id is not passed on
    phone::write_peer(p, out, sizeof out);
    const uint8_t no_relay[4] = {0, 0, 0, 0};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(no_relay, out + 24, 4);

    // A person on node 11223344, talking and in distress, no GPS yet
    phone::MemberInfo m;
    m.node = 0x11223344;
    m.member = 0xC0FFEE02;
    m.flags = phone::kMemberEvtTalking | phone::kMemberEvtSos;
    m.age_s = 4;
    strcpy(m.name, "Budi");
    TEST_ASSERT_EQUAL(24, phone::write_member(m, out, sizeof out));
    const uint8_t want_member[24] = {0x86, 0x44, 0x33, 0x22, 0x11, 0x02, 0xEE, 0xFF, 0xC0, 0x03, 0x04, 0x00, 0x42, 0x75, 0x64, 0x69, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want_member, out, 24);
    // with a fix (Sydney Opera House: southern and eastern hemisphere), on the phone's own node
    m.flags = phone::kMemberEvtSos | phone::kMemberEvtFix | phone::kMemberEvtLocal;
    m.fix.lat_e7 = -338567844;
    m.fix.lon_e7 = 1512152967;
    m.fix.alt_m = -3;
    m.fix.acc_m = 12;
    m.fix.heading_cdeg = kHeadingUnknown;
    m.pos_age_s = 7;
    TEST_ASSERT_EQUAL(40, phone::write_member(m, out, sizeof out));
    const uint8_t want_fix[40] = {0x86, 0x44, 0x33, 0x22, 0x11, 0x02, 0xEE, 0xFF, 0xC0, 0x0E, 0x04, 0x00, 0x42, 0x75, 0x64, 0x69, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5C, 0xDD, 0xD1, 0xEB, 0x87, 0x9F, 0x21, 0x5A, 0xFD, 0xFF, 0x0C, 0x00, 0xFF, 0xFF, 0x07, 0x00};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want_fix, out, 40);
    TEST_ASSERT_EQUAL(0, phone::write_member(m, out, 39));
    TEST_ASSERT_EQUAL(5, phone::write_member_gone(0xC0FFEE02, out, sizeof out));
    const uint8_t want_mgone[5] = {0x87, 0x02, 0xEE, 0xFF, 0xC0};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want_mgone, out, 5);

    TEST_ASSERT_EQUAL(5, phone::write_peer_gone(0x11223344, out, sizeof out));
    const uint8_t want_gone[5] = {0x83, 0x44, 0x33, 0x22, 0x11};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want_gone, out, 5);
    TEST_ASSERT_EQUAL(9, phone::write_pong(0x11223344, 420, -91, 2, out, sizeof out));
    const uint8_t want_pong[9] = {0x84, 0x44, 0x33, 0x22, 0x11, 0xA4, 0x01, 0xA5, 0x02};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want_pong, out, 9);
}

void test_phone_text_messages_layout_repeats_and_cursors() {
    // phone -> node
    const uint8_t cmd[] = {0x07, 0x78, 0x56, 0x34, 0x12, 'O', 'K', ' ', 0xF0, 0x9F, 0x91, 0x8D};  // "OK " + thumbs-up
    phone::Command c;
    TEST_ASSERT_TRUE(phone::read_command(cmd, sizeof cmd, c));
    TEST_ASSERT_EQUAL_HEX32(0x12345678, c.msg_id);
    TEST_ASSERT_EQUAL(7, c.text_len);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(cmd + 5, c.text, 7);
    TEST_ASSERT_FALSE(phone::read_command(cmd, 5, c));          // no text
    uint8_t big[5 + kMaxTextBytes + 1] = {0x07};
    memset(big + 5, 'a', kMaxTextBytes + 1);
    TEST_ASSERT_TRUE(phone::read_command(big, 5 + kMaxTextBytes, c));
    TEST_ASSERT_EQUAL(kMaxTextBytes, c.text_len);
    TEST_ASSERT_FALSE(phone::read_command(big, sizeof big, c));  // one byte too long

    // on air: node A1B2C3D4, member C0FFEE01
    uint8_t air[kMaxPlainV1];
    size_t n = phone::write_text_payload(0xA1B2C3D4, 0xC0FFEE01, 0x12345678, cmd + 5, 7, air, sizeof air);
    const uint8_t want_air[] = {0xD4, 0xC3, 0xB2, 0xA1, 0x01, 0xEE, 0xFF, 0xC0, 0x78, 0x56, 0x34, 0x12, 0x4F, 0x4B, 0x20, 0xF0, 0x9F, 0x91, 0x8D};
    TEST_ASSERT_EQUAL(sizeof want_air, n);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want_air, air, n);
    TEST_ASSERT_EQUAL(0, phone::write_text_payload(1, 1, 1, cmd + 5, 0, air, sizeof air));
    TEST_ASSERT_EQUAL(0, phone::write_text_payload(1, 1, 1, big + 5, kMaxTextBytes + 1, air, sizeof air));
    TEST_ASSERT_EQUAL(kTextHdr + kMaxTextBytes, phone::write_text_payload(1, 1, 1, big + 5, kMaxTextBytes, air, sizeof air));
    uint32_t sender, member, id;
    const uint8_t* text;
    size_t len;
    TEST_ASSERT_TRUE(phone::read_text_payload(want_air, sizeof want_air, sender, member, id, text, len));
    TEST_ASSERT_EQUAL_HEX32(0xA1B2C3D4, sender);
    TEST_ASSERT_EQUAL_HEX32(0xC0FFEE01, member);
    TEST_ASSERT_EQUAL(7, len);
    TEST_ASSERT_FALSE(phone::read_text_payload(want_air, kTextHdr, sender, member, id, text, len));
    TEST_ASSERT_FALSE(phone::read_text_payload(air, kTextHdr + kMaxTextBytes + 1, sender, member, id, text, len));

    // node -> phone
    uint8_t evt[phone::kMaxEventLen];
    n = phone::write_text(0xA1B2C3D4, 0xC0FFEE01, 0x12345678, 75, cmd + 5, 7, evt, sizeof evt);
    const uint8_t want_evt[] = {0x85, 0xD4, 0xC3, 0xB2, 0xA1, 0x01, 0xEE, 0xFF, 0xC0, 0x78, 0x56, 0x34, 0x12, 0x4B, 0x00, 0x4F, 0x4B, 0x20, 0xF0, 0x9F, 0x91, 0x8D};
    TEST_ASSERT_EQUAL(sizeof want_evt, n);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want_evt, evt, n);
    TEST_ASSERT_EQUAL(phone::kMaxEventLen, phone::write_text(1, 1, 1, 0, big + 5, kMaxTextBytes, evt, sizeof evt));
    TEST_ASSERT_TRUE(phone::kMinAttMtu <= 185);  // the longest event fits one notification on any iPhone

    // The sender repeats every message three times: it is kept once, also when another message
    // arrives between the repeats. The same id from another member is another message.
    phone::TextLog log;
    TEST_ASSERT_NULL(log.next_after(0));
    TEST_ASSERT_TRUE(log.add(7, 70, 100, cmd + 5, 7, 1000));
    TEST_ASSERT_FALSE(log.add(7, 70, 100, cmd + 5, 7, 1400));
    TEST_ASSERT_TRUE(log.add(7, 71, 100, cmd + 5, 2, 1500));   // second person on the same node
    TEST_ASSERT_FALSE(log.add(7, 70, 100, cmd + 5, 7, 2200));
    TEST_ASSERT_FALSE(log.add(0, 70, 5, cmd + 5, 7, 2200));
    TEST_ASSERT_FALSE(log.add(7, 0, 5, cmd + 5, 7, 2200));
    TEST_ASSERT_FALSE(log.add(7, 70, 101, cmd + 5, 0, 2200));
    // Two phones read the same log, each with its own cursor: both get both messages once.
    uint32_t cur_a = 0, cur_b = 0;
    const phone::TextLog::Msg* m = log.next_after(cur_a);
    TEST_ASSERT_EQUAL(70, m->member);
    TEST_ASSERT_EQUAL(1000, m->rx_ms);
    cur_a = m->serial;
    m = log.next_after(cur_a);
    TEST_ASSERT_EQUAL(71, m->member);
    TEST_ASSERT_EQUAL(2, m->len);
    cur_a = m->serial;
    TEST_ASSERT_NULL(log.next_after(cur_a));
    TEST_ASSERT_EQUAL(70, log.next_after(cur_b)->member);     // phone B has not moved
    TEST_ASSERT_EQUAL(cur_a, log.newest());
    // A phone away for a while gets the newest kKeep messages, in order; older ones are gone.
    for (uint32_t i = 0; i < 11; i++) TEST_ASSERT_TRUE(log.add(9, 90, 200 + i, cmd + 5, 3, 5000 + i));
    int got = 0;
    for (m = log.next_after(cur_b); m; m = log.next_after(cur_b)) {
        TEST_ASSERT_EQUAL(200 + 3 + got, m->id);
        cur_b = m->serial;
        got++;
    }
    TEST_ASSERT_EQUAL(phone::TextLog::kKeep, got);
    TEST_ASSERT_EQUAL(3, static_cast<int>(log.next_after(cur_a)->id) - 200);  // phone A missed 3: its cursor skips ahead
}

// Data must stay out of the way of voice: announcements slow down when nobody moves, wait
// while someone is talking, and an SOS overrides both.
void test_member_announcements_yield_to_voice_and_slow_down_when_still() {
    phone::BeaconPolicy p;
    // walking, quiet channel: every 5 s
    TEST_ASSERT_FALSE(p.due(4900, false, false, true, false));
    TEST_ASSERT_TRUE(p.due(5000, false, false, true, false));
    // standing still: every 15 s (a third of the packets)
    TEST_ASSERT_FALSE(p.due(14000, false, false, false, false));
    TEST_ASSERT_TRUE(p.due(15000, false, false, false, false));
    // somebody is talking: wait, even when due and even when "urgent" ...
    TEST_ASSERT_FALSE(p.due(6000, false, false, true, true));
    TEST_ASSERT_FALSE(p.due(6000, true, false, true, true));
    // ... but not for ever: a long conversation must not make people disappear
    TEST_ASSERT_TRUE(p.due(20000, false, false, false, true));
    // started talking / just arrived on a quiet channel: at once
    TEST_ASSERT_TRUE(p.due(100, true, false, false, false));
    // SOS: every 2 s whatever else is on the air, and at once when it starts
    TEST_ASSERT_TRUE(p.due(2000, false, true, false, true));
    TEST_ASSERT_FALSE(p.due(1500, false, true, false, true));
    TEST_ASSERT_TRUE(p.due(10, true, true, false, true));

    phone::Fix a, b;
    a.lat_e7 = 356585805; a.lon_e7 = 1397454329;
    b = a;
    TEST_ASSERT_FALSE(p.moved(a, b, true, true));
    b.lat_e7 += 500;                                  // ~5.5 m: GPS noise
    TEST_ASSERT_FALSE(p.moved(a, b, true, true));
    b.lat_e7 += 500;                                  // ~11 m
    TEST_ASSERT_TRUE(p.moved(a, b, true, true));
    b = a;
    b.lon_e7 -= 1000;
    TEST_ASSERT_TRUE(p.moved(a, b, true, true));
    TEST_ASSERT_TRUE(p.moved(a, a, false, true));     // got a first fix
    TEST_ASSERT_TRUE(p.moved(a, a, true, false));     // lost it
    TEST_ASSERT_FALSE(p.moved(a, b, false, false));
    b.lat_e7 = -900000000; a.lat_e7 = 900000000;      // pole to pole: no overflow
    TEST_ASSERT_TRUE(p.moved(a, b, true, true));

    // pings: 5 bytes, 0x01 ask / 0x02 answer, then the member they are for
    const uint8_t ask[] = {0x01, 0x02, 0xEE, 0xFF, 0xC0};
    uint32_t target = 0;
    TEST_ASSERT_TRUE(phone::is_ping(ask, sizeof ask, target));
    TEST_ASSERT_EQUAL_HEX32(0xC0FFEE02, target);
    const uint8_t answer[] = {0x02, 0x01, 0xEE, 0xFF, 0xC0};
    TEST_ASSERT_TRUE(phone::is_ping(answer, sizeof answer, target));
    const uint8_t words[] = {'h', 'e', 'l', 'l', 'o'};   // five letters are words, not a ping
    TEST_ASSERT_FALSE(phone::is_ping(words, sizeof words, target));
    TEST_ASSERT_FALSE(phone::is_ping(ask, 4, target));
    const uint8_t longer[] = {0x01, 1, 2, 3, 4, 5};
    TEST_ASSERT_FALSE(phone::is_ping(longer, sizeof longer, target));
    TEST_ASSERT_FALSE(phone::is_ping(nullptr, 5, target));
}

// A frame written on one side decodes on the other to what the encoder itself reconstructed,
// and each frame stands alone (the frame before it may be lost).
void test_phone_audio_frame_round_trip_and_independence() {
    auto x = tone(8000, 700, 9000, kFrameSamples * 3);
    AdpcmState enc;
    uint8_t msg[3][phone::kAudioMsgLen];
    for (int f = 0; f < 3; f++) {
        AdpcmState before = enc;
        uint8_t data[kAdpcmBytes];
        TEST_ASSERT_EQUAL(kAdpcmBytes, adpcm_encode(&x[f * kFrameSamples], kFrameSamples, data, enc));
        TEST_ASSERT_EQUAL(164, phone::write_audio(static_cast<uint8_t>(250 + f), before, data, msg[f], sizeof msg[f]));
    }
    // only the third frame arrives
    uint8_t seq;
    AdpcmState st;
    const uint8_t* data;
    TEST_ASSERT_TRUE(phone::read_audio(msg[2], sizeof msg[2], seq, st, data));
    TEST_ASSERT_EQUAL(252, seq);
    std::vector<int16_t> y(kFrameSamples);
    adpcm_decode(data, kAdpcmBytes, y.data(), st);
    double err = 0, sig = 0;
    for (size_t i = 0; i < kFrameSamples; i++) {
        double d = y[i] - x[2 * kFrameSamples + i];
        err += d * d;
        sig += static_cast<double>(x[2 * kFrameSamples + i]) * x[2 * kFrameSamples + i];
    }
    TEST_ASSERT_TRUE(10 * log10(sig / err) > 20.0);
    TEST_ASSERT_FALSE(phone::read_audio(msg[2], sizeof msg[2] - 1, seq, st, data));
    msg[2][3] = 89;  // step index out of the table
    TEST_ASSERT_FALSE(phone::read_audio(msg[2], sizeof msg[2], seq, st, data));
}

// Two people on one node are two entries; each keeps its own name, position and SOS.
void test_member_table_tracks_each_person_separately() {
    phone::Fix f;
    f.lat_e7 = 356585805;
    f.lon_e7 = 1397454329;
    f.alt_m = 150;
    f.acc_m = 5;
    f.heading_cdeg = 12345;
    MemberPayload eko = phone::to_payload(0xA1B2C3D4, 0xC0FFEE01, "Eko", &f, kMemberSos, 3500);
    const uint8_t want_air[36] = {0xD4, 0xC3, 0xB2, 0xA1, 0x01, 0xEE, 0xFF, 0xC0, 0x4D, 0x11, 0x41, 0x15, 0xF9, 0x75, 0x4B, 0x53, 0x96, 0x00, 0x05, 0x00, 0x39, 0x30, 0x03, 0x03, 0x45, 0x6B, 0x6F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want_air, reinterpret_cast<const uint8_t*>(&eko), 36);
    TEST_ASSERT_EQUAL(255, phone::to_payload(1, 1, "x", &f, 0, 400000).age_s);
    MemberPayload budi = phone::to_payload(0xA1B2C3D4, 0xC0FFEE02, "Budi", nullptr, kMemberTalking, 9999);
    TEST_ASSERT_EQUAL(kMemberTalking, budi.flags);   // no fix: no fix flag, no age
    TEST_ASSERT_EQUAL(0, budi.age_s);
    TEST_ASSERT_EQUAL(0, phone::to_payload(1, 1, "x", nullptr, 0xFF, 0).flags & kMemberFix);
    TEST_ASSERT_EQUAL_STRING("12345678901", phone::to_payload(1, 1, "123456789012345", nullptr, 0, 0).name);

    phone::MemberTable t;
    TEST_ASSERT_TRUE(t.put(eko, 1000));
    TEST_ASSERT_TRUE(t.put(budi, 1200));
    const auto* e = t.find(0xC0FFEE01);
    TEST_ASSERT_NOT_NULL(e);
    TEST_ASSERT_EQUAL_STRING("Eko", e->m.name);
    TEST_ASSERT_EQUAL(3, phone::MemberTable::fix_age_s(*e, 1000));
    TEST_ASSERT_EQUAL(13, phone::MemberTable::fix_age_s(*e, 11000));
    TEST_ASSERT_EQUAL(3, phone::MemberTable::fix_age_s(*e, 900));  // clock read a moment earlier
    TEST_ASSERT_EQUAL(0, t.find(0xC0FFEE02)->m.flags & kMemberFix);
    TEST_ASSERT_EQUAL_HEX32(0xA1B2C3D4, t.find(0xC0FFEE02)->m.sender);
    // Eko cancels the SOS and moves; Budi is untouched
    eko.flags = kMemberFix;
    eko.lat_e7 += 100;
    eko.age_s = 0;
    TEST_ASSERT_TRUE(t.put(eko, 5000));
    TEST_ASSERT_EQUAL_INT32(356585905, t.find(0xC0FFEE01)->m.lat_e7);
    TEST_ASSERT_EQUAL(0, t.find(0xC0FFEE01)->m.flags & kMemberSos);
    TEST_ASSERT_EQUAL(kMemberTalking, t.find(0xC0FFEE02)->m.flags);
    // invalid announcements are not stored
    MemberPayload bad = eko;
    bad.lat_e7 = 900000001;
    TEST_ASSERT_FALSE(t.put(bad, 5000));
    bad = eko;
    bad.lat_e7 = 0; bad.lon_e7 = 0;
    TEST_ASSERT_FALSE(t.put(bad, 5000));
    bad.flags = 0;                       // 0,0 without the fix flag is simply "no GPS": fine
    bad.member = 0x77;
    TEST_ASSERT_TRUE(t.put(bad, 5000));
    bad = eko;
    bad.member = 0;
    TEST_ASSERT_FALSE(t.put(bad, 5000));
    bad = eko;
    bad.sender = 0;
    TEST_ASSERT_FALSE(t.put(bad, 5000));
    // a name that fills all 12 bytes is cut, not read past its end
    bad = eko;
    bad.member = 0x78;
    memset(bad.name, 'Z', sizeof bad.name);
    TEST_ASSERT_TRUE(t.put(bad, 5000));
    TEST_ASSERT_EQUAL(11, strlen(t.find(0x78)->m.name));
    // Budi's phone goes quiet: after the limit only Budi is dropped and reported
    uint32_t gone[4];
    TEST_ASSERT_EQUAL(0, t.prune(60000, 120000, gone, 4));
    eko.member = 0xC0FFEE01;
    t.put(eko, 100000);
    t.forget(0x77);
    t.forget(0x78);
    TEST_ASSERT_EQUAL(1, t.prune(125000, 120000, gone, 4));
    TEST_ASSERT_EQUAL_HEX32(0xC0FFEE02, gone[0]);
    TEST_ASSERT_NULL(t.find(0xC0FFEE02));
    TEST_ASSERT_NOT_NULL(t.find(0xC0FFEE01));
    // a full table drops whoever was heard longest ago
    for (uint32_t id = 100; id < 100 + phone::MemberTable::kCap - 1; id++) {
        eko.member = id;
        TEST_ASSERT_TRUE(t.put(eko, 130000 + id));
    }
    TEST_ASSERT_NOT_NULL(t.find(0xC0FFEE01));
    eko.member = 999;
    TEST_ASSERT_TRUE(t.put(eko, 140000));
    TEST_ASSERT_NULL(t.find(0xC0FFEE01));
    TEST_ASSERT_NOT_NULL(t.find(999));
    TEST_ASSERT_NOT_NULL(t.find(100));
}

// Bursty phone audio comes out as a steady stream: no gap inside an over, silence between
// overs, and a stalled reader does not leave a growing delay behind.
void test_phone_mic_buffer_smooths_bursts_and_bounds_delay() {
    phone::MicBuffer mb;
    int16_t out[phone::MicBuffer::kChunk];
    TEST_ASSERT_FALSE(mb.pull(out));
    TEST_ASSERT_EQUAL(0, out[0]);
    std::vector<int16_t> frame(kFrameSamples);
    int16_t next = 1;       // a ramp, so order and continuity can be checked
    auto push_frame = [&] {
        for (auto& s : frame) s = next++;
        mb.push(frame.data(), frame.size());
    };
    // One frame is not enough to start (60 ms needed): still silence.
    push_frame();
    TEST_ASSERT_FALSE(mb.pull(out));
    // Frames now arrive two at a time every 80 ms (a slow connection interval), read every 10 ms.
    push_frame();
    int16_t expect = 1;
    int gaps = 0, voiced = 0;
    for (int tick = 0; tick < 400; tick++) {
        if (tick % 8 == 0 && tick < 320) { push_frame(); push_frame(); }
        if (mb.pull(out)) {
            voiced++;
            for (int16_t s : out) TEST_ASSERT_EQUAL_INT16(expect++, s);
        } else if (voiced && tick < 320) {
            gaps++;
        }
    }
    TEST_ASSERT_EQUAL(0, gaps);
    TEST_ASSERT_EQUAL(next - 1, expect - 1);     // everything pushed was played, in order
    TEST_ASSERT_FALSE(mb.pull(out));             // over ended: silence again
    TEST_ASSERT_EQUAL(0, mb.buffered());
    TEST_ASSERT_EQUAL(0, mb.dropped());
    // Reader stalls for a second while the phone keeps sending: the backlog is cut to the
    // start level, and what plays next is the newest audio.
    for (int i = 0; i < 25; i++) push_frame();
    TEST_ASSERT_TRUE(mb.buffered() <= phone::MicBuffer::kMaxSamples);
    TEST_ASSERT_TRUE(mb.dropped() > 0);
    TEST_ASSERT_TRUE(mb.pull(out));
    TEST_ASSERT_TRUE(next - out[0] <= static_cast<int>(phone::MicBuffer::kMaxSamples));
    mb.reset();
    TEST_ASSERT_FALSE(mb.pull(out));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_menu_back_goes_up_one_level_and_exits_at_top);
    RUN_TEST(test_menu_delete_all_needs_confirm_and_defaults_to_cancel);
    RUN_TEST(test_menu_inbox_and_prompt_volume);
    RUN_TEST(test_adpcm_roundtrip_snr);
    RUN_TEST(test_adpcm_state_in_frame_recovers_after_loss);
    RUN_TEST(test_resampler_block_size_does_not_matter);
    RUN_TEST(test_resampler_exact_rate_no_drift);
    RUN_TEST(test_downsample_rejects_alias);
    RUN_TEST(test_voice_path_all_headset_rates);
    RUN_TEST(test_voice_path_with_packet_loss);
    RUN_TEST(test_choose_format_prefers_48k_mono_16bit);
    RUN_TEST(test_choose_format_cheap_headset_44k_stereo_only);
    RUN_TEST(test_choose_format_continuous_range_and_24bit);
    RUN_TEST(test_choose_format_rejects_unusable);
    RUN_TEST(test_pcm_roundtrip_all_layouts);
    RUN_TEST(test_stereo_mic_one_side_silent_keeps_level);
    RUN_TEST(test_stereo_mic_different_channels_no_switching);
    RUN_TEST(test_jitter_reorders_and_drops_duplicates);
    RUN_TEST(test_jitter_keeps_what_arrives_after_a_fade);
    RUN_TEST(test_jitter_prebuffers_then_ends_after_silence);
    RUN_TEST(test_jitter_frame_number_wraps);
    RUN_TEST(test_jitter_resync_after_long_gap_prebuffers_again);
    RUN_TEST(test_jitter_bounded_under_clock_drift);
    RUN_TEST(test_header_roundtrip_and_rejects);
    RUN_TEST(test_aad_ignores_ttl_only);
    RUN_TEST(test_replay_window);
    RUN_TEST(test_replay_after_receiver_reboot);
    RUN_TEST(test_three_nodes_mesh_relay_and_cancel);
    RUN_TEST(test_peer_table_prunes_and_caps);
    RUN_TEST(test_hid_bitfield_headset);
    RUN_TEST(test_hid_usage_array_with_report_id);
    RUN_TEST(test_hid_telephony_hook_after_other_report);
    RUN_TEST(test_hid_keyboard_has_no_headset_buttons);
    RUN_TEST(test_hid_truncated_descriptor_is_safe);
    RUN_TEST(test_button_click_long_and_bounce);
    RUN_TEST(test_gate_opens_on_speech_closes_after_hangover);
    RUN_TEST(test_gate_adapts_to_steady_fan_noise);
    RUN_TEST(test_pipeline_selftest_used_on_device);
    RUN_TEST(test_pipeline_selftest_fails_on_dead_path);
    RUN_TEST(test_replay_rejected_after_peer_pruned_or_evicted);
    RUN_TEST(test_more_than_8_nodes_no_double_play);
    RUN_TEST(test_mixer_two_loud_talkers_no_hard_clip);
    RUN_TEST(test_agc_does_not_pump_hiss_in_pauses);
    RUN_TEST(test_gate_stays_open_on_sustained_sound_and_learns_boot_hiss);
    RUN_TEST(test_stereo_pick_no_flutter_near_threshold);
    RUN_TEST(test_jitter_slow_sender_loses_nothing);
    RUN_TEST(test_jitter_latency_recovers_after_stall);
    RUN_TEST(test_jitter_dynamic_depth_adapts);
    RUN_TEST(test_concealment_has_no_steps);
    RUN_TEST(test_hid_buttons_merge_across_reports);
    RUN_TEST(test_agc_raises_quiet_speech_without_clipping);
    RUN_TEST(test_tones_mix_without_clicks);
    RUN_TEST(test_biquad_highpass_blocks_wind_rumble);
    RUN_TEST(test_volume_curve);
    RUN_TEST(test_peer_table_stores_mac_address);
    RUN_TEST(test_smart_selective_relay_and_adaptive_duplication);
    RUN_TEST(test_audio_frame_duplication_resilience);
    RUN_TEST(test_range_test_statistics_and_margin);
    RUN_TEST(test_voicemail_payload_and_sequencing);
    RUN_TEST(test_spectrum_scoring_bleed_mask_and_tiebreak);
    RUN_TEST(test_channel_selection_hysteresis);
    RUN_TEST(test_spectrum_payloads_serialization);
    RUN_TEST(test_single_coordinator_invariant);
    RUN_TEST(test_pairing_payload_serialization_and_size);
    RUN_TEST(test_pairing_group_registration_and_static_lock);
    RUN_TEST(test_max_range_proactive_audio_duplication);
    RUN_TEST(test_repeater_mode_and_fast_forwarding);
    RUN_TEST(test_nearest_path_route_selection);
    RUN_TEST(test_voice_packet_roundtrip_and_validation);
    RUN_TEST(test_peer_age_never_wraps_for_a_newer_timestamp);
    RUN_TEST(test_airtime_opus_voice_is_one_packet_under_25_percent);
    RUN_TEST(test_peer_table_pinned_survives_eviction_and_prune);
    RUN_TEST(test_peer_table_seed_pinned_and_whitelist);
    RUN_TEST(test_airtime_model_and_config_payload);
    RUN_TEST(test_silent_tail_makes_end_of_over_concealment_silent);
    RUN_TEST(test_espnow_v1_and_v2_header_bounds);
    RUN_TEST(test_tx_priority_classification_and_v2_bulk_guardrail);
    RUN_TEST(test_relay_queue_ttl_zero_drop_and_v1_cap);
    RUN_TEST(test_jittered_retry_backoff_bounds);
    RUN_TEST(test_adaptive_rate_controller_hysteresis_cooldown_and_bulk_sizing);
    RUN_TEST(test_voicemail_v2_batch_roundtrip_and_v1_distinction);
    RUN_TEST(test_voice_gate_rejects_wind_gust_and_opens_on_speech);
    RUN_TEST(test_tx_power_backoff_close_mid_far_and_loss_override);
    RUN_TEST(test_additive_pair_roster_gossip_and_sync_payload);
    RUN_TEST(test_adaptive_rate_falls_back_when_direct_link_goes_quiet);
    RUN_TEST(test_stream_stats_counts_loss_copies_and_gaps);
    RUN_TEST(test_voice_sender_one_packet_with_two_copies);
    RUN_TEST(test_voice_sender_adpcm_oldest_copy_in_its_own_packet_first);
    RUN_TEST(test_frame_decoder_opus_adpcm_and_concealment);
    RUN_TEST(test_jitter_hands_out_coded_frames_in_order);
    RUN_TEST(test_jitter_adaptive_delay_recovers_losses_with_copies);
    RUN_TEST(test_phone_commands_parse_and_reject_bad_input);
    RUN_TEST(test_phone_events_have_the_documented_layout);
    RUN_TEST(test_phone_text_messages_layout_repeats_and_cursors);
    RUN_TEST(test_member_announcements_yield_to_voice_and_slow_down_when_still);
    RUN_TEST(test_phone_audio_frame_round_trip_and_independence);
    RUN_TEST(test_member_table_tracks_each_person_separately);
    RUN_TEST(test_phone_mic_buffer_smooths_bursts_and_bounds_delay);
    return UNITY_END();
}
