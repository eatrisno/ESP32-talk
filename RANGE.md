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
| Voice redundancy | **Every frame resent 3 frames (120 ms) later** (`cfg::kVoiceRedundancy`) | At the edge ~7% of frames missing instead of ~17% with XOR parity (section 4) |
| Loss concealment | Pitch-synchronous repetition (`wt::Plc`, after G.711 App. I) | Gaps keep the voice's pitch instead of warbling, fade over 80 ms |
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
A unicast frame at LR that misses its ACK is retried by the MAC; each attempt costs ~9 ms of air, so a
weak link would stall the 40 ms voice cadence. Broadcast + parity spends a fixed, predictable 50% extra.
Control frames (ping/pong, range probes) are unicast; their app-level retries now run only while no voice
or high-priority frame is queued (`radio.cpp: send_espnow`).

## 2. Airtime (measured)

`log csv` reports send-to-`on_sent` time per frame (LR 250k, broadcast):

| Frame | OTA bytes | Median | p95 |
| :--- | ---: | ---: | ---: |
| Beacon | 44 | 4.42 ms | 4.46 ms |
| Voice (`MSG_AUDIO`, 40 ms ADPCM) | 186 | 8.77 ms | 9.16 ms |
| Parity (`MSG_AUDIO_FEC`) | 191 | 8.87 ms | 9.13 ms |

≈32 µs per byte plus ≈3.1 ms per packet. `airtime.hpp` is calibrated to these numbers. With the
resend scheme each frame is sent twice: one talker uses **44% of the air** (measured), two talking at
once ~88% (measured working: 100% delivery both ways). Push-to-talk normally has one talker.

## 3. Bench results (20 cm apart, this branch)

| Test | Result |
| :--- | :--- |
| Rate after boot + 12 s | LR 250k, adaptive OFF (was: 1 Mbps after 7 s) |
| Ping | 12 ms RTT |
| `vtest 20` one way | 500/500 voice frames, 250 parity, 0 TX rejects |
| `vtest 15` both ways at once + `range 10` | 375/375 each way, 10/10 probes, 0 tx-fail / rx-drop |
| Resend scheme on air | 1000 packets per 500 frames, 44% duty, 100% delivered |
| `simloss 20` / `simloss 30` at the receiver | 95.7% / 90.0% delivered (copies filled ~17% of frames) |
| Two-way at once (88% air) + `range 10` | 100% both ways (1 collision each way filled by its copy), 10/10 |
| Host tests | 96/96 (incl. quality bench) |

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
| **resend +3 frames (now)** | 2.0x | 120 ms | 3.9% / 0.45 | 2.3% / 0.31 | **6.8% / 0.93** |
| resend +4 frames | 2.0x | 160 ms | 3.7% / 0.36 | 1.9% / 0.21 | 6.7% / 0.86 |

* Parity pairs fail exactly where range ends: a fade takes out both frames of a pair. Re-sending each
  frame 120 ms later spreads it across fades. +3 is as good as +4 at the edge with 40 ms less delay.
* Pitch concealment vs the old "repeat last 40 ms once, then silence": never worse, LSD −0.35 dB on
  average without redundancy (−0.7 dB at 30% loss).
* Cost: the receiver buffers 4 frames (160 ms) instead of 2 so a copy arrives before its turn; with
  ~60 ms of framing and USB, mouth-to-ear is ~220 ms, normal for digital push-to-talk radios.
* Relays forward each voice frame once (whichever copy arrives first), so relaying does not double.

On the boards, `simloss N` drops N% of received packets: 20% gave 95.7% delivery, 30% gave 90.0%,
matching the model (96% / 91%).

## 5. Next steps, in order of expected gain

1. **Hardware**: WROOM-1U modules + external antennas, enclosure that keeps hands off the antenna.
2. **Field-measure the edge** with `vtest`/`vstat` and `sig` (SNR) (6), and record RSSI, SNR and delivery
   at each distance. Check `sig` with the headset plugged in and out: a higher noise floor with it in
   means the USB headset is deafening the receiver.
3. **Low-bitrate codec** (e.g. Codec2) only if the field data shows the link, not fades, is the limit:
   smaller packets survive a weaker signal slightly better and free air for more redundancy.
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

Record: distance, line of sight or not, height of both nodes, RSSI, delivery raw/after parity, longest gap.
