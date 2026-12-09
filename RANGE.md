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
| Voice loss recovery | XOR parity on every frame pair (`cfg::kUseFEC`) | Any single lost frame of a pair is rebuilt; +50% airtime |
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

≈32 µs per byte plus ≈3.1 ms per packet. One talker uses **~33% of the air**; two at once ~66%. The fixed
per-packet cost means **fewer, larger packets** are the efficient way to add redundancy at LR (see 4).
`airtime.hpp` is calibrated to these numbers.

## 3. Bench results (20 cm apart, this branch)

| Test | Result |
| :--- | :--- |
| Rate after boot + 12 s | LR 250k, adaptive OFF (was: 1 Mbps after 7 s) |
| Ping | 12 ms RTT |
| `vtest 20` one way | 500/500 voice frames, 250 parity, 0 TX rejects |
| `vtest 15` both ways at once + `range 10` | 375/375 each way, 10/10 probes, 0 tx-fail / rx-drop |
| Host tests | 89/89 |

The bench proves the pipeline, not the range. Range has to be measured in the field (5).

## 4. Next steps, in order of expected gain

1. **Hardware**: WROOM-1U modules + external antennas, enclosure that keeps hands off the antenna.
2. **Field-measure the edge** with `vtest`/`vstat` (5) and record RSSI vs delivery at each distance.
3. **Redundancy inside the packet** if the field data shows lone losses dominate: carry the previous frame
   in each packet (needs ESP-NOW v2 >250 B frames or a lower-rate codec, e.g. 3-bit ADPCM) instead of
   separate parity packets; saves the ~3 ms per-packet overhead. Decide on measured data, not before.
4. **Regulatory**: `cfg::kCountryCode` is `JP` (channels 1–14). Set it to where the radios are used
   (e.g. `ID` for Indonesia: channels 1–13) and keep channel 13 only if it is allowed and quiet there.

## 5. Field test procedure

Two nodes, one laptop or two (115200 baud on the UART port; `terminal.py` drives both).

1. Both: `s` – check `rate LR 250k ... (Adaptive: OFF)` and `tx-power 80 (20.00 dBm)`.
2. Receiver: `vstat reset`. Sender: `vtest 30`.
3. Receiver after 30 s: `vstat` – prints expected / received / parity-recovered / lost and the longest gap.
   Then `sig` for RSSI. Repeat at each distance.
4. Speech stays intelligible down to roughly 90–95% delivery after parity with gaps ≤ 2 frames (80 ms);
   below that you hear dropouts. Treat this as the usable edge.
5. `walk` gives an audible signal-zone tone every second for walking the edge without a laptop.
6. With a third node, `repeater on` on a high middle point; `s` shows peers as `relay`.

Record: distance, line of sight or not, height of both nodes, RSSI, delivery raw/after parity, longest gap.
