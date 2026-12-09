// Voice-quality bench: `pio test -e native -f test_quality -v` prints the table.
//
// Synthetic speech (varying pitch, vowel formants, unvoiced bursts, pauses) at 8 kHz goes through
// the real IMA-ADPCM encoder, a simulated radio channel carrying the real packet order
// (frame, frame, parity, ...), parity recovery, and loss concealment. The output is scored
// against the clean (loss-free) decode:
//   segSNR  segmental SNR over 10 ms speech segments, dB, clamped to [-10, 35] (higher = better)
//   LSD     log-spectral distance over 32 ms speech frames, dB (lower = better; phase-blind,
//           so it follows what is heard better than SNR does)
// "legacy" is the concealment the firmware used before (repeat the last 40 ms once, fading,
// then silence); "pitch" is wt::Plc.
#include <unity.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "adpcm.hpp"
#include "plc.hpp"
#include "protocol.hpp"

using namespace wt;

namespace {

constexpr int kRate = 8000;
constexpr float kPi = 3.14159265f;
constexpr size_t N = kFrameSamples;

uint32_t g_rng = 1;
float urand(uint32_t& state) {  // deterministic, so the table is reproducible
    state = state * 1664525u + 1013904223u;
    return (state >> 8) * (1.f / 16777216.f);
}
float urand() { return urand(g_rng); }

// Two-pole resonator (formant).
struct Reso {
    float a1 = 0, a2 = 0, g = 0, y1 = 0, y2 = 0;
    void set(float f, float bw) {
        float r = expf(-kPi * bw / kRate);
        a1 = 2 * r * cosf(2 * kPi * f / kRate);
        a2 = -r * r;
        g = 1 - r;
    }
    float run(float x) {
        float y = g * x + a1 * y1 + a2 * y2;
        y2 = y1;
        y1 = y;
        return y;
    }
};

std::vector<int16_t> synth_speech(float seconds) {
    const int total = static_cast<int>(seconds * kRate);
    std::vector<float> v(total);
    static const float kVowels[4][3] = {{730, 1090, 2440}, {270, 2290, 3010}, {300, 870, 2240}, {530, 1840, 2480}};
    Reso f1, f2, f3;
    float phase = 0;
    g_rng = 12345;
    int vowel = -1;
    for (int n = 0; n < total; n++) {
        float t = static_cast<float>(n) / kRate;
        int syl = static_cast<int>(t * 4.f);  // 4 syllables / s
        int v_now = (syl * 7 + 3) % 4;
        if (v_now != vowel) {
            vowel = v_now;
            f1.set(kVowels[vowel][0], 90);
            f2.set(kVowels[vowel][1], 110);
            f3.set(kVowels[vowel][2], 160);
        }
        float in_syl = t * 4.f - syl;
        bool pause = fmodf(t, 2.0f) > 1.7f;               // 300 ms pause every 2 s
        bool fricative = in_syl < 0.18f && (syl % 3 == 0);  // unvoiced onset on some syllables
        float env = pause ? 0.f : (0.55f - 0.45f * cosf(2 * kPi * in_syl));
        float f0 = 125.f + 30.f * sinf(2 * kPi * 0.3f * t) + 8.f * sinf(2 * kPi * 2.1f * t);
        phase += f0 / kRate;
        if (phase >= 1.f) phase -= 1.f;
        float src;
        if (fricative) {
            src = (urand() - 0.5f) * 1.2f;
        } else {
            // Glottal-like source: band-limited sawtooth (harmonics up to 3.5 kHz, 1/k).
            src = 0;
            int hk = static_cast<int>(3500.f / f0);
            for (int k = 1; k <= hk; k++) src += sinf(2 * kPi * k * phase) / k;
        }
        v[n] = env * f3.run(f2.run(f1.run(src)));
    }
    float peak = 1e-6f;
    for (float x : v) peak = fmaxf(peak, fabsf(x));
    std::vector<int16_t> out(total);
    for (int n = 0; n < total; n++) out[n] = static_cast<int16_t>(v[n] / peak * 12000.f);
    return out;
}

struct EncFrame {
    AdpcmState st;
    uint8_t data[kAdpcmBytes];
};

std::vector<EncFrame> encode(const std::vector<int16_t>& pcm) {
    std::vector<EncFrame> f(pcm.size() / N);
    AdpcmState enc;
    for (size_t k = 0; k < f.size(); k++) {
        f[k].st = enc;
        adpcm_encode(&pcm[k * N], N, f[k].data, enc);
    }
    return f;
}

void decode(const EncFrame& f, int16_t* out) {
    AdpcmState st = f.st;
    adpcm_decode(f.data, kAdpcmBytes, out, st);
}

// Radio channel in time. Fades (Gilbert-Elliott) evolve in 10 ms steps, so a fade of a given
// length hits every packet sent during it, whatever the scheme; outside fades each packet is
// lost independently with p_loss.
// The fade timeline has its own random stream, so every scheme meets exactly the same fades.
struct Channel {
    float p_gb, p_bg, p_loss;  // per 10 ms: enter fade, leave fade; per packet: random loss
    bool bad = false;
    int t = 0;                 // ms
    uint32_t fade_rng = 1, pkt_rng = 2;
    bool lost_at(int t_ms) {
        while (t + 10 <= t_ms) {
            t += 10;
            if (bad) { if (urand(fade_rng) < p_bg) bad = false; }
            else if (urand(fade_rng) < p_gb) bad = true;
        }
        return bad || urand(pkt_rng) < p_loss;
    }
};

// Redundancy schemes, as the packets go on air. Frame k is sent at 40k ms; redundancy packets
// for it go out 10 or 20 ms later inside the same 40 ms slot.
enum PktKind { PK_FRAME, PK_PARITY, PK_COPY };
struct Pkt { PktKind kind; int a, b; int t_ms; };
struct Scheme {
    const char* name;
    float airtime;   // packets per voice frame
    int   delay;     // extra frames the receiver must wait to use the redundancy
    int   kind;      // 0 none, 1 parity pairs (k, k+D) sent after k+D, 2 copy of k-D sent after k,
                     // 3 copy of k-D inside frame k's packet, 4 copies of k-D and k-2D inside it
    int   d;
};

std::vector<Pkt> schedule(const Scheme& sc, int frames) {
    std::vector<Pkt> p;
    for (int k = 0; k < frames; k++) {
        p.push_back({PK_FRAME, k, 0, 40 * k});
        if (sc.kind == 1) {
            // pairs (j, j+D) for j in [2Dm, 2Dm+D): parity right after the later frame
            int block = 2 * sc.d, pos = k % block;
            if (pos >= sc.d) p.push_back({PK_PARITY, k - sc.d, k, 40 * k + 10});
        } else if (sc.kind == 2 && k - sc.d >= 0) {
            p.push_back({PK_COPY, k - sc.d, 0, 40 * k + 20});
        } else if (sc.kind >= 3) {
            // Same packet as frame k: same air time, so it shares frame k's fate.
            if (k - sc.d >= 0) p.push_back({PK_COPY, k - sc.d, 0, 40 * k});
            if (sc.kind == 4 && k - 2 * sc.d >= 0) p.push_back({PK_COPY, k - 2 * sc.d, 0, 40 * k});
        }
    }
    return p;
}

// Which frames reach the decoder in time to be played.
std::vector<bool> deliver(const Scheme& sc, int frames, Channel ch, float* raw_loss) {
    std::vector<bool> got(frames, false);
    std::vector<Pkt> par;
    int lost_frames = 0;
    bool pkt_ok = true;
    for (const Pkt& p : schedule(sc, frames)) {
        bool in_packet = sc.kind >= 3 && p.kind == PK_COPY;
        bool ok = in_packet ? pkt_ok : !ch.lost_at(p.t_ms);
        if (p.kind == PK_FRAME) pkt_ok = ok;
        if (p.kind == PK_FRAME) { got[p.a] = ok; lost_frames += !ok; }
        else if (ok && p.kind == PK_COPY) got[p.a] = true;
        else if (ok && p.kind == PK_PARITY) par.push_back(p);
    }
    for (const Pkt& p : par)
        if (got[p.a] != got[p.b]) got[p.a] = got[p.b] = true;
    *raw_loss = 100.f * lost_frames / frames;
    return got;
}

// The firmware's concealment before wt::Plc (jitter.cpp), reproduced for comparison.
struct LegacyPlc {
    int16_t last[N] = {};
    int16_t tail = 0;
    int concealed = 0;
    void good(int16_t* out) {
        if (concealed > 0) {
            const size_t kFade = N / 8;
            for (size_t i = 0; i < kFade; i++) {
                float a = static_cast<float>(i + 1) / (kFade + 1);
                out[i] = static_cast<int16_t>(out[i] * a + tail * (1.f - a));
            }
        }
        memcpy(last, out, sizeof last);
        tail = out[N - 1];
        concealed = 0;
    }
    void conceal(int16_t* out) {
        concealed++;
        if (concealed == 1) {
            const size_t kBlend = N / 8;
            for (size_t i = 0; i < N; i++) {
                float g = 1.f - static_cast<float>(i + 1) / N;
                float x = i < kBlend ? tail + (last[i] - tail) * (static_cast<float>(i + 1) * 8.f / N) : last[i];
                out[i] = static_cast<int16_t>(x * g);
            }
        } else {
            memset(out, 0, N * sizeof(int16_t));
        }
        tail = out[N - 1];
    }
};

template <class P>
std::vector<int16_t> receive(const std::vector<EncFrame>& f, const std::vector<bool>& got) {
    std::vector<int16_t> out(f.size() * N);
    P plc;
    for (size_t k = 0; k < f.size(); k++) {
        int16_t* o = &out[k * N];
        if (got[k]) {
            decode(f[k], o);
            plc.good(o);
        } else {
            plc.conceal(o);
        }
    }
    return out;
}

// 10 ms segments where the reference carries speech.
float seg_snr(const std::vector<int16_t>& ref, const std::vector<int16_t>& out) {
    constexpr int S = 80;
    double sum = 0;
    int n = 0;
    for (size_t s = 0; s + S <= ref.size(); s += S) {
        double e = 0, d = 0;
        for (int i = 0; i < S; i++) {
            double r = ref[s + i], x = out[s + i];
            e += r * r;
            d += (r - x) * (r - x);
        }
        if (e / S < 200.0 * 200.0) continue;  // skip silence
        double snr = 10 * log10((e + 1) / (d + 1));
        sum += fmin(35.0, fmax(-10.0, snr));
        n++;
    }
    return n ? static_cast<float>(sum / n) : 0.f;
}

float lsd(const std::vector<int16_t>& ref, const std::vector<int16_t>& out) {
    constexpr int W = 256, H = 128, K = W / 2;
    static float cosw[W][K], sinw[W][K], win[W];
    static bool init = false;
    if (!init) {
        for (int i = 0; i < W; i++) {
            win[i] = 0.5f - 0.5f * cosf(2 * kPi * i / W);
            for (int k = 0; k < K; k++) {
                cosw[i][k] = cosf(2 * kPi * i * k / W);
                sinw[i][k] = sinf(2 * kPi * i * k / W);
            }
        }
        init = true;
    }
    double sum = 0;
    int n = 0;
    for (size_t s = 0; s + W <= ref.size(); s += H) {
        double e = 0;
        for (int i = 0; i < W; i++) e += static_cast<double>(ref[s + i]) * ref[s + i];
        if (e / W < 200.0 * 200.0) continue;
        double acc = 0;
        for (int k = 1; k < K; k++) {
            float rr = 0, ri = 0, orr = 0, oi = 0;
            for (int i = 0; i < W; i++) {
                float a = ref[s + i] * win[i], b = out[s + i] * win[i];
                rr += a * cosw[i][k]; ri += a * sinw[i][k];
                orr += b * cosw[i][k]; oi += b * sinw[i][k];
            }
            double pr = 10 * log10(rr * rr + ri * ri + 1e4), po = 10 * log10(orr * orr + oi * oi + 1e4);
            acc += (pr - po) * (pr - po);
        }
        sum += sqrt(acc / (K - 1));
        n++;
    }
    return n ? static_cast<float>(sum / n) : 0.f;
}

struct Scenario {
    const char* name;
    Channel ch;
};

const Scenario kScenarios[] = {
    {"random 10%", {0.f, 1.f, 0.10f}},
    {"random 20%", {0.f, 1.f, 0.20f}},
    {"random 30%", {0.f, 1.f, 0.30f}},
    {"fades 30ms, 10% time", {0.037f, 1.f / 3, 0.01f}},
    {"fades 100ms, 10% time", {0.0111f, 0.10f, 0.01f}},
    {"fades 300ms, 15% time", {0.0059f, 0.0333f, 0.01f}},
    {"edge: fades 100ms 20% + 5%", {0.025f, 0.10f, 0.05f}},
};
constexpr int kNumScen = sizeof kScenarios / sizeof kScenarios[0];

const Scheme kNone = {"none", 1.0f, 0, 0, 0};
const Scheme kSchemes[] = {
    kNone,
    {"parity pairs (current)", 1.5f, 1, 1, 1},
    {"parity spread D=2", 1.5f, 2, 1, 2},
    {"parity spread D=3", 1.5f, 3, 1, 3},
    {"parity spread D=4", 1.5f, 4, 1, 4},
    {"copy +2 frames", 2.0f, 2, 2, 2},
    {"copy +3 frames", 2.0f, 3, 2, 3},
    {"copy +4 frames", 2.0f, 4, 2, 4},
    {"in-packet +3", 1.0f, 3, 3, 3},
    {"in-packet +3 and +6", 1.0f, 6, 4, 3},
    {"in-pkt +2,+4 (firmware)", 1.0f, 4, 4, kCopyDelayFrames},
};
constexpr int kNumSchemes = sizeof kSchemes / sizeof kSchemes[0];

struct Score { float snr, lsd, resid; };

std::vector<int16_t> g_ref;
std::vector<EncFrame> g_frames;
Score g_clean;
Score g_legacy[kNumScen][kNumSchemes], g_pitch[kNumScen][kNumSchemes];
float g_raw[kNumScen];

void run_bench() {
    if (!g_ref.empty()) return;
    auto pcm = synth_speech(40.f);
    g_frames = encode(pcm);
    const int nf = static_cast<int>(g_frames.size());
    std::vector<bool> all(nf, true);
    g_ref = receive<LegacyPlc>(g_frames, all);
    auto clean = receive<Plc>(g_frames, all);
    g_clean = {seg_snr(g_ref, clean), lsd(g_ref, clean), 0};

    constexpr int kSeeds = 3;
    for (int i = 0; i < kNumScen; i++)
        for (int j = 0; j < kNumSchemes; j++) {
            Score la = {}, pa = {};
            float raw_sum = 0;
            for (int seed = 0; seed < kSeeds; seed++) {
                Channel ch = kScenarios[i].ch;
                ch.fade_rng = 1000u * (i + 1) + seed;  // same fades for every scheme
                ch.pkt_rng = 7000u * (i + 1) + seed;
                float raw;
                auto got = deliver(kSchemes[j], nf, ch, &raw);
                raw_sum += raw;
                int miss = 0;
                for (bool b : got) miss += !b;
                float resid = 100.f * miss / nf;
                auto a = receive<LegacyPlc>(g_frames, got);
                auto b = receive<Plc>(g_frames, got);
                la.snr += seg_snr(g_ref, a) / kSeeds; la.lsd += lsd(g_ref, a) / kSeeds; la.resid += resid / kSeeds;
                pa.snr += seg_snr(g_ref, b) / kSeeds; pa.lsd += lsd(g_ref, b) / kSeeds; pa.resid += resid / kSeeds;
            }
            if (j == 0) g_raw[i] = raw_sum / kSeeds;
            g_legacy[i][j] = la;
            g_pitch[i][j] = pa;
        }

    printf("\n  Concealment, no redundancy (segSNR dB / LSD dB):\n");
    printf("  %-28s %6s | %-15s %-15s\n", "channel", "loss", "legacy", "pitch PLC");
    for (int i = 0; i < kNumScen; i++)
        printf("  %-28s %5.1f%% | %5.1f / %5.2f   %5.1f / %5.2f\n", kScenarios[i].name, g_raw[i],
               g_legacy[i][0].snr, g_legacy[i][0].lsd, g_pitch[i][0].snr, g_pitch[i][0].lsd);

    printf("\n  Redundancy with pitch PLC: frames still missing %% / LSD dB (lower is better)\n");
    printf("  %-24s %5s %6s", "scheme", "air", "+delay");
    for (int i = 0; i < kNumScen; i++) printf(" | %-11.11s", kScenarios[i].name);
    printf("\n");
    for (int j = 0; j < kNumSchemes; j++) {
        printf("  %-24s %4.1fx %4dms", kSchemes[j].name, kSchemes[j].airtime, kSchemes[j].delay * 40);
        for (int i = 0; i < kNumScen; i++) printf(" | %4.1f%% %4.2f", g_pitch[i][j].resid, g_pitch[i][j].lsd);
        printf("\n");
    }
    printf("  (no loss: segSNR %.1f dB, LSD %.2f dB vs reference)\n\n", g_clean.snr, g_clean.lsd);
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_pitch_detector_finds_known_periods() {
    for (int period : {25, 40, 57, 64, 80, 110}) {
        int16_t x[N];
        for (size_t i = 0; i < N; i++) {
            float ph = 2 * kPi * static_cast<float>(i) / period;
            x[i] = static_cast<int16_t>(6000 * sinf(ph) + 2500 * sinf(2 * ph + 0.7f) + 1200 * sinf(3 * ph));
        }
        TEST_ASSERT_INT_WITHIN(1, period, Plc::find_pitch(x, N));
    }
}

void test_plc_is_transparent_without_loss() {
    run_bench();
    TEST_ASSERT_GREATER_THAN_FLOAT(34.9f, g_clean.snr);  // identical to the reference
    TEST_ASSERT_LESS_THAN_FLOAT(0.01f, g_clean.lsd);
}

void test_plc_never_worse_and_better_on_average() {
    run_bench();
    // Never worse anywhere; judged on the no-redundancy rows, where concealment does the work.
    float gain = 0;
    for (int i = 0; i < kNumScen; i++) {
        for (int j = 0; j < kNumSchemes; j++)
            TEST_ASSERT_LESS_OR_EQUAL_FLOAT(g_legacy[i][j].lsd + 0.05f, g_pitch[i][j].lsd);
        gain += g_legacy[i][0].lsd - g_pitch[i][0].lsd;
    }
    printf("  mean LSD gain of pitch PLC over legacy (no redundancy): %.2f dB\n", gain / kNumScen);
    TEST_ASSERT_GREATER_THAN_FLOAT(0.2f, gain / kNumScen);  // regression guard (measured ~0.35)
}

void test_every_redundancy_scheme_cuts_residual_loss() {
    run_bench();
    for (int i = 0; i < kNumScen; i++)
        for (int j = 1; j < kNumSchemes; j++) TEST_ASSERT_LESS_THAN_FLOAT(g_pitch[i][0].resid, g_pitch[i][j].resid);
}

// The firmware's scheme (copy +3) must beat the parity pairs it replaced on every channel.
// The firmware's scheme (frame + copies 2 and 4 frames back, one packet) leaves fewer frames
// missing than the old parity pairs and than a single in-packet copy, on every channel.
void test_firmware_copy_scheme_beats_parity_and_single_copy() {
    run_bench();
    int fw = -1, single = -1, pairs = 1;
    for (int j = 0; j < kNumSchemes; j++) {
        if (kSchemes[j].kind == 4 && kSchemes[j].d == kCopyDelayFrames) fw = j;
        if (kSchemes[j].kind == 3 && kSchemes[j].d == 3) single = j;
    }
    TEST_ASSERT_TRUE(fw > 0 && single > 0);
    TEST_ASSERT_EQUAL(kMaxCopyAge, kSchemes[fw].delay);
    for (int i = 0; i < kNumScen; i++) {
        TEST_ASSERT_LESS_THAN_FLOAT(g_pitch[i][pairs].resid, g_pitch[i][fw].resid);
        TEST_ASSERT_LESS_THAN_FLOAT(g_pitch[i][single].resid, g_pitch[i][fw].resid);
        TEST_ASSERT_LESS_THAN_FLOAT(g_pitch[i][pairs].lsd, g_pitch[i][fw].lsd);
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_pitch_detector_finds_known_periods);
    RUN_TEST(test_plc_is_transparent_without_loss);
    RUN_TEST(test_plc_never_worse_and_better_on_average);
    RUN_TEST(test_every_redundancy_scheme_cuts_residual_loss);
    RUN_TEST(test_firmware_copy_scheme_beats_parity_and_single_copy);
    return UNITY_END();
}
