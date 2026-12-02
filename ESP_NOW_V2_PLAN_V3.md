# Plan 3: Lean ESP-NOW v2.0, Priority Mesh & Zero-Heat Walkie-Talkie

Plan 3 strips out every unnecessary layer identified in the codebase and architecture audit (no TinyML, no Opus `60 KB` SRAM tax, no generic `MSG_BULK_FRAG`, no `1,470 B` relay buffer bloat, no bandit rate probing, no unused Wi-Fi FTM or dead spectrum structs) to achieve **minimum latency, minimum RAM/flash footprint, and zero codec/ML CPU heat**.

---

## 1. What Was Cut & Why (Audit Summary)

| Removed Item | Why It Was Unnecessary | Savings |
| :--- | :--- | :--- |
| **Phase 4 TinyML & `MSG_SEMANTIC_TOKEN`** | Classic PTT + `DcBlocker` + `Biquad` + `LowPass8` + `VoiceGate` already reject silence, wind rumble, and hiss in `< 5 µs` with zero word-clipping risk. | Zero ML CPU/RAM cost; removes `tinyml_gate` & `SemanticTokenPayload`. |
| **Opus Codec (`esphome/micro-opus` & `MSG_AUDIO_OPUS`)** | Reserves a `60 KB` internal SRAM pseudostack + oversized `32 KB`/`24 KB` audio stacks + mutex-locked codec CPU load, while IMA ADPCM (`166 B` / `40 ms`) already fits in `<= 250 B` (`~18.7%` airtime at `250 kbps` LR) with `< 5 µs` CPU and zero lookahead delay. | **`~80–90 KB` of 240 MHz internal SRAM**, smaller flash image, zero codec heat. |
| **Generic `MSG_BULK_FRAG` (`BulkFragHeader` + Bulk XOR-FEC)** | Voicemail (`src/voicemail.cpp`) is the *only* feature sending `> 250 B` data; `VoicemailBatchHeader` (up to 8 ADPCM frames per `<= 1,470 B` packet) handles it directly without a second fragmentation protocol. | Removes dead fragmentation state & `xor_accumulate` helpers. |
| **`1,470 B` Relay Buffers & Deep `s_rxq`** | All relayed frames (voice, SOS, beacons, control) are `<= 250 B`. Keeping `RelayQueue` at `250 B` (`kMaxFrameV1`) and `s_rxq` at `8` slots avoids inflating buffers for rare v2.0 packets. | **`~40 KB` of internal SRAM** (`RelayQueue`: `23.8 KB -> 4 KB`; `s_rxq`: `35.7 KB -> 11.9 KB`). |
| **Duplicate `PriorityQueueSet` Template (`mesh.hpp`)** | `src/radio.cpp` already uses 3 native FreeRTOS queues (`s_txq_high`, `s_txq_rt`, `s_txq_bulk`). | Single source of queue behavior; less dead template code. |
| **Bandit Rate Controller** | Exploration probes higher PHY rates and intentionally drops live speech packets mid-sentence. | Replaced by deterministic RSSI + retry hysteresis + cooldown. |
| **Wi-Fi FTM (`sdkconfig.defaults`) & Dead `MSG_SPECTRUM_*` / `kDuplicateAudioFrames`** | Zero C/C++ callers for 802.11mc FTM or `SpectrumProbePayload`/`SpectrumReportPayload` (channel is locked to Ch 13); frame duplication was superseded by `MSG_AUDIO_FEC`. | Smaller Wi-Fi IRAM/flash footprint and cleaner protocol enum/mesh switch. |

---

## 2. Core Guardrails

1. **Live PTT Voice Never Batches**: Always `1 × 40 ms` IMA ADPCM frame (`166 B` plain, `186 B` OTA) + optional `MSG_AUDIO_FEC` parity (`191 B` OTA). Zero added packetization or codec delay.
2. **ESP-NOW v2.0 (`<= 1,470 B`) Is Strictly for Voicemail Bulk Batches**: Enabled only when `esp_now_get_version() >= 2` and link rate is `RATE_LR_500K` or `RATE_1M_L` with low retry loss; automatically shrinks back to single-frame `<= 250 B` on `RATE_LR_250K`.
3. **Relay Stays Fast & Compact (`<= 250 B`)**: `RelayQueue` forwards voice, SOS, and control frames in `1–8 ms` without carrying `1,470 B` bulk packets across multi-hop LR links.

---

## 3. Lean 3-Phase Implementation Plan

### Phase 1: Prune & De-Bloat (Codebase + WIP Cleanup)
1. **Protocol & Mesh Trim** (`lib/wt_core/src/protocol.hpp`, `lib/wt_core/src/protocol.cpp`, `lib/wt_core/src/mesh.hpp`, `lib/wt_core/src/mesh.cpp`):
   - Remove `MSG_SEMANTIC_TOKEN` (`SemanticTokenPayload`), `MSG_BULK_FRAG` (`BulkFragHeader`, `write_bulk_frag`, `read_bulk_frag`, `xor_accumulate`), `MSG_SPECTRUM_PROBE`/`MSG_SPECTRUM_REPORT` (`SpectrumProbePayload`, `SpectrumReportPayload`), and `PriorityQueueSet`.
   - Cap `RelayQueue::Item::data` at `kMaxFrameV1` (`250 B`) and drop `allow_v2_relay_`.
   - Keep `kMaxFrameV1 = 250`, `kMaxFrameV2 = 1470`, `VoicemailBatchHeader`/`VoicemailBatchItem`, `classify_tx_priority()`, and `compute_retry_backoff_ms()`.
2. **Remove Opus & Unused SDK/Config Flags** (`src/idf_component.yml`, `sdkconfig.defaults`, `src/config.hpp`, `src/audio.hpp`, `src/audio.cpp`, `src/net_ctrl.cpp`, `src/console.cpp`, `lib/wt_core/src/jitter.*`):
   - Remove `esphome/micro-opus`, `CONFIG_OPUS_*` (`60 KB` pseudostack), `MSG_AUDIO_OPUS`, and Opus branches in `audio.*` / `jitter.*` / `console.cpp`; shrink `mic` and `spk` task stacks (`32 KB / 24 KB -> 8 KB / 8 KB`).
   - Disable `CONFIG_ESP_WIFI_FTM_INITIATOR_SUPPORT` and `CONFIG_ESP_WIFI_FTM_RESPONDER_SUPPORT` in `sdkconfig.defaults`.
   - Remove legacy `kDuplicateAudioFrames` branches in `config.hpp` and `radio.cpp`.
3. **Right-Size Radio Buffers** (`src/radio.cpp`):
   - Reduce `s_rxq` depth from `24` to `8` (saving `~24 KB` heap while still absorbing bursts via fast `radio` task wakeup).

### Phase 2: ESP-NOW v2.0 Transport, Priority Queues, Pacing & Logger
1. **ESP-NOW v2.0 Verification & Priority TX** (`src/radio.hpp`, `src/radio.cpp`):
   - Verify and log `esp_now_get_version()` at boot; gate `> 250 B` frames on `version >= 2`.
   - Drain strict 3-tier FreeRTOS queues (`s_txq_high` -> `s_txq_rt` -> `s_txq_bulk`) so live `40 ms` voice and `MSG_DISTRESS` preempt bulk voicemail.
   - Pace `esp_now_send()` on `on_sent()` semaphore completion with bounded timeout and randomized retry backoff (`compute_retry_backoff_ms()`).
2. **Non-Blocking Packet Logger & Console Wiring** (`src/radio.cpp`, `src/console.cpp`, `monitoring/collector.py`):
   - Capture `esp_timer_get_time()` (`rx_us`) in `on_recv()` and emit non-blocking `LogEvent` items when logging is enabled.
   - Add console commands (`log csv`, `log json`, `log off`, and `plock auto|250|1470`) and drain `radio::pop_log_event()` from `console_task` so Wi-Fi/radio tasks never block on UART `printf`.

### Phase 3: Deterministic Adaptive Rate Control, v2.0 Voicemail Batching & Benchmarks
1. **Deterministic Rate Controller** (`lib/wt_core/src/rate_ctrl.hpp`, `lib/wt_core/src/rate_ctrl.cpp`, `src/net_ctrl.cpp`):
   - Implement host-testable state machine across `RATE_LR_250K <-> RATE_LR_500K <-> RATE_1M_L` using EMA-smoothed RSSI, recent TX failure/retry ratio, asymmetric step-up/step-down hysteresis, and a `5–10 s` post-demotion cooldown timer (plus manual rate lock for baseline runs).
2. **Adaptive v2.0 Voicemail Batching** (`src/voicemail.cpp`, `src/net_ctrl.cpp`):
   - When `radio::max_bulk_plain_bytes() >= sizeof(VoicemailBatchHeader) + 2 * sizeof(VoicemailBatchItem)`, pack up to `8` ADPCM frames (`320 ms` of stored voicemail = `~1,333 B`) per `MSG_VOICEMAIL` v2.0 packet (`~8x` fewer packets).
   - Fall back seamlessly to legacy single-frame `<= 250 B` packets when on `RATE_LR_250K` or degraded links.
3. **Verification & Benchmark Script** (`test/test_core/test_main.cpp`, `monitoring/benchmark.py`):
   - Update and expand native unit tests (`pio test -e native`) covering v1/v2 framing, priority classification, backoff bounds, deterministic rate hysteresis/cooldown, and voicemail batch serialization.
   - Add `monitoring/benchmark.py` to summarize PDR, mean/p95/p99 latency, airtime duty, packet count reduction on bulk transfers, and MCU temperature from recorded `PKT_CSV` / `PKT_JSON` logs.

---

## 4. Verification Checklist
- [ ] `~/.platformio/penv/bin/pio test -e native` passes with zero warnings.
- [ ] `~/.platformio/penv/bin/pio run -e esp32s3` builds cleanly with reduced RAM/flash usage (`>100 KB` internal SRAM reclaimed vs Plan 2).
- [ ] `esp_now_get_version()` reports v2 at boot; live PTT voice stays at `40 ms` (`186 B` OTA) with zero added latency; Voicemail batches up to `8` frames (`<= 1,470 B`) on `500k`/`1M` and falls back to `<= 250 B` on `LR_250K`.
- [ ] `log csv` / `monitoring/benchmark.py` produces reproducible PDR, latency percentiles, airtime, and temperature metrics.
