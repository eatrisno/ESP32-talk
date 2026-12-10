# ESP32-S3 Mesh Walkie-Talkie

Hands-free group voice over ESP-NOW. Plug a USB-C headset into an ESP32-S3 and every node in range joins
one conversation automatically, with no pairing, no router and no internet. Nodes out of direct range are
reached through the others (mesh relay, up to 2 hops).

```
  Node A ◄──────────► Node B ◄──────────► Node C
   (headset)            (headset)           (headset)
        A and C cannot hear each other: B relays.
        All three hear each other, up to 4 talkers mixed at once.
```

## What it does

| | |
|---|---|
| Conference | Every node on the same channel and key hears every talker. Up to 4 voices are mixed at once. |
| Mesh | Each node rebroadcasts new packets once (ttl 3). A node skips its relay if a neighbour already sent it. |
| Headset | Any USB Audio Class 1.0 headset. It picks the best format the headset offers (48/44.1/32/16 kHz…, mono or stereo, 16/24/32-bit, any container size) and starts exactly that alternate setting. Asynchronous headsets (own DAC clock) are fed at the rate they report, so they do not drift or click. |
| Headset buttons | Play/Pause and Mute on the headset act the same as the BOOT button. A latching Hook / Phone-mute control toggles the mic on every change. Vol+ and Vol- change volume. |
| Voice | 8 kHz, Opus 12 kbit/s (fixed-point; IMA-ADPCM 32 kbit/s fallback), 40 ms frames. Each packet carries the new frame and copies of the frames 80 and 160 ms older, so every frame goes out three times in one packet per 40 ms; one talker uses ~24% of the air. Playout delay adapts: 80 ms on a clean link, up to 200 ms after a loss. Mic has a DC filter, automatic gain (adapts only on speech, so hiss between words is not pumped up) and a voice gate that learns the room noise, so silence is not sent. Talkers are summed in float and soft-limited once, so several loud voices compress instead of clipping. |
| Losses | A frame lost on air usually still arrives as the copy in a later packet. One that never arrives is concealed (Opus's own concealment, or pitch repetition for ADPCM). |
| Security | AES-128-CCM on every frame (encryption and authentication). Replay protection per sender, kept for 10 minutes after the sender goes quiet. |

## Hardware

* ESP32-S3 board with native USB and at least 4 MB flash (built for ESP32-S3-DevKitC-1; the image is
  4 MB so it also runs on 8 and 16 MB modules). Not yet run on hardware, see Testing.
* USB-C headset (digital, UAC 1.0), connected to the native USB port (GPIO 19/20). The headset must get
  5 V on VBUS: use an OTG adapter with power, or wire 5 V to the port.
* Console/flashing goes through the other USB port (UART bridge).

| Pin | Use | Notes |
|---|---|---|
| GPIO 0 | BOOT button | Menu, ping, SOS, pairing (see below) |
| GPIO 4 | External talk button | Optional, to GND. With gloves this is the button to have: a large one. |
| GPIO 1 / 2 | Volume up / down | Optional, to GND |
| GPIO 48 | WS2812 LED | DevKitC v1.1 uses GPIO 38. Change `cfg::kPinLed` in `src/config.hpp` |
| GPIO 19 / 20 | USB D- / D+ | Headset |

## Using it

| Action | Result |
|---|---|
| Talk button (headset, or the external button on GPIO 4) | Hands-free mode: click = mic on/off. PTT mode: talk while held (GPIO 4) or click on/off (headset). |
| 1 click on BOOT | Opens the voice menu on "Replay" (about half a second after the click: the node waits to see whether more clicks follow) |
| 2 quick clicks on BOOT | Ping: one high note for every node that answers, a low falling pair if none does. Also a marker in the flight recorder: "look at what happened here". |
| 3 quick clicks on BOOT | Pairing |
| 5 quick clicks on BOOT | SOS. An alarm sounds for 3 s first; any button press in that time calls it off. |
| Hold BOOT for 2.5 s | SOS, the same way |
| In the menu: click BOOT / headset Vol +/- | Next item / previous, next item. Quick clicks in the menu only move through it. |
| In the menu: hold BOOT for 0.8 s | Select (at once, no need to release) |
| In the menu: select "Back" / "Exit", or the talk button | Back (up one level; closes the menu at the top). The menu also closes after 60 s. |
| 5 quick clicks on the talk button | SOS at once |
| Vol +/- (pins or headset) | ±10 %, saved |
| Menu > Lock (one step back from Replay) | Locks the buttons against gloves and pockets: clicks on BOOT are ignored ("Locked" is spoken). Talk, volume and the 2.5 s SOS hold still work. |
| Locked: hold BOOT for 0.8 s | Unlock ("Unlocked"). A restart also unlocks. |
| Three low notes at start-up | The previous run ended in a crash (panic, watchdog, brownout): see `s` and `flog` on the console |
| The three low notes twice at start-up | Safe mode: three crashes in a row. Radio and voice only: no relaying, menu, walk mode or flight recorder. A power cycle, or two minutes without a crash followed by any restart, returns to normal. |
| Rising two notes / falling two notes | A node came (back) into range / dropped out of range (not heard for 15 s). The falling pair twice: nobody is left in range. |
| Two short low notes when you press talk | Somebody else is talking. You are still sent, but they may not hear you. |

With the mic on, audio is only sent while you speak (voice gate, 400 ms hangover). After 60 s of sending
without a pause the mic closes (two warning beeps 10 s before); an SOS is exempt.

Menu: Replay, Voice note (Record, Inbox, Delete all, Back), Radar, Walk mode, Pair (Pair / add node, Delete
all pairings, Back), Config (prompt volume, repeater on/off, Back), Lock, Exit. Every level ends in a spoken
"Back" ("Exit" at the top), so the BOOT button alone always gets out.

### Flight recorder

Each node keeps a log in flash of what its links, voice delivery and health looked like: one line a
second while voice is on the air, one every 10 s otherwise, plus events (node in or out of range, mic
time-out, headset unplugged, codec fallback, SOS, ping marker, resets). It holds about 55,000 lines and
overwrites the oldest. At home, on the console:

```
flog          print everything as CSV (boot number, uptime, then the fields named in the first lines)
flog stat     how much is stored
flog clear
rstat         ask every node in range for its health counters (resets, RAM, voice loss, log size)
```

Flash is written only in pauses, so the seconds just before a crash in the middle of an over are missing
from the log; the reset itself and everything up to the last pause are there.

| LED | Meaning |
|---|---|
| Blue | No headset speaker (also the colour at boot) |
| Off | Ready, mic muted |
| Amber | Mic on, waiting for speech |
| Red | Sending your voice |
| Green | Playing someone else |
| White | Loopback test |
| Cyan flash | Answered a ping |
| Red, not changing | Radio or settings storage failed at boot: the node is halted (see the console log) |

## Build and flash

Needs [PlatformIO](https://platformio.org/). The first build downloads ESP-IDF and the USB components.

```bash
# set your own network key once, the same on every node (32 hex characters)
cp secrets.ini.example secrets.ini      # git ignores secrets.ini
openssl rand -hex 16                    # put the result in secrets.ini
pio run -e esp32s3 -t upload -t monitor
```

Without a key in `secrets.ini` the build uses a public default key, so anyone running this firmware can listen.
The build prints a warning and the device logs one at every boot when that happens. Pairing only selects
which nodes are listened to; the key is what keeps others out, so keep it out of git.

Set `WT_COUNTRY` in `platformio.ini` to the country the radios are used in. Channels are limited to 1–13.

### After a reset in the field

The console command `s` shows why the node last booted, how many times it has reset by itself (panic,
watchdog, brownout) and whether a core dump of the last panic is stored. To read the dump:

```bash
esptool.py read_flash 0x3E0000 0x20000 core.bin
esp-coredump info_corefile -t raw -c core.bin .pio/build/esp32s3/firmware.elf   # pip install esp-coredump
```

Every node must run this firmware: the packet format (v3) does not work with the old 2.x Arduino firmware.

## Console (115200 baud)

```
t         mic on/off                 s         status, peers, counters
+ / -     volume                     ch N      channel 1..13 (same on all nodes, saved)
p         ping                       name X    node name, up to 11 chars (saved)
loop      hear yourself through the codec (headset check, no second node needed)
selftest  check the headset streams and the audio path, prints PASS/FAIL
range N   N unicast probes, RSSI both ways   sig       peer signal strength
vtest S   stream test voice for S seconds    vstat     voice frames received, delivery %
simloss N bench: drop N% of received packets  codecbench  time the codec on this chip
walk      audible signal-zone tone each 1 s  rate X    PHY: 250k (default), 500k, 1m, auto
log csv   per-packet log (airtime, RSSI)     repeater  forward everything (range extender)
reboot    restart                    anything else prints this list (h)
```

Range design, measured airtime and the field test procedure: [RANGE.md](RANGE.md).

## Testing

```bash
pio test -e native     # 100 host tests (core + driver + voice-quality bench), no hardware
pio test -e native -f test_quality -v   # prints the redundancy table (RANGE.md section 4)
# codec comparison on real speech, ADPCM vs Opus (RANGE.md section 4b); needs one firmware build first
cmake -S tools/codec_compare -B /tmp/cc && cmake --build /tmp/cc -j && /tmp/cc/codec_compare assets/audio
```

The host tests run the same code as the firmware. A 1 kHz tone goes from the mic rate through 8 kHz, ADPCM,
the packet format and the jitter buffer to the speaker rate. The test checks its level and SNR for every pair
of common headset rates, and with packet loss. They also cover format selection for headsets without 48 kHz,
stereo-mic handling (including no level flutter), out-of-order and duplicate frames, resync after a long
gap, a slow sender losing no frames, latency draining back after a stall, click-free loss concealment, the
replay window (including after a peer was pruned or evicted, and with more than 8 nodes), the 3-node relay
path, HID descriptors from four headset layouts with buttons across report ids, button debounce and long
press, the voice gate (sustained sound, boot hiss, fan noise), AGC not pumping hiss, and mixing two loud
talkers. The driver tests cover rate feedback from a fast and a slow DAC over 10 minutes, bad feedback
values, both feedback formats, packet size limits, feedback endpoint detection, and picking the right
alternate setting for 24-bit in 3 vs 4 bytes. Each of these was checked to fail on the code before its fix. The tests also pass under
AddressSanitizer and UBSan.

Not covered by any test: the ESP-IDF layer in `src/` (USB host, ESP-NOW, tasks, LED) is only checked by the
compiler. On a device:

1. `selftest`: the headset's mic and speaker streams are up, the mic delivers at its rate and is not digital
   silence, and a 1 kHz tone through the software voice path at the headset's rates comes out above 18 dB
   SNR. It does not prove the sound is clean in your ear: step 2 does.
2. `loop`, then speak: you hear yourself about 0.2 s later. This checks mic and speaker by ear.
3. Two nodes in one room: talk both ways, `s` on each shows the other as `direct`. With an asynchronous
   headset, `s` also shows `speaker clock 48000.xxx Hz (async, N feedback updates)` and N keeps rising.
4. Three nodes, A and C out of range of each other: `s` on A shows C as `relay`, and A and C hear each other.

If a headset fails, the boot log lists every format it offers (`usb: mic alt 1: ...`). Include that log in a
bug report.

## Layout

```
lib/wt_core/src/   hardware-free core, built for both the ESP32 and the host tests
  dsp           resampler, filters, AGC, limiter, feedback tones
  adpcm         IMA-ADPCM codec (fallback, voicemail)
  format        pick a USB stream format, PCM <-> mono
  jitter        per-talker jitter buffer of coded frames, drift control
  voice_decoder coded frame -> PCM for one stream (Opus via the firmware, ADPCM, concealment)
  protocol      wire format, replay window
  mesh          peer table, relay queue
  hid_buttons   HID report descriptor parser
  button        debounce, click, long press
  voice_gate    voice detection, pipeline self-test
  voice_link    voice sender (frame + copies 2 and 4 back, one packet), delivery statistics
  plc           pitch-synchronous packet-loss concealment
  rate_ctrl     PHY rate controller (off by default), airtime model (airtime.hpp)
components/usb_host_uac/  Espressif UAC host driver 1.5.0 + local patches (PATCHES.md)
src/               ESP-IDF firmware
  usb_headset   USB host: UAC mic + speaker, HID buttons
  audio         mic task, speaker task, mixer (decodes outside the radio's lock)
  voice_codec   Opus encoder/decoder, ADPCM fallback, overload guard
  codec_bench   codecbench command (Opus timing on the chip)
  radio         ESP-NOW, AES-CCM, priority TX queues, relay
  net_ctrl      packet router, beacons, group config, rate control
  voice_test    vtest / vstat field test
  led, config, main (buttons, beacons, console)
test/test_core/    host tests for the core
test/test_uac/     host tests for the driver patches (rate feedback, alt selection)
test/test_quality/ voice-quality bench: loss channels x redundancy x concealment
tools/codec_compare/ ADPCM vs Opus on real speech (host build of the firmware's libopus)
```

## Protocol (v3)

16-byte header `'W' ver type ttl sender[4] session[4] seq[4]`, then the AES-128-CCM ciphertext and a
4-byte tag. The header with ttl zeroed is authenticated; receivers clamp ttl to 3, so a rebroadcast with a
higher ttl cannot travel further than 2 relays. The nonce is `sender|session|seq`. `session` is a boot counter
in NVS that starts at a random value in [2^30, 2^31) after a flash erase, and the radio stays off if the new
value cannot be stored, so a nonce is not reused. Not compatible with firmware 2.x.

Live voice is `MSG_VOICE` (type 20): `voice_id frame_no info frame [copy] [copy]`, where `info` holds
the codec, the number of copies and their spacing in frames (see `protocol.hpp`). Nodes on the previous v3 firmware ignore it (they
send `MSG_AUDIO`, which this firmware still plays), so update every node.

## Limits

* The ESP-IDF layer in `src/` is tested on two boards (see RANGE.md), not by host tests.
* One shared key per group. A node that leaks the key lets anyone join. Use your own key and keep it out
  of the repo.
* 4 simultaneous talkers. A fifth is dropped until one stops. Peer list holds 8 nodes; larger groups still
  work but the status list only shows 8.
* A sender silent for over 10 minutes is forgotten: one old frame of it could then be replayed once.
* Two nodes whose MACs share the last 4 bytes collide (one ignores the other). Rare; not detected.
* The USB audio driver is a patched copy of Espressif's `usb_host_uac` 1.5.0 in `components/usb_host_uac`
  (rate feedback, exact alternate setting). See `PATCHES.md` there before updating it.
* No OTA update. Flash over USB. (The second app slot is now the flight recorder.)
* UAC 2.0-only headsets are not supported (the ESP-IDF UAC host driver is UAC 1.0). Most USB-C headsets
  are UAC 1.0.
* Range: Espressif LR 250 kbit/s at 20 dBm, fixed by default. Each voice frame is sent three times
  (inside the packets 80 and 160 ms later): one talker uses ~24% of the air (measured). Playout delay
  80–200 ms (adaptive). Field range is not measured yet: see RANGE.md. Check the transmit power
  and channel rules where you use it (`cfg::kTxPowerQdBm`, `cfg::kCountryCode`).
