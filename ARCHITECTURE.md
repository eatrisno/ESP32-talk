# Architecture Overview

ESP32-S3 mesh walkie-talkie using ESP-IDF + FreeRTOS, USB Audio Class (UAC) + HID headset, and AES-128-CCM authenticated ESP-NOW.

## Directory & Module Map

### Pure Portable Core (`lib/wt_core/src/`)
Host-testable C++17 (no ESP-IDF or FreeRTOS dependencies):
- `adpcm.hpp/.cpp` — IMA ADPCM 32 kbps codec (160 B / 40 ms frame): fallback and voicemail
- `dsp.hpp/.cpp` — `Resampler` (with precomputed `inv_out_`), `Biquad`, `LowPass8`, `DcBlocker`, `Agc`, `soft_limit`, `ToneQueue`
- `jitter.hpp/.cpp` — Per-talker `JitterBuffer` of coded frames, any codec (adaptive delay: 80 ms clean, up to 200 ms after a loss, holding for a frame's copy instead of skipping it); `next()` hands out the due frame or "missing"
- `voice_decoder.hpp/.cpp` — `FrameDecoder`: coded frame -> PCM for one stream (Opus through `OpusBackend`, ADPCM, concealment); never fails
- `voice_gate.hpp/.cpp` — Adaptive noise-floor `VoiceGate` + `pipeline_selftest`
- `protocol.hpp/.cpp` — Wire packet headers, CCM nonce/AAD, `ReplayWindow`, payload serializers
- `mesh.hpp/.cpp` — `PeerTable` (LRU + pinned paired peers) & `RelayQueue`
- `format.hpp/.cpp` — USB audio format selection & PCM-to-mono/mono-to-PCM converters
- `button.hpp/.cpp`, `hid_buttons.hpp/.cpp` — Debounced GPIO button & USB HID report parser
- `range_test.hpp` — Range test statistics & link margin helpers
- `voice_link.hpp/.cpp` — `VoiceSender` (one `MSG_VOICE` packet per frame: frame + copies of the frames 2 and 4 back) & `StreamStats` (voice delivery accounting)
- `plc.hpp/.cpp` — `Plc`: pitch-synchronous loss concealment (ADPCM streams)
- `phone_link.hpp/.cpp` — Bluetooth wire format to the phone app (commands, events, ADPCM audio frames), `MemberTable` (the people announced by other nodes: name, last GPS fix, SOS), `TextLog` (repeat filter and the last messages, read by each phone through its own cursor), `MicBuffer` (bursty phone audio -> steady 10 ms stream)
- `rate_ctrl.hpp/.cpp`, `airtime.hpp` — PHY rate controller (off by default, stale-link fallback) & measured airtime model

### Firmware Application (`src/`)
- `main.cpp` (~95 lines) — Composition root: `app_main()` initialization + 10 ms `tick(now)` loop
- `config.hpp` — Hardware pins, radio defaults (Ch 13, 20 dBm, LR 250k), network key
- `audio.hpp/.cpp` — `mic_task` & `spk_task` (Core 1), mixer; frames are taken from the jitter buffers under `s_mtx` and decoded outside it
- `voice_codec.hpp/.cpp` — Opus 12k encoder/decoder (allocated once at boot, PSRAM), ADPCM fallback, overload guard
- `codec_bench.hpp/.cpp` — `codecbench` console command
- `radio.hpp/.cpp` — ESP-NOW transport, AES-128-CCM seal/open, broadcast audio, selective flood relay
- `usb_headset.hpp/.cpp` — USB Host UAC audio streams + HID headset buttons
- `net_ctrl.hpp/.cpp` — PTT/VOX state, adaptive PHY rate, adaptive beacons, `on_rx()` packet router
- `input.hpp/.cpp` — Physical GPIO + USB HID button dispatch + GPIO 4 momentary PTT
- `board_io.hpp/.cpp` — NVS persistence (deferred 2 s commit), node name, ADC voltage, temp sensor, LED
- `pairing.hpp/.cpp` — 2–5 node static group pairing & Zero-Scan whitelist
- `range_walk.hpp/.cpp` — 1 Hz Walk Mode acoustic probe + interactive `range` test
- `voice_test.hpp/.cpp` — `vtest` synthetic voice stream + `vstat` receive statistics (field range test)
- `ble_link.hpp/.cpp` — NimBLE peripheral for the phone app (`ios/`): GATT service for up to three phones (each one member of the group), LE Secure Connections bonding with a pairing window, one phone at a time as the microphone and all of them as speakers for `audio.cpp` when no USB headset streams (the others on the node also hear the talker), `MSG_MEMBER` announcements and table, `MSG_TEXT`, state/peer/member events to each phone. Stubs without `CONFIG_BT_NIMBLE_ENABLED`
- `distress.hpp/.cpp` — Emergency SOS beacon & alert chimes
- `voicemail.hpp/.cpp` — 10 s voice note recording, outbox auto-flush, 3-slot inbox playback
- `menu.hpp/.cpp` — Voice-prompted settings menu (BOOT button)
- `console.hpp/.cpp` — UART interactive CLI (`s`, `telem`, `sig`, `selftest`, `rate`, `codec`, etc.)
- `led.hpp/.cpp`, `voice_prompts.hpp/.cpp` — WS2812 status LED & embedded 8 kHz voice prompts

## FreeRTOS Tasks, Cores & Stack Sizes

| Task | Core | Priority | Stack (B) | Role |
| :--- | :--- | :--- | :--- | :--- |
| `mic` | 1 | 8 | 10240 | USB mic read, resample, HPF/DC/AGC, Opus encode (~11 ms per 40 ms frame) |
| `spk` | 1 | 9 | 8192 | Jitter buffer next, Opus decode (~1.7 ms per talker), mix, tones/prompts, resample, USB spk write |
| `radio` | 0 | 7 | 12288 | ESP-NOW RX decrypt/dispatch, TX encrypt/broadcast, flood relay |
| `usb_lib` | 0 | 10 | 4096 | `usb_host_lib_handle_events` |
| `uac_host` | 0 | 9 | 4096 | UAC isochronous USB transfers |
| `usb_ev` | 0 | 6 | 6144 | UAC/HID open, close, error recovery |
| `hid_host` | 0 | 5 | 4096 | USB HID interrupt reports |
| `nimble_host` | 0 | (IDF) | 6144 | BLE host: phone commands, phone mic frames (ADPCM decode into `MicBuffer`) |
| `console` | 0 | 3 | 8192 | UART CLI input & status printing |
| `vm_send` / `vm_play` | any | 4 | 4096 | Transient voicemail TX / inbox playback workers |
| `vtest` | 1 | 8 | 8192 | Transient: `vtest` generator (own Opus encoder) |

Opus scratch memory is per task and in PSRAM (`CONFIG_OPUS_PSEUDOSTACK_PSRAM_ONLY`); task stacks only
need ~4 KB for it. Stack high-water marks are in `s`.

## Mutex Lock Ordering (Never Reverse)
1. `audio.cpp`: `s_mtx` is a leaf lock (tones, prompts, talkers, loopback).
2. `radio.cpp`: `s_peers_mtx` is a leaf lock (never call `audio::` or `net_ctrl` locks inside `peers_lock()`).
3. `board_io.cpp` / `net_ctrl.cpp`: leaf locks (`s_mtx`) around NVS/name/ping state only.
4. `ble_link.cpp`: `s_mic_mtx` and `s_mtx` are leaf locks, never held together; `radio::peers_lock()` is taken and released before `s_mtx`, never inside it. No `audio::`, `net_ctrl::` or `distress::` call is made while holding either.

## Build & Test
- **Host unit tests (no hardware needed)**:
  ```bash
  pio test -e native
  ```
- **ESP32-S3 firmware build**:
  ```bash
  pio run -e esp32s3
  ```
  *(Note: ESP-IDF CMake rejects spaces in the workspace path; if your path contains spaces, build through a space-free symlink.)*
