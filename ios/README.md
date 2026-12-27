# ESP32 Talk for iPhone

The phone is the screen, the GPS and (when no USB headset is plugged into the node) the microphone
and speaker of a walkie-talkie node.

```
phone --Bluetooth LE--> node --ESP-NOW long range--> node --Bluetooth LE--> phone
```

| Tab | What it does |
|---|---|
| Talk | Hold the button to talk to everyone in range. Shows who is talking. |
| Find | Every node the radio hears. For teammates whose phone shares a position: an arrow that points at them, the distance, and how old the position is. For the others: radio signal strength. Tap a teammate for a full-screen arrow. |
| SOS | Hold 2 seconds: every node sounds an alert, gets your position every 2 seconds, and hears your open microphone. Teammates calling for help are listed here with their arrow. |
| Node | Find and pair a node, rename it, ping the group. |

## Build

You need a Mac with Xcode 15 or newer and an iPhone on iOS 16 or newer. Bluetooth does not work in
the simulator, so run it on a real phone.

```bash
brew install xcodegen
cd ios
xcodegen                    # writes ESP32Talk.xcodeproj from project.yml
open ESP32Talk.xcodeproj
```

In Xcode: select the ESP32Talk target, Signing & Capabilities, choose your team, and change the
bundle identifier from `com.example.esp32talk` to one of your own. Then Run. A free Apple ID is
enough for your own phone (the app then expires after 7 days and must be run again from Xcode).

Without XcodeGen: create a new iOS App project (SwiftUI) named ESP32Talk, delete the generated
Swift files, drag in the `ESP32Talk` folder, add `TalkCore` with File > Add Package Dependencies >
Add Local, and set the target's Info.plist File to `ESP32Talk/Info.plist`.

## First connection

1. Flash this firmware on every node (the phone link is new, see the top-level README).
2. Power the node. Open the app, Node tab, Look for nodes, tap yours (`WT-<name>` on air).
3. iOS asks to pair: tap Pair. The node plays a rising double beep when the phone is linked.
4. Allow microphone, location and notifications when asked.

A node accepts the first phone straight away. To pair another phone later, click the node's BOOT
button three times quickly (the gesture that also starts node pairing), then connect within two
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
compass maths, SOS bookkeeping. It is Foundation-only and its 20 tests also run on Linux. The byte
vectors are the same ones the firmware's host tests check, and the codec test compares against
hashes produced by the firmware's C++ codec, so the two sides cannot drift apart unnoticed.

## Not tested yet

This code has not run on a phone or a board. `TalkCore` is compiled and tested; the Bluetooth,
audio and location code and the SwiftUI screens were written without a Mac at hand and are only
syntax-checked, so expect small build fixes in Xcode. Things to check first on hardware are listed
in the top-level README under "Phone link".
