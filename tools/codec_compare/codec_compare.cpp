// Codec comparison on real speech: ADPCM 32 kbit/s vs Opus (fixed-point libopus, the same build
// the ESP32-S3 runs), clean and under loss with the firmware's copy +3 frames. Scored against the
// ORIGINAL speech (the voice prompts in assets/audio, 16 kHz -> 8 kHz, ~128 s):
//   LSD    log-spectral distance, dB (lower = closer to the original spectrum)
//   segSNR waveform SNR, dB: fair for ADPCM (a waveform coder), meaningless for Opus, which does
//          not try to reproduce the waveform. Listen to the WAVs to judge.
// Build and run (needs the firmware built once, so managed_components/ exists):
//   cmake -S tools/codec_compare -B /tmp/cc && cmake --build /tmp/cc -j
//   /tmp/cc/codec_compare assets/audio            # table
//   (cd /tmp && /tmp/cc/codec_compare <repo>/assets/audio wav)   # listening samples, 20 s each
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <dirent.h>
#include "adpcm.hpp"
#include "plc.hpp"
#include "protocol.hpp"
#include "opus.h"
using namespace wt;
constexpr size_t N = kFrameSamples;
constexpr float kPi = 3.14159265f;

std::vector<int16_t> load_speech(const char* dir) {
    std::vector<std::string> names;
    DIR* d = opendir(dir); dirent* e;
    while ((e = readdir(d))) { std::string n = e->d_name; if (n.size() > 4 && n.substr(n.size() - 4) == ".wav") names.push_back(n); }
    closedir(d);
    std::sort(names.begin(), names.end());
    // 63-tap windowed-sinc low-pass at 3.6 kHz, then 16k -> 8k.
    const int T = 63; float h[T]; float hs = 0;
    for (int i = 0; i < T; i++) { float x = i - (T - 1) / 2.f; float fc = 3600.f / 16000.f;
        h[i] = (x == 0 ? 2 * fc : sinf(2 * kPi * fc * x) / (kPi * x)) * (0.54f - 0.46f * cosf(2 * kPi * i / (T - 1))); hs += h[i]; }
    std::vector<int16_t> out;
    for (auto& n : names) {
        FILE* f = fopen((std::string(dir) + "/" + n).c_str(), "rb");
        std::vector<int16_t> s(1 << 20); fseek(f, 44, SEEK_SET);
        size_t got = fread(s.data(), 2, s.size(), f); fclose(f); s.resize(got);
        double rms = 0; for (auto v : s) rms += double(v) * v; rms = sqrt(rms / s.size()) + 1;
        float g = 2500.f / rms;  // like the mic AGC: roughly -22 dBFS RMS
        for (size_t i = T; i + 1 < s.size(); i += 2) { float a = 0; for (int k = 0; k < T; k++) a += h[k] * s[i - k];
            a = a / hs * g; out.push_back((int16_t)fmaxf(-32768, fminf(32767, a))); }
        for (int i = 0; i < 800; i++) out.push_back(0);  // 100 ms gap between phrases
    }
    out.resize(out.size() / N * N);
    return out;
}

struct Channel { float p_gb, p_bg, p_loss; bool bad = false; int t = 0; uint32_t fr = 1, pr = 2;
    static float u(uint32_t& s) { s = s * 1664525u + 1013904223u; return (s >> 8) * (1.f / 16777216.f); }
    bool lost_at(int t_ms) { while (t + 10 <= t_ms) { t += 10; if (bad) { if (u(fr) < p_bg) bad = false; } else if (u(fr) < p_gb) bad = true; } return bad || u(pr) < p_loss; } };

// copy of frame k-D rides with frame k (inside: one packet; separate: second packet 20 ms later)
std::vector<bool> deliver(int frames, Channel ch, int D, bool inside) {
    std::vector<bool> got(frames, false);
    for (int k = 0; k < frames; k++) {
        bool ok = !ch.lost_at(40 * k);
        if (ok) got[k] = true;
        if (D > 0 && k - D >= 0) {
            bool okc = inside ? ok : !ch.lost_at(40 * k + 20);
            if (okc) got[k - D] = true;
        }
    }
    return got;
}

float seg_snr(const std::vector<int16_t>& ref, const std::vector<int16_t>& out) {
    double sum = 0; int n = 0;
    for (size_t s = 0; s + 80 <= ref.size(); s += 80) { double e = 0, d = 0;
        for (int i = 0; i < 80; i++) { double r = ref[s + i], x = out[s + i]; e += r * r; d += (r - x) * (r - x); }
        if (e / 80 < 300.0 * 300.0) continue; sum += fmin(35.0, fmax(-10.0, 10 * log10((e + 1) / (d + 1)))); n++; }
    return n ? sum / n : 0;
}
float lsd(const std::vector<int16_t>& ref, const std::vector<int16_t>& out) {
    constexpr int W = 256, H = 128, K = W / 2; static float c[W][K], s_[W][K], win[W]; static bool init = false;
    if (!init) { for (int i = 0; i < W; i++) { win[i] = 0.5f - 0.5f * cosf(2 * kPi * i / W);
        for (int k = 0; k < K; k++) { c[i][k] = cosf(2 * kPi * i * k / W); s_[i][k] = sinf(2 * kPi * i * k / W); } } init = true; }
    double sum = 0; int n = 0;
    for (size_t s = 0; s + W <= ref.size(); s += H) { double e = 0;
        for (int i = 0; i < W; i++) e += double(ref[s + i]) * ref[s + i]; if (e / W < 300.0 * 300.0) continue;
        double acc = 0;
        for (int k = 1; k < K; k++) { float rr = 0, ri = 0, orr = 0, oi = 0;
            for (int i = 0; i < W; i++) { float a = ref[s + i] * win[i], b = out[s + i] * win[i];
                rr += a * c[i][k]; ri += a * s_[i][k]; orr += b * c[i][k]; oi += b * s_[i][k]; }
            double pr = 10 * log10(rr * rr + ri * ri + 1e4), po = 10 * log10(orr * orr + oi * oi + 1e4); acc += (pr - po) * (pr - po); }
        sum += sqrt(acc / (K - 1)); n++; }
    return n ? sum / n : 0;
}

struct Codec { const char* name; int bitrate; int cx; int bytes = 0; };

// Encode everything, then play through `got` (missing frames concealed).
std::vector<int16_t> run(const Codec& c, const std::vector<int16_t>& pcm, const std::vector<bool>& got, int* bytes) {
    size_t nf = pcm.size() / N; std::vector<int16_t> out(pcm.size());
    if (c.bitrate == 0) {  // ADPCM + wt::Plc
        AdpcmState enc; Plc plc;
        for (size_t k = 0; k < nf; k++) { AdpcmState st = enc; uint8_t d[kAdpcmBytes]; adpcm_encode(&pcm[k * N], N, d, enc);
            if (got[k]) { adpcm_decode(d, kAdpcmBytes, &out[k * N], st); plc.good(&out[k * N]); } else plc.conceal(&out[k * N]); }
        *bytes = kAdpcmBytes; return out;
    }
    int err; OpusEncoder* e = opus_encoder_create(8000, 1, OPUS_APPLICATION_VOIP, &err);
    OpusDecoder* d = opus_decoder_create(8000, 1, &err);
    opus_encoder_ctl(e, OPUS_SET_BITRATE(c.bitrate)); opus_encoder_ctl(e, OPUS_SET_COMPLEXITY(c.cx));
    opus_encoder_ctl(e, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE)); opus_encoder_ctl(e, OPUS_SET_VBR(0));
    opus_encoder_ctl(e, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_NARROWBAND));
    int la = 0; opus_encoder_ctl(e, OPUS_GET_LOOKAHEAD(&la));
    std::vector<int16_t> raw(pcm.size() + N);
    uint8_t pkt[400];
    for (size_t k = 0; k <= nf; k++) {
        int16_t in[N] = {}; if (k < nf) memcpy(in, &pcm[k * N], sizeof in);
        int n = opus_encode(e, in, N, pkt, sizeof pkt); *bytes = n;
        bool ok = k >= nf || got[k];
        opus_decode(d, ok ? pkt : nullptr, ok ? n : 0, &raw[k * N], N, 0);
    }
    for (size_t i = 0; i < pcm.size(); i++) out[i] = raw[i + la];  // remove codec delay
    opus_encoder_destroy(e); opus_decoder_destroy(d);
    return out;
}

void write_wav(const char* path, const std::vector<int16_t>& s, size_t n) {
    FILE* f = fopen(path, "wb"); uint32_t dl = n * 2, rl = 36 + dl, sr = 8000, br = 16000; uint16_t one = 1, ba = 2, bits = 16, pcmfmt = 1; uint32_t fl = 16;
    fwrite("RIFF", 1, 4, f); fwrite(&rl, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f); fwrite(&fl, 4, 1, f); fwrite(&pcmfmt, 2, 1, f);
    fwrite(&one, 2, 1, f); fwrite(&sr, 4, 1, f); fwrite(&br, 4, 1, f); fwrite(&ba, 2, 1, f); fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&dl, 4, 1, f); fwrite(s.data(), 2, n, f); fclose(f);
}

int main(int argc, char** argv) {
    auto pcm = load_speech(argv[1]);
    if (argc > 2) {  // listening samples: first 20 s
        size_t n = 8000 * 20; int nf0 = pcm.size() / N, b;
        std::vector<bool> all(nf0, true);
        Channel edge{0.025f, 0.10f, 0.05f}; edge.fr = 1000; edge.pr = 7000;
        write_wav("0_original.wav", pcm, n);
        write_wav("1_adpcm_clean.wav", run({"", 0, 0}, pcm, all, &b), n);
        write_wav("2_opus12k_clean.wav", run({"", 12000, 0}, pcm, all, &b), n);
        write_wav("3_adpcm_edge_copy3.wav", run({"", 0, 0}, pcm, deliver(nf0, edge, 3, false), &b), n);
        write_wav("4_opus12k_edge_copy3.wav", run({"", 12000, 0}, pcm, deliver(nf0, edge, 3, true), &b), n);
        write_wav("5_opus16k_clean.wav", run({"", 16000, 0}, pcm, all, &b), n);
        return 0;
    }
    int nf = pcm.size() / N;
    printf("real speech: %.1f s, %d frames\n", pcm.size() / 8000.0, nf);
    Codec codecs[] = {{"ADPCM 32k (before)", 0, 0}, {"Opus 8k cx0", 8000, 0}, {"Opus 12k (firmware)", 12000, 0},
                      {"Opus 16k cx0", 16000, 0}, {"Opus 12k cx2", 12000, 2}};
    struct Sc { const char* name; Channel ch; } scs[] = {
        {"clean", {0, 1, 0}}, {"random 20%", {0, 1, 0.2f}}, {"fades 100ms 10%", {0.0111f, 0.10f, 0.01f}},
        {"edge 100ms 20%+5%", {0.025f, 0.10f, 0.05f}}};
    printf("LSD dB vs original speech (lower = better) / segSNR dB; loss rows use copy+3\n");
    printf("%-19s %5s", "codec", "B/fr"); for (auto& s : scs) printf(" | %-18s", s.name); printf("\n");
    for (auto& c : codecs) {
        int bytes = 0; std::string line;
        char buf[64];
        for (auto& s : scs) {
            float l = 0, q = 0; const int seeds = s.ch.p_loss == 0 && s.ch.p_gb == 0 ? 1 : 3;
            for (int seed = 0; seed < seeds; seed++) {
                Channel ch = s.ch; ch.fr = 1000 + seed; ch.pr = 7000 + seed;
                auto got = deliver(nf, ch, 3, c.bitrate != 0);
                auto out = run(c, pcm, got, &bytes);
                l += lsd(pcm, out) / seeds; q += seg_snr(pcm, out) / seeds;
            }
            snprintf(buf, sizeof buf, " | %5.2f / %5.1f      ", l, q); line += buf;
        }
        printf("%-19s %5d%s\n", c.name, bytes, line.c_str());
    }
}
