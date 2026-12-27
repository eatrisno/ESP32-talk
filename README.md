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

## Phone app (new, untested on hardware)

`ios/` holds an iPhone app. A phone links to a node over Bluetooth LE and becomes its screen, GPS
and, when no USB headset is plugged in, its microphone and speaker. Up to three phones can share
one node; each phone is its own member of the group, with its own name, position, SOS and messages:

```
phone --Bluetooth LE--> node --ESP-NOW long range--> node --Bluetooth LE--> phone
```

| | |
|---|---|
| Walkie-talkie | Hold-to-talk button in the app. Voice goes phone -> node as ADPCM, the node sends it on air as Opus like headset voice; the phone hears the node's mix of all talkers, beeps and prompts. |
| Shared node | Phones on the same node take turns on its microphone (the others see "someone on your node is talking"), hear each other through the node, and get each other's messages. To everyone else they are separate people who happen to share a radio. |
| Find | The node announces each of its members every 5 s (`MSG_MEMBER`: name, GPS fix, compass heading). The app shows an arrow, distance and position age per person, and the radio signal strength for nodes without a phone. |
| Text | Type a message in the app; it goes to every node in range (`MSG_TEXT`, up to 160 bytes, sent three times) and shows on their phones. A node whose phone is away beeps twice and keeps the last 8 messages for it. |
| Emergency | The app's SOS button switches the node's SOS on (same as 5 clicks on the headset button) under that person's name: alert on every node, their microphone open, their position every 2 s. If the phone drops off while the SOS is on, the node keeps announcing the last position. A teammate's SOS raises a notification on the phone and shows the arrow to them. Optional fall detection on the phone starts the same SOS after a 30 s countdown. |

Build and use: [ios/README.md](ios/README.md). On the firmware side, after pulling this change run
`pio run -t fullclean` and delete the generated `sdkconfig.esp32s3` once, so the new Bluetooth
settings in `sdkconfig.defaults` and the new source files are picked up. The link is encrypted (LE Secure Connections,
bonded). The first phone bonds straight away; later ones only for 2 minutes after three quick BOOT
clicks or `ble pair` (several phones can pair in one window). Pairing is "Just Works" (the node has no screen), so someone next to you could
pair during that window; outside it a new phone is refused.

## Hardware

* ESP32-S3 board with native USB and at least 4 MB flash (built for ESP32-S3-DevKitC-1; the image is
  4 MB so it also runs on 8 and 16 MB modules). Not yet run on hardware, see Testing.
* USB-C headset (digital, UAC 1.0), connected to the native USB port (GPIO 19/20). The headset must get
  5 V on VBUS: use an OTG adapter with power, or wire 5 V to the port.
* Console/flashing goes through the other USB port (UART bridge).

| Pin | Use | Notes |
|---|---|---|
| GPIO 0 | BOOT button | Talk on/off, long press = ping |
| GPIO 4 | External talk button | Optional, to GND |
| GPIO 1 / 2 | Volume up / down | Optional, to GND |
| GPIO 48 | WS2812 LED | DevKitC v1.1 uses GPIO 38. Change `cfg::kPinLed` in `src/config.hpp` |
| GPIO 19 / 20 | USB D- / D+ | Headset |

## Using it

| Action | Result |
|---|---|
| Click BOOT, the external button or the headset button | Mic on/off. Rising chime = on, falling chime = off. Same chime and LED for every button. |
| Long press (1.5 s) | Ping all nodes, results on the console |
| Vol +/- (pins or headset) | ±10 %, saved. A higher beep means louder. A beep at the limit means it can't go further. |
| Another node turns its mic on/off | Short high/low beep |
| Headset plugged in | Rising chime once the speaker is ready |
| You send a ping | Short high beep (1800 Hz) |

With the mic on, audio is only sent while you speak (voice gate, 400 ms hangover). The mic turns itself off
after 2 minutes open.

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
ble       phone link status          ble pair  let a new phone bond (2 min)
ble forget  delete all phone bonds
reboot    restart                    anything else prints this list (h)
```

Range design, measured airtime and the field test procedure: [RANGE.md](RANGE.md).

## Testing

```bash
pio test -e native     # 110 host tests (core + driver + voice-quality bench), no hardware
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
  phone_link    Bluetooth wire format to the phone app, position table, phone mic buffer
  rate_ctrl     PHY rate controller (off by default), airtime model (airtime.hpp)
components/usb_host_uac/  Espressif UAC host driver 1.5.0 + local patches (PATCHES.md)
src/               ESP-IDF firmware
  usb_headset   USB host: UAC mic + speaker, HID buttons
  audio         mic task, speaker task, mixer (decodes outside the radio's lock)
  voice_codec   Opus encoder/decoder, ADPCM fallback, overload guard
  codec_bench   codecbench command (Opus timing on the chip)
  radio         ESP-NOW, AES-CCM, priority TX queues, relay
  net_ctrl      packet router, beacons, group config, rate control
  ble_link      Bluetooth LE (NimBLE) link to the phone app: GATT service, bonding, phone audio
  voice_test    vtest / vstat field test
  led, config, main (buttons, beacons, console)
ios/               iPhone app (SwiftUI) and TalkCore, its hardware-free Swift package with tests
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

`MSG_MEMBER` (type 21): `sender(4) member(4) lat_e7(4) lon_e7(4) alt_m(2) acc_m(2) heading_cdeg(2)
flags(1) age_s(1) name(12)`, one person (phone) on the sending node. `member` is a random number the
phone picked once; flags: SOS, has a fix, holds the microphone. Older nodes ignore it (and still
relay it).
`MSG_TEXT` (type 22): `sender(4) member(4) msg_id(4) text(1..160 bytes UTF-8)`, broadcast three times
with the same `msg_id`; receivers drop the repeats. The Bluetooth format between phone and node is in `lib/wt_core/src/phone_link.hpp`.

## Phone link: check first on hardware

The phone link compiles (ESP-IDF 5.5, image 1.51 MB of the 2.2 MB slot) and its wire format, position
table and mic buffer are host-tested, but it has not run on a board. In order of risk:

1. **Range with phones connected.** The S3 has one 2.4 GHz radio; Bluetooth and ESP-NOW take turns.
   Espressif lists ESP-NOW reception next to BLE as stable in station mode, but every BLE connection
   event (each 15-30 ms per phone, longer while voice flows) is time the LR receiver is deaf, and
   three phones take three times as much as one. Compare `vstat` delivery at the edge of range with
   no phone, one phone, and three phones listening.
2. **Internal RAM.** The BLE controller takes internal RAM, the scarce resource (the NimBLE host is
   in PSRAM). Watch `rx-drop` and the heap in `s`.
3. **Voice quality and delay** phone -> air -> phone: ADPCM, then Opus, then ADPCM again, with a
   60 ms buffer on each Bluetooth hop on top of the 80-200 ms playout delay.
4. **Bonding**: first phone, second phone refused outside the window, reconnect after a reboot of
   either side, `ble forget`.
5. **Three phones on one node**: taking turns on the microphone, hearing each other through the
   node, each showing up by name on another node's phone, one person's SOS not flagging the others.

To build without Bluetooth, remove the "Bluetooth LE link" block at the end of `sdkconfig.defaults`
(and delete the generated `sdkconfig`); `ble_link.cpp` then compiles to empty stubs.

## Limits

* The ESP-IDF layer in `src/` is tested on two boards (see RANGE.md), not by host tests. The phone
  link (`src/ble_link.cpp`) and the iPhone app have not run on hardware at all.
* Up to three phones per node, iPhone only; one of them talks at a time. With a USB headset plugged
  in, the headset has the audio and the phones keep everything else. A position is as good as the phone's GPS: indoors it can
  be tens of metres off, and the app hides the arrow when the error is larger than half the distance.
* Names and positions are sent to everyone who has the network key, relays included. There is no
  switch on the node; turn Location off for the app to stop sharing a position.
* A person is known by a random number their phone picked. Reinstalling the app makes them a new
  person; nothing stops two phones from using the same name.
* One shared key per group. A node that leaks the key lets anyone join. Use your own key and keep it out
  of the repo.
* 4 simultaneous talkers. A fifth is dropped until one stops. Peer list holds 8 nodes; larger groups still
  work but the status list only shows 8.
* A sender silent for over 10 minutes is forgotten: one old frame of it could then be replayed once.
* Two nodes whose MACs share the last 4 bytes collide (one ignores the other). Rare; not detected.
* The USB audio driver is a patched copy of Espressif's `usb_host_uac` 1.5.0 in `components/usb_host_uac`
  (rate feedback, exact alternate setting). See `PATCHES.md` there before updating it.
* No OTA update yet (the partition table keeps a second slot for it). Flash over USB.
* UAC 2.0-only headsets are not supported (the ESP-IDF UAC host driver is UAC 1.0). Most USB-C headsets
  are UAC 1.0.
* Range: Espressif LR 250 kbit/s at 20 dBm, fixed by default. Each voice frame is sent three times
  (inside the packets 80 and 160 ms later): one talker uses ~24% of the air (measured). Playout delay
  80–200 ms (adaptive). Field range is not measured yet: see RANGE.md. Check the transmit power
  and channel rules where you use it (`cfg::kTxPowerQdBm`, `cfg::kCountryCode`).
