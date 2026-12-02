# ESP-NOW v2.0, Adaptive Mesh & TinyML Upgrade Plan

This plan maps the 4-phase upgrade architecture against the current `esp32-walkie-talkie` codebase, separating **what is already complete** from **what needs to be implemented**, while preserving low-latency real-time voice.

---

## 1. Current State & Gap Analysis

### Already Implemented (No Rework Needed)
- **SDK & Hardware**: ESP32-S3 dual-core @ 240 MHz, ESP-IDF `>=5.4` (`src/idf_component.yml`), with `ESP_NOW_MAX_DATA_LEN_V2` (`1470`) and `esp_now_get_version()` available in the installed toolchain.
- **LR & Rate APIs**: `WIFI_PROTOCOL_11B | WIFI_PROTOCOL_LR`, `esp_now_set_peer_rate_config()`, `esp_wifi_set_ps(WIFI_PS_NONE)`, `info->rx_ctrl->rssi`, and core pinning (Core 0: `radio`, `usb_lib`, `usb_ev`, `led`, `console`; Core 1: `mic`, `spk`) in `src/radio.cpp`, `src/audio.cpp`, `src/usb_headset.cpp`, `src/console.cpp`, and `src/led.cpp`.
- **Non-Blocking RX Callback**: `on_recv()` copies frames into `s_rxq` without blocking or heavy parsing (`src/radio.cpp`).
- **Packed Protocol, Auth & Mesh**:
  - `#pragma pack(push, 1)` payloads and AES-128-CCM authentication in `lib/wt_core/src/protocol.hpp`.
  - `ReplayWindow`, `SessionMemory`, `PeerTable` (pinned peers + whitelist + `should_relay()`), `kDefaultTtl = 3`, and counter-based `RelayQueue` in `lib/wt_core/src/mesh.hpp`.
- **Zero-Heat Audio, Pre-Filter & Telemetry**:
  - IMA ADPCM (`lib/wt_core/src/adpcm.hpp`, 32 kbps, 160 B / 40 ms frame), optional Opus (`CODEC_OPUS`, 9.6 kbps default, internal SRAM pseudostack), XOR-FEC (`MSG_AUDIO_FEC`), adaptive `JitterBuffer` (`lib/wt_core/src/jitter.hpp`: 40 ms min / 80 ms default / 160 ms max), `airtime.hpp`, and energy pre-filter `VoiceGate` (`lib/wt_core/src/voice_gate.hpp`).
  - On-chip temperature sensor (`board_io::temperature_c()`), `TELEM` JSON line (`src/console.cpp`), and InfluxDB/Grafana collector (`monitoring/collector.py`).
  - **77 native unit tests** passing (`pio test -e native`).

### Gaps to Implement
| Phase | Missing / Incomplete | Target Files |
| :--- | :--- | :--- |
| **Phase 1** | `esp_now_get_version()` not verified/logged at boot; `kMaxFrame` capped at `250` and `Raw::len` / `Tx::len` are `uint8_t`; `on_recv()` lacks `esp_timer_get_time()` timestamp; no non-blocking per-packet CSV/JSON log ring buffer. | `lib/wt_core/src/protocol.hpp`, `src/radio.hpp`, `src/radio.cpp`, `src/console.cpp`, `monitoring/collector.py` |
| **Phase 2** | Single `s_txq` (no High/Real-time/Bulk priority queues); `on_sent()` does not pace `esp_now_send()` or drive jittered retry backoff; `RelayQueue::Item` uses `uint8_t len` (250 B cap); optional `dst_id` / `tx_time_ms` / fragment fields for multi-chunk v2.0 bursts. | `src/radio.cpp`, `lib/wt_core/src/mesh.hpp`, `lib/wt_core/src/mesh.cpp`, `lib/wt_core/src/protocol.hpp` |
| **Phase 3** | `update_adaptive_rate()` only switches `LR_250K <-> LR_500K` on RSSI (no `RATE_1M_L`, no PDR/retry input, no cooldown timer); no adaptive payload sizing (`1470 B` vs `<= 250 B`); no baseline lock flags. | `src/net_ctrl.cpp`, `src/radio.cpp`, `src/audio.cpp`, `src/voicemail.cpp`, `lib/wt_core/src/` |
| **Phase 4** | No `int8` TinyML model behind `VoiceGate`; no semantic/intent tokens (`< 50 B`) or confidence-gated offloading; no automated end-to-end benchmark script for PDR, p95/p99 latency, airtime, and packet reduction %. | `lib/wt_core/src/tinyml_gate.*` (new), `src/audio.cpp`, `monitoring/` |

---

## 2. Latency & Codec Guardrails (Zero Added Voice Delay)

Upgrading to ESP-NOW v2.0 (`1,470 B` max payload) must **not** increase real-time PTT voice latency or CPU heat:
1. **Real-Time Voice Stays Unbatched (`40 ms` / `<= 250 B`)**:
   - Live voice (`MSG_AUDIO`, `MSG_AUDIO_OPUS`, `MSG_AUDIO_FEC`) continues to send one `40 ms` frame per packet (`166 B` ADPCM or `~50–80 B` Opus). Batching `1,470 B` of ADPCM (`~9` frames) would add `~360 ms` of packetization delay and is explicitly **prohibited** for live PTT.
2. **ADPCM Remains the Zero-Heat Default**:
   - IMA ADPCM (`CODEC_ADPCM`) has zero algorithmic lookahead and microsecond-level integer CPU cost. Opus (`CODEC_OPUS`) remains optional for extreme range/wind scenarios.
3. **`1,470 B` v2.0 Frames Are Restricted to Bulk / Non-Real-Time Traffic**:
   - Voicemail transfers, structured telemetry/CSV bursts, and TinyML confidence-gated feature/tensor offloads use `> 250 B` frames.
4. **Priority + Airtime Protection**:
   - Strict priority TX queues (Phase 2) ensure `40 ms` voice packets always preempt queued `1,470 B` bulk packets.
   - Because a single `1,470 B` frame at `250 kbps` LR occupies the air for `~49 ms`, adaptive payload sizing (Phase 3) caps bulk frames to `<= 250 B` whenever the link is on `RATE_LR_250K` or experiencing retries.

---

## 3. Implementation Plan

### Phase 1: ESP-NOW v2.0 & Non-Blocking Logger
1. **Verify ESP-NOW v2.0 at boot** (`src/radio.cpp`):
   - Call `esp_now_get_version(&ver)` after `esp_now_init()`, log `ESP-NOW v%lu`, and gate v2.0 (`> 250 B`) TX on `ver >= 2`.
2. **Support up to 1,470 B frames** (`lib/wt_core/src/protocol.hpp`, `src/radio.hpp`, `src/radio.cpp`):
   - Define `kMaxFrameV1 = 250` and `kMaxFrameV2 = 1470` (matching `ESP_NOW_MAX_DATA_LEN_V2`), keeping v1.0 (`<= 250 B`) and v2.0 (`<= 1470 B`) compatible.
   - Change `Raw::len`, `Tx::len`, and `Rx::len` from `uint8_t` to `uint16_t` with bounds checks.
   - Record `uint64_t rx_us = esp_timer_get_time()` in `radio::Raw` inside `on_recv()` for accurate callback-to-task latency/jitter tracking.
3. **Non-blocking structured packet logger** (`src/radio.cpp`, `src/console.cpp`, `monitoring/collector.py`):
   - Add a non-blocking queue/ring buffer (`xQueueSend(..., 0)`) of `LogEvent` records (`timestamp_us`, `src_id`, `dst_id`, `seq_id`, `hop_count`, `rssi`, `send_status`, `rate_mode`, `payload_len`) drained by the `console` task as CSV/JSON lines (toggled via console command `log csv` / `log json` / `log off`).
4. **Tests**:
   - Native unit tests for v1.0 (`<= 250 B`) and v2.0 (`<= 1470 B`) header/AEAD framing, plus on-device verification of `esp_now_get_version() == 2` and `1,470 B` roundtrip.

### Phase 2: Priority Queues, Paced Sending & Jittered Backoff
1. **Strict priority TX queues** (`src/radio.cpp`):
   - Replace single `s_txq` with 3 priority queues:
     - **High**: `MSG_DISTRESS`, `MSG_CHANNEL_SWITCH`, `MSG_CONFIG`, `MSG_PAIR_*`
     - **Real-time**: `MSG_AUDIO`, `MSG_AUDIO_OPUS`, `MSG_AUDIO_FEC`, `MSG_PING`/`PONG`
     - **Bulk**: `MSG_VOICEMAIL`, `MSG_BEACON`, `MSG_SPECTRUM_*`, large v2.0 telemetry/feature bursts
   - Drain High -> Real-time -> Bulk in `radio::task()` so `1,470 B` bulk frames cannot starve alerts or voice.
2. **Send-callback pacing & jittered retry backoff** (`src/radio.cpp`):
   - Signal TX completion from `on_sent()` via a binary semaphore / task notification with bounded timeout so `esp_now_send()` is paced cleanly without Wi-Fi buffer exhaustion.
   - Replace `vTaskDelay(1)` on `ESP_ERR_ESPNOW_NO_MEM` / TX failure with bounded retries (`2..3`) and randomized backoff jitter (`esp_random() % backoff_ms`).
3. **Relay & header updates** (`lib/wt_core/src/mesh.hpp`, `lib/wt_core/src/protocol.hpp`):
   - Upgrade `RelayQueue::Item::len` to `uint16_t` (with policy keeping v2.0 bulk frames direct or fragmented).
   - Add optional `dst_id` / fragment / XOR-FEC sub-header support for multi-chunk v2.0 bursts with zero heap allocation in the hot path.
4. **Tests**:
   - Native tests for priority ordering, `ttl == 0` drop, duplicate suppression, and jittered backoff bounds.

### Phase 3: Zero-Heat Encoding & Adaptive Frame-Size / PHY Rate
1. **Adaptive PHY rate with PDR + RSSI + Cooldown** (`src/net_ctrl.cpp`, `lib/wt_core/src/rate_ctrl.*`):
   - Extract rate-control logic into `wt_core` for host unit testing.
   - Support `RATE_LR_250K <-> RATE_LR_500K <-> RATE_1M_L` using EMA-smoothed RSSI + sliding-window PDR/retry rate, asymmetric hysteresis, and a cooldown timer (`5–10 s`) to prevent flapping.
2. **Adaptive bulk payload sizing (`1470 B` vs `<= 250 B`)** (`src/voicemail.cpp`, `src/radio.cpp`):
   - Allow bulk payloads up to `1,470 B` on clean `RATE_LR_500K` / `RATE_1M_L` links; automatically shrink to `<= 250 B` on `RATE_LR_250K` or rising retries.
   - Add console/config baseline lock flags (`fixed lr250`, `fixed 1m`, `fixed 250b`, `fixed 1470b`) for reproducible A/B runs.

### Phase 4: TinyML Noise Gating & End-to-End Validation
1. **Pre-filter + `int8` TinyML classifier** (`lib/wt_core/src/tinyml_gate.*`, `src/audio.cpp`):
   - Keep `VoiceGate` as the cheap O(N) energy pre-filter so idle silence runs zero ML inference.
   - On trigger, extract compact fixed-point (`int16`/`int8`) spectral/zero-crossing/band-energy features and run an `int8` quantized classifier to suppress non-speech noise (wind, fan, handling clicks).
2. **Semantic tokens & confidence-gated offloading** (`lib/wt_core/src/protocol.hpp`, `src/audio.cpp`):
   - Add `MSG_SEMANTIC_TOKEN` (`< 50 B` packed struct: class ID, confidence, energy, timestamp) for high-confidence events, falling back to packed ADPCM/feature frames when uncertain and link budget permits.
3. **End-to-end validation & metrics script** (`monitoring/benchmark.py`):
   - Parse streamed CSV/JSON logs across stress runs (baseline vs v2.0 + adaptive + TinyML) and report packet count saved (%), PDR, mean/p95/p99 latency, estimated airtime duty, and MCU temperature delta.

---

## 4. Verification Commands
- **Host unit tests**: `~/.platformio/penv/bin/pio test -e native`
- **Firmware build**: `~/.platformio/penv/bin/pio run -e esp32s3`
- **Hardware validation**: 2+ ESP32-S3 nodes running `log csv` / `monitoring/collector.py` across close, multi-wall, and noisy 2.4 GHz scenarios.
