# Long range: design, measurements, field test

This replaces `ESP_NOW_V2_PLAN.md`, `ESP_NOW_V2_PLAN_V3.md` and `RANGE_TEST_AND_TUNING_REPORT.md`
(in git history). Everything below matches the code on this branch; numbers marked *measured* come
from two ESP32-S3-DevKitC-1 (N16R8) boards on IDF 5.5.0.

## 1. What decides range

Range = TX power + antenna gains − path/body loss − receiver sensitivity − fade margin. The firmware
controls only two of those terms; the rest is hardware and how you carry the node.

| Lever | Setting | Effect |
| :--- | :--- | :--- |
| PHY rate | **LR 250k, fixed** (`cfg::kAdaptiveRateDefault = false`) | ~-108 dBm sensitivity vs ~-98 dBm at 1 Mbps 11b: ~10 dB, roughly 3x the free-space distance |
| TX power | **20 dBm always** (`cfg::kTxPowerBackoff = false`) | Backoff reacted too slowly when walking away |
| Voice codec | **Opus 12 kbit/s, fixed-point** (`cfg::kVoiceOpus`; ADPCM 32k fallback) | 60 B per 40 ms instead of 160 B: frame + 2 copies fit **one** packet, 24% air per talker (section 4b) |
| Voice redundancy | **Every frame rides again inside the packets 80 and 160 ms later** (`kCopyDelayFrames`, `kCopies`) | At the edge ~4% of frames never recovered, vs ~8% with one copy and ~17% with XOR parity (section 4) |
| Playout delay | **Adaptive: 80 ms on a clean link, up to 200 ms after a loss** (`JitterBuffer`) | On a loss playback waits for the copy instead of skipping, so even the first lost frame is recovered |
| Loss concealment | Opus's own concealment; pitch-synchronous repetition (`wt::Plc`) for ADPCM | Gaps keep the voice going instead of clicking to silence |
| Antenna | PCB antenna on WROOM-1 | **Biggest remaining lever**: a WROOM-1U + external 5 dBi dipole on both ends is +6–10 dB (≈2–3x distance) |
| Height / body | — | Hold the node high and away from the body (hand/body loss 10–15 dB). At 500 m the first Fresnel zone is ~4 m in radius: raising both ends helps more than any firmware change |

### Why adaptive rate is off by default
Voice is **broadcast** (no ACK, no retry), so its losses are invisible to the TX success counters the
controller uses. Before this branch both nodes climbed LR 250k -> 500k -> 1 Mbps within ~7 s on the
desk, and a peer that went quiet kept its last (good) RSSI for 120 s, so a node could stay at
1 Mbps while the peer was only reachable at LR 250k. Now:
* default is fixed LR 250k; boards with an old saved `adap=1` are migrated once at boot (NVS `cfgv`);
* if adaptive is turned on (`rate auto`), any direct link quiet for more than 3 s forces LR 250k
  (`AdaptiveRateController::kStaleMs`), and promotion needs a fresh link.

### Why voice is broadcast, not unicast
A unicast frame at LR that misses its ACK is retried by the MAC; each attempt costs ~8 ms of air, so a
weak link would stall the 40 ms voice cadence. Broadcast + in-packet copies cost a fixed, predictable
120 B per packet instead.
Control frames (ping/pong, range probes) are unicast; their app-level retries now run only while no voice
or high-priority frame is queued (`radio.cpp: send_espnow`).

## 2. Airtime (measured)

`log csv` reports send-to-`on_sent` time per frame (LR 250k, broadcast):

| Frame | OTA bytes | Median | p95 |
| :--- | ---: | ---: | ---: |
| Beacon | 44 | 4.42 ms | 4.46 ms |
| **Voice now** (`MSG_VOICE`: Opus frame + 2 copies, 184 B plain) | 204 | **9.36 ms** | – |
| Opus frame + 1 copy (intermediate step) | 144 | 7.46 ms | – |
| Voice before (`MSG_AUDIO`, 40 ms ADPCM, sent twice) | 186 | 8.77 ms | 9.16 ms |

≈32 µs per byte plus ≈3 ms per packet, so the fixed per-packet cost dominates: **fewer packets** is the
efficient way to carry redundancy. `airtime.hpp` is calibrated to these numbers (`airtime` command).
One talker now uses **23.7% of the air** (measured, 500 frames in 504 packets) instead of 44%, while
carrying every frame three times: room for three to four talkers at once, or a relay hop (2x) with two.

## 3. Bench results (20 cm apart, this branch)

| Test | Result |
| :--- | :--- |
| Rate after boot + 12 s | LR 250k, adaptive OFF (was: 1 Mbps after 7 s) |
| Ping | 12 ms RTT |
| `vtest 20` one way | 500/500 voice frames, 250 parity, 0 TX rejects |
| `vtest 15` both ways at once + `range 10` | 375/375 each way, 10/10 probes, 0 tx-fail / rx-drop |
| Opus voice on air, `vtest 20` | 504 packets for 500 frames, **23.7% duty**, 500/500 delivered, delay 80 ms |
| `simloss 20` / `simloss 30` at the receiver | **99.4% / 97.0%** delivered (one copy: 96.0% / 91.8%; ADPCM 2 packets: 95.7% / 90.0%) |
| Both nodes streaming 2 min at once, one dropping 10% + `range 20` | 99.9% / 100%, no reset, no false peer-lost alerts |
| Talk (mic → Opus) + hear yourself (loopback) + receive the other node, 70 s | 1750/1750, worst encode 27.7 ms of 40, no fallback |
| Overload (two Opus encoders on one core, not a real use case) | encodes hit 32–59 ms; both fell back to ADPCM, 100% delivered, no reset |
| Host tests | 100/100 (incl. quality bench) |

The bench proves the pipeline, not the range. Range has to be measured in the field (5).

## 4. Voice quality bench: how the redundancy and concealment were chosen

`pio test -e native -f test_quality -v` runs synthetic speech (varying pitch, vowels, unvoiced onsets,
pauses) through the real ADPCM encoder, a simulated channel in real time (random loss, and fades of
30/100/300 ms), redundancy, and concealment, and scores it against the clean decode (segmental SNR,
and log-spectral distance LSD, which follows what is heard). Fades are identical for every scheme;
3 seeds averaged. Frames still missing / LSD dB (pitch concealment):

| Scheme | Air | +Delay | random 20% | fades 100 ms 10% | **edge: fades 100 ms 20% + 5%** |
| :--- | ---: | ---: | ---: | ---: | ---: |
| none | 1.0x | 0 | 20.0% / 2.30 | 10.1% / 1.49 | 23.3% / 3.42 |
| XOR parity pairs (before) | 1.5x | 40 ms | 6.9% / 0.83 | 7.4% / 1.12 | 17.0% / 2.53 |
| parity spread D=4 | 1.5x | 160 ms | 7.1% / 0.85 | 5.3% / 0.70 | 13.9% / 2.00 |
| resend +3 frames, own packet | 2.0x | 120 ms | 3.9% / 0.45 | 2.3% / 0.31 | 6.8% / 0.93 |
| in-packet copy +3 | 1 pkt | 120 ms | 4.2% / 0.49 | 2.8% / 0.37 | 7.8% / 1.05 |
| in-packet +3 and +6 | 1 pkt | 240 ms | 1.2% / 0.14 | 0.9% / 0.10 | 3.3% / 0.41 |
| **in-packet +2 and +4 (now)** | 1 pkt | 160 ms | **0.9% / 0.12** | **1.6% / 0.23** | **4.3% / 0.57** |

* Parity pairs fail exactly where range ends: a fade takes out both frames of a pair. Re-sending each
  frame later spreads it across fades. Two in-packet copies (+2, +4) halve what one copy leaves at the
  edge and cut random 20% loss from 4.2% to 0.9%; +3/+6 is slightly better on long fades but needs
  240 ms of delay.
* Pitch concealment vs the old "repeat last 40 ms once, then silence": never worse, LSD −0.35 dB on
  average without redundancy (−0.7 dB at 30% loss).
* Delay is adaptive: 80 ms while the link is clean; the first missing frame makes playback hold until
  its copy arrives (one concealed frame, nothing skipped), and the delay stays up to 200 ms until
  10 s without loss. With ~60 ms of framing and USB, mouth-to-ear is ~140 ms clean, ~260 ms at the edge.
* Relays forward each voice frame once (whichever copy arrives first), so relaying does not double.

On the boards, `simloss N` drops N% of received packets: 20% gave 99.4% delivery, 30% gave 97.0%,
matching the model (99.1% / 97.6%).

## 4b. Codec: why Opus 12 kbit/s, and why it is safe on the ESP32-S3

**Quality.** `tools/codec_compare` runs ~128 s of real speech (the voice prompts) through ADPCM and the
same fixed-point libopus the firmware runs, with the copy +3 scheme, and scores against the original.
LSD dB (lower = closer to the original spectrum):

| Codec | B / 40 ms | clean | random 20% | fades 100 ms 10% | edge |
| :--- | ---: | ---: | ---: | ---: | ---: |
| ADPCM 32k (before) | 160 | 7.45 | 7.88 | 8.05 | 8.76 |
| Opus 8k | 40 | 6.37 | 6.82 | 7.13 | 7.92 |
| **Opus 12k (firmware)** | 60 | **5.16** | **5.69** | **5.98** | **6.85** |
| Opus 16k | 80 | 4.27 | 4.87 | 5.13 | 6.06 |

Waveform SNR is not used to compare: Opus does not reproduce the waveform, so it scores low there while
sounding fine. `codec_compare ... wav` writes 20 s listening samples to compare by ear. 12k is the
best quality whose frame + 2 copies (184 B) still fit one ESP-NOW v1 packet (230 B).

**CPU and memory, measured on the chip (`codecbench`)**:

| Opus 12k, 40 ms frame | floating-point build | **fixed-point build (used)** |
| :--- | ---: | ---: |
| encode, average / worst | 38 / 47 ms (too slow) | **11 / 14 ms** |
| decode | 1.7 ms | 1.6 ms |
| task stack needed | 19 KB (crashed an 8 KB task) | **~4 KB** |

Internal RAM is the scarce resource (~53 KB free, largest block 31 KB; the 16 MB flash and 8 MB PSRAM
are not internal RAM). So all Opus state and scratch memory is in **PSRAM only** (sdkconfig.defaults):
1 encoder + 5 decoders + per-task scratch ≈ 0.5 MB of the 8 MB.

**Robustness rules (`src/voice_codec.hpp`, `src/audio.cpp`)**
* Every encoder/decoder is created once at boot, and each audio task runs one warm-up encode/decode
  so Opus's per-task scratch memory is allocated then: nothing is allocated while talking.
* No Opus (no PSRAM, out of memory): the node sends ADPCM and still decodes ADPCM from others.
* Too slow (10 frames in a row over 30 ms): ADPCM for the rest of that over, Opus again next over.
  ADPCM frames carry their own decoder state, so switching mid-over is clean.
* A frame that fails to decode is concealed, never played as noise.
* Decoding runs outside the lock the radio task needs (the jitter buffer hands out coded frames).
* Older firmware ignores `MSG_VOICE` (new type); this firmware still plays older nodes' `MSG_AUDIO`.

**Two pre-existing bugs found by the long tests and fixed**
* Peer age wrapped: the radio task stamps a packet a moment after another task read the clock, and the
  unsigned `now - last_ms` became ~49 days. Live peers looked lost (27 false "peer lost" alerts in 70 s
  of voice) and could be pruned. Now `wt::age_ms()` clamps at 0 everywhere a radio timestamp is aged.
* A listener sent no beacons for as long as voice played, so after ~20 s the talker showed it OFFLINE.
  Listeners now beacon every 5 s while receiving (~0.1% air); only a node actually sending skips it.

## 5. Next steps, in order of expected gain

1. **Hardware**: WROOM-1U modules + external antennas, enclosure that keeps hands off the antenna.
2. **Field-measure the edge** with `vtest`/`vstat` and `sig` (SNR) (6), and record RSSI, SNR and delivery
   at each distance. Check `sig` with the headset plugged in and out: a higher noise floor with it in
   means the USB headset is deafening the receiver.
3. **Copy spacing from field data**: if fades longer than ~160 ms dominate, +3/+6 (240 ms delay) is
   the next step; it is one constant (`kCopyDelayFrames`) and the bench already has it.
4. **Regulatory**: `cfg::kCountryCode` is `JP` (channels 1–14). Set it to where the radios are used
   (e.g. `ID` for Indonesia: channels 1–13) and keep channel 13 only if it is allowed and quiet there.

## 6. Field test procedure

Two nodes, one laptop or two (115200 baud on the UART port; `terminal.py` drives both).

1. Both: `s` – check `rate LR 250k ... (Adaptive: OFF)` and `tx-power 80 (20.00 dBm)`.
2. Receiver: `vstat reset`. Sender: `vtest 30`.
3. Receiver after 30 s: `vstat` – prints expected / received (and how many only via the late copy) /
   lost and the longest gap. Then `sig` for RSSI and SNR. Repeat at each distance.
4. Treat ~90% delivery as the usable edge: concealment hides short gaps, longer ones are heard.
5. `walk` gives an audible signal-zone tone every second for walking the edge without a laptop.
6. With a third node, `repeater on` on a high middle point; `s` shows peers as `relay`.

Record: distance, line of sight or not, height of both nodes, RSSI, SNR, delivery, longest gap.
