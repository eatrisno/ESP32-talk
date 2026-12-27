# ESP32 Talk for iPhone

The phone is the screen, the GPS and (when no USB headset is plugged into the node) the microphone
and speaker of a walkie-talkie node. Up to three phones can share one node, and each phone is its
own person in the group.

```
phone --Bluetooth LE--> node --ESP-NOW long range--> node --Bluetooth LE--> phone
```

| Tab | What it does |
|---|---|
| Talk | The main screen. Message thread and a line to type on top; under it three controls: **Speaker** (loudspeaker or earpiece, lights up green while someone is heard), **Talk**, and the red **SOS** button. |
| Find | Three views. **People**: everyone, with an arrow and distance. **Network**: the radio tree (below). **Map**: everyone with a position as pins. Details: every node the radio hears. For teammates whose phone shares a position: an arrow that points at them, the distance, and how old the position is. For the others: radio signal strength. Tap a teammate for a full-screen arrow. |
| Settings | Your name, finding and pairing a node, renaming it, ping, fall detection. |

**Talk** works three ways, as in a meeting app: hold the button to talk while holding; tap it and
the microphone stays on until you tap again; or hold and slide up to lock it on. The node still
ends a transmission after 60 seconds without a pause.

**SOS**: tap the red button three times within 1.5 seconds, or hold it for 3 seconds (a ring fills
while you hold). One or two stray touches do nothing. Every node sounds an alert, gets your position
every 2 seconds, and hears your open microphone. The button then reads OK: the same gesture cancels.
Teammates calling for help are listed first, in red, on the Find tab; swipe one to dismiss an alert
you have seen.

## Network tree and exact positions

The Network view draws the radio network as your node sees it:

```
[Alpha]                      your node
  Liko (you)   35.658581, 139.745433 ±5 m
  [Bravo]                    reached directly, 62 % (-81 dBm)
    Ani        35.660112, 139.747020 ±8 m
    [Charlie]                not reached directly, through Bravo
      Budi     35.671904, 139.752377 ±12 m
  [Echo]                     not reached, silent for 40 s
```

So you can see at a glance whether your node reaches another one by radio, directly or through a
relay, or not at all, and where each person on those nodes is. Coordinates are latitude and
longitude in decimal degrees (WGS84) with the phone's own accuracy estimate; press and hold to copy
them. A person's page also has **Open in Maps**.

What it is not: a full map of every radio link. Each node only knows whom it hears and through
which relay; whether Bravo also hears Echo is not shown. A position is exactly as good as that
phone's GPS (a few metres under open sky, tens of metres indoors), and a node without a phone has
none. The Map view needs an internet connection for the map picture; without one the pins are still
placed correctly relative to each other.

## Sharing a node

Up to three phones can link to the same node, for people who stay near it (a car, a tent, a base).
Each phone has its own name, set on the Settings tab, and is listed separately on everyone's Find tab
with its own arrow; a message shows the name of the person who wrote it, and an SOS names the person
who sent it.

* One person talks at a time. While someone on your node holds the microphone, your talk button is
  grey and the status line says so. The others on the node hear the talker through the node.
* An SOS takes the microphone from whoever is talking on that node.
* If a phone disappears while its SOS is on (out of Bluetooth range, battery dead), the node keeps
  sending that person's alert and last position until they come back and cancel, or someone cancels
  on the node.
* The first time, the app names you `P-` and four characters; change it on the Settings tab.

## Text messages

A message goes to everyone in range, like voice (there are no private messages). It is at most 160
bytes: 160 plain letters, about 53 Japanese characters, 40 emoji. The node sends each message three
times within 1.2 seconds because a broadcast has no acknowledgement; receivers show it once. There
is no "delivered" mark: like a spoken transmission, you do not know who received it. A node keeps
the last 8 messages and hands them to a phone when it connects, so after restarting the app you may
see the most recent ones again. The thread is
kept while the app runs, not across a restart.

## Fall detection (off by default)

Switch it on in the Settings tab. While a node is connected, the app watches the accelerometer
for a moment of free fall, a hard hit within a second, and then about 10 seconds without movement.
It then buzzes and counts down 30 seconds on a red full-screen "Did you fall?" with a large
**I'm OK** button; at zero it switches the SOS on.

Treat it as a backup, not a guarantee. It misses falls without an impact (sliding down a wall,
fainting into a chair), and a phone dropped and left lying looks the same as a fall, which is what
the countdown is for. The thresholds in `TalkCore/Sources/TalkCore/FallDetector.swift` were chosen
from the usual free-fall-then-impact pattern and tested on synthetic movement only, not on recorded
falls: try it (drop the phone onto a bed) before relying on it.

## Build

You need a Mac with Xcode 15 or newer and an iPhone on iOS 16 or newer. Bluetooth does not work in
the simulator, so run it on a real phone.

```bash
open ios/ESP32Talk.xcodeproj
```

In Xcode: select the ESP32Talk target, Signing & Capabilities, choose your team, and change the
bundle identifier from `com.example.esp32talk` to one of your own. Then Run. A free Apple ID is
enough for your own phone (the app then expires after 7 days and must be run again from Xcode).

The project file is generated from `project.yml` with [XcodeGen](https://github.com/yonaskolb/XcodeGen).
After adding or removing source files, run `xcodegen` in `ios/` (`brew install xcodegen`) and commit
the result.

## First connection

1. Flash this firmware on every node (the phone link is new, see the top-level README).
2. Power the node. Open the app, Settings tab, Look for nodes, tap yours (`WT-<name>` on air).
3. iOS asks to pair: tap Pair. The node plays a rising double beep when the phone is linked.
4. Allow microphone, location and notifications when asked.

A node accepts the first phone straight away. To pair more phones, click the node's BOOT button
three times quickly (the gesture that also starts node pairing), then connect them within two
minutes. `ble forget` on the node's console removes all phones; also forget the WT device in iOS
Settings > Bluetooth then.

The app reconnects by itself when the node comes back into range, and keeps running with the screen
locked (positions keep flowing, voice plays, an SOS raises a notification).

## How the direction is found

Radio signal strength says roughly how near a node is, never in which direction. So each phone sends
its own GPS position and compass heading to its node, the node broadcasts it to the group (every
5 seconds, every 2 seconds in an SOS), and the app computes distance and bearing from the two
positions. The arrow is the bearing minus where your phone points.

* The arrow is hidden when the distance is smaller than twice the GPS error of both phones together:
  inside that circle GPS cannot tell a direction.
* A node without a phone has no position. The app shows its signal strength instead.
* When a teammate in distress goes silent, the last position stays on screen with its age.

## Voice

8 kHz, 40 ms frames, IMA-ADPCM (32 kbit/s) between phone and node, the same codec the firmware uses
for voicemail. The node transcodes: your voice goes on air as Opus with the usual two copies, and
what you hear is the node's own mix of all talkers, beeps and prompts. A plugged-in USB headset
takes priority over the phone.

The audio engine runs while a node is linked, so iOS shows the microphone indicator the whole time;
microphone audio leaves the phone only while you hold the talk button or your SOS is on.

## Tests

```bash
cd ios/TalkCore && swift test
```

`TalkCore` holds everything that is not UI or hardware: the Bluetooth wire format, the codec, the
compass maths, SOS bookkeeping, the message thread and the fall detector. It is Foundation-only and its 30 tests also run on Linux. The byte
vectors are the same ones the firmware's host tests check, and the codec test compares against
hashes produced by the firmware's C++ codec, so the two sides cannot drift apart unnoticed.

## Not tested yet

This code has not run on a phone or a board. `TalkCore` is compiled and tested; the Bluetooth,
audio and location code and the SwiftUI screens were written without a Mac at hand and are only
syntax-checked, so expect small build fixes in Xcode. Things to check first on hardware are listed
in the top-level README under "Phone link".

## Buzz, quick messages, radar

- **Buzz**: tap a person in the strip at the top of the Talk screen, the bell in Find, or their dot on the radar. Their phone vibrates and rings and answers by itself ("got your buzz"). On air it is a 5-byte text sent twice, delivered only to the phone it names.
- **Quick messages**: the chips above the keyboard send with one tap. Edit them in Settings > Quick messages (defaults: OK, On my way, Where are you?, Come to me, Wait for me, Need help).
- **Radar** (Find > Radar): everyone from above, you in the middle, rings with distances. Needs GPS on both phones; without it the strip shows a range guessed from the signal, marked "~".
- **Air time**: positions, texts and buzzes go at the lowest radio priority and wait while anyone is talking (20 s at most; an SOS never waits). A person standing still is announced every 15 s instead of every 5 s.

## Apple Watch app (first version, not yet run on a watch)

Target `ESP32TalkWatch`, a stand-alone watchOS 10+ app. The watch links to a node over Bluetooth
by itself and is its own person in the group (named `W-xxxx`), with its own microphone, speaker
and GPS; the iPhone is not involved. Pages: Talk (tap on, tap off), Team (distance, tap to buzz),
Messages (quick messages), SOS (hold 2 s), Node (choose a node).

It shares `BLEManager`, `AudioIO`, `LocationService` and `TalkCore` with the phone app. It is not
embedded in the iPhone app, so one never blocks the other's build. To run it: choose the
`ESP32TalkWatch` scheme and your watch as the destination, then Run. Press BOOT three times on
the node to let the watch pair.

Known limits: it works while the app is on the watch's screen; watchOS suspends it when it is
not (keeping it alive needs a workout session, not built yet). A node takes three phones or
watches at most.
