// `swift test` in ios/TalkCore. The byte vectors are the ones the firmware's host tests check
// (test/test_core/test_main.cpp, "phone link"): if both suites pass, app and node agree.
import Foundation
import XCTest

@testable import TalkCore

private func hex(_ s: String) -> Data {
    var out = Data()
    var chars = s.filter { !$0.isWhitespace }[...]
    while chars.count >= 2 {
        out.append(UInt8(chars.prefix(2), radix: 16)!)
        chars = chars.dropFirst(2)
    }
    return out
}

private func fnv(_ bytes: [UInt8]) -> UInt32 {
    var h: UInt32 = 2_166_136_261
    for b in bytes {
        h ^= UInt32(b)
        h = h &* 16_777_619
    }
    return h
}

final class WireTests: XCTestCase {
    func testCommandsHaveTheFirmwareLayout() {
        XCTAssertEqual(Command.hello(member: 0xC0FF_EE01, name: "Eko").encoded(), hex("01 02 01 EE FF C0 45 6B 6F"))
        XCTAssertNil(Command.hello(member: 0, name: "Eko").encoded())          // 0 means "nobody"
        XCTAssertNil(Command.hello(member: 1, name: "").encoded())
        XCTAssertEqual(Command.ptt(true).encoded(), hex("02 01"))
        XCTAssertEqual(Command.ptt(false).encoded(), hex("02 00"))
        XCTAssertEqual(Command.sos(true).encoded(), hex("04 01"))
        XCTAssertEqual(Command.ping.encoded(), hex("05"))
        XCTAssertEqual(Command.setName("Hut").encoded(), hex("06 48 75 74"))
        // Tokyo Tower, 150 m, accuracy 5 m, heading 123.45 deg: same bytes as the firmware test
        let fix = Fix(latitude: 35.6585805, longitude: 139.7454329, altitude: 150, accuracy: 5, heading: 123.45)
        XCTAssertEqual(Command.position(fix!).encoded(), hex("03 4D 11 41 15 F9 75 4B 53 96 00 05 00 39 30"))
    }

    func testTextMessagesHaveTheFirmwareLayout() {
        // "OK " + thumbs-up emoji: the same bytes as the firmware test
        XCTAssertEqual(Command.text(id: 0x1234_5678, "OK \u{1F44D}").encoded(), hex("07 78 56 34 12 4F 4B 20 F0 9F 91 8D"))
        XCTAssertEqual(Event(data: hex("85 D4 C3 B2 A1 01 EE FF C0 78 56 34 12 4B 00 4F 4B 20 F0 9F 91 8D")),
                       .text(node: 0xA1B2_C3D4, member: 0xC0FF_EE01, msgID: 0x1234_5678, ageS: 75, text: "OK \u{1F44D}"))
        XCTAssertNil(Command.text(id: 1, "").encoded())
        XCTAssertNotNil(Command.text(id: 1, String(repeating: "a", count: 160)).encoded())
        XCTAssertNil(Command.text(id: 1, String(repeating: "a", count: 161)).encoded())
        // the limit is bytes, not characters: 54 three-byte characters = 162 bytes
        XCTAssertNil(Command.text(id: 1, String(repeating: "\u{3042}", count: 54)).encoded())
        XCTAssertNotNil(Command.text(id: 1, String(repeating: "\u{3042}", count: 53)).encoded())
        XCTAssertNil(Event(data: hex("85 D4 C3 B2 A1 01 EE FF C0 78 56 34 12 4B 00")))   // no text
        // cut in the middle of the emoji: shown with a replacement character, not dropped
        guard case .text(_, _, _, _, let cut)? = Event(data: hex("85 D4 C3 B2 A1 01 EE FF C0 78 56 34 12 00 00 4F 4B F0 9F")) else {
            return XCTFail("cut text did not parse")
        }
        XCTAssertTrue(cut.hasPrefix("OK"))
    }

    func testBuzzIsFiveBytesAndNeverMistakenForWords() {
        XCTAssertEqual(Command.buzz(id: 0x1234_5678, target: 0xC0FF_EE02, answer: false).encoded(),
                       hex("07 78 56 34 12 01 02 EE FF C0"))
        XCTAssertEqual(Command.buzz(id: 0x1234_5678, target: 0xC0FF_EE01, answer: true).encoded(),
                       hex("07 78 56 34 12 02 01 EE FF C0"))
        XCTAssertNil(Command.buzz(id: 1, target: 0, answer: false).encoded())
        XCTAssertEqual(Event(data: hex("85 D4 C3 B2 A1 01 EE FF C0 78 56 34 12 00 00 01 02 EE FF C0")),
                       .buzz(node: 0xA1B2_C3D4, from: 0xC0FF_EE01, msgID: 0x1234_5678, target: 0xC0FF_EE02, answer: false))
        // five ordinary letters are still a text
        XCTAssertEqual(Event(data: hex("85 D4 C3 B2 A1 01 EE FF C0 78 56 34 12 00 00 68 65 6C 6C 6F")),
                       .text(node: 0xA1B2_C3D4, member: 0xC0FF_EE01, msgID: 0x1234_5678, ageS: 0, text: "hello"))
    }

    func testNamesTheNodeWouldRefuseAreNotSent() {
        XCTAssertNil(Command.setName("").encoded())
        XCTAssertNil(Command.setName("123456789012").encoded())
        XCTAssertNotNil(Command.setName("12345678901").encoded())
        XCTAssertNil(Command.setName("caf\u{e9}").encoded())
        XCTAssertNil(Command.setName("a\nb").encoded())
    }

    func testFixRejectsWhatIsNotAPlace() {
        XCTAssertNil(Fix(latitude: 0, longitude: 0))
        XCTAssertNil(Fix(latitude: 90.0001, longitude: 10))
        XCTAssertNil(Fix(latitude: 10, longitude: -180.0001))
        XCTAssertNil(Fix(latitude: .nan, longitude: 10))
        let f = Fix(latitude: -33.8567844, longitude: 151.2152967, altitude: -3.2, accuracy: 11.2, heading: nil)!
        XCTAssertEqual(f.latE7, -338_567_844)
        XCTAssertEqual(f.lonE7, 1_512_152_967)
        XCTAssertEqual(f.altM, -3)
        XCTAssertEqual(f.accM, 12)  // rounded up: never claim better accuracy than we have
        XCTAssertNil(f.heading)
        // iOS reports -1 for "no accuracy" and "no heading"
        let g = Fix(latitude: 1, longitude: 1, accuracy: -1, heading: -1)!
        XCTAssertNil(g.accuracy)
        XCTAssertNil(g.heading)
        // 359.999 must not become the invalid 360.00
        XCTAssertEqual(Fix(latitude: 1, longitude: 1, heading: 359.999)!.headingCdeg, 0)
        XCTAssertEqual(Fix(latitude: 1, longitude: 1, heading: 360)!.headingCdeg, 0)
    }

    func testEventsParseTheFirmwareBytes() {
        let state = Event(data: hex("81 02 D4 C3 B2 A1 0D 23 48 0F 04 03 02 01 4E 6F 64 65 2D 41 00 00 00 00 00 00"))
        XCTAssertEqual(state, .state(NodeState(version: 2, selfID: 0xA1B2_C3D4, channel: 13, flags: [.micOpen, .sos, .busy],
                                               voltageMV: 3912, sosPeer: 0x0102_0304, name: "Node-A")))
        let peer = Event(data: hex("82 44 33 22 11 01 A9 01 2C 01 04 10 42 72 61 76 6F 00 00 00 00 00 00 00 88 77 66 55"))
        XCTAssertEqual(peer, .peer(PeerInfo(id: 0x1122_3344, flags: [.talking], rssi: -87, hops: 1, ageS: 300,
                                            voltageMV: 4100, name: "Bravo", relayID: 0x5566_7788)))
        // heard directly: no relay, whatever the bytes say
        guard case .peer(let directPeer)? = Event(data: hex("82 44 33 22 11 00 A9 00 00 00 00 00 42 00 00 00 00 00 00 00 00 00 00 00 88 77 66 55"))
        else { return XCTFail("direct peer did not parse") }
        XCTAssertNil(directPeer.relayID)
        // a person on that node, talking and in distress, no GPS yet
        XCTAssertEqual(Event(data: hex("86 44 33 22 11 02 EE FF C0 03 04 00 42 75 64 69 00 00 00 00 00 00 00 00")),
                       .member(MemberInfo(node: 0x1122_3344, member: 0xC0FF_EE02, flags: [.talking, .sos], ageS: 4, name: "Budi")))
        // with a fix, on this phone's own node
        XCTAssertEqual(Event(data: hex("86 44 33 22 11 02 EE FF C0 0E 04 00 42 75 64 69 00 00 00 00 00 00 00 00 5C DD D1 EB 87 9F 21 5A FD FF 0C 00 FF FF 07 00")),
                       .member(MemberInfo(node: 0x1122_3344, member: 0xC0FF_EE02, flags: [.sos, .hasFix, .local], ageS: 4,
                                          name: "Budi", fix: Fix(latE7: -338_567_844, lonE7: 1_512_152_967, altM: -3, accM: 12),
                                          posAgeS: 7)))
        XCTAssertEqual(Event(data: hex("87 02 EE FF C0")), .memberGone(0xC0FF_EE02))
        XCTAssertEqual(Event(data: hex("83 44 33 22 11")), .peerGone(0x1122_3344))
        XCTAssertEqual(Event(data: hex("84 44 33 22 11 A4 01 A5 02")),
                       .pong(id: 0x1122_3344, rttMs: 420, rssi: -91, hops: 2))
    }

    func testMalformedEventsAreIgnoredNotCrashed() {
        XCTAssertNil(Event(data: Data()))
        XCTAssertNil(Event(data: hex("81 02")))
        XCTAssertNil(Event(data: hex("7F 00 00")))                  // unknown type
        XCTAssertNil(Event(data: hex("83 44 33 22")))               // short
        XCTAssertNil(Event(data: hex("83 44 33 22 11 00")))         // long
        let member = hex("86 44 33 22 11 02 EE FF C0 03 04 00 42 75 64 69 00 00 00 00 00 00 00 00")
        let withFix = hex("86 44 33 22 11 02 EE FF C0 0E 04 00 42 75 64 69 00 00 00 00 00 00 00 00 5C DD D1 EB 87 9F 21 5A FD FF 0C 00 FF FF 07 00")
        var lying = member
        lying[lying.startIndex + 9] = 0x04                          // says "has a fix" but none follows
        XCTAssertNil(Event(data: lying))
        var hiding = withFix
        hiding[hiding.startIndex + 9] = 0x02                        // a fix follows but the flag is off
        XCTAssertNil(Event(data: hiding))
        XCTAssertNil(Event(data: member.dropLast()))
        // a slice of a larger Data (its indices do not start at 0) parses the same
        let padded = hex("FF FF 83 44 33 22 11")
        XCTAssertEqual(Event(data: padded.dropFirst(2)), .peerGone(0x1122_3344))
    }
}

final class AudioTests: XCTestCase {
    // The same integer signal, pushed through the firmware's C++ codec, gave these hashes.
    private let signal: [Int16] = (0..<960).map { (i: Int) -> Int16 in
        let v: Int = (i * i * 37 + i * 911) % 20001 - 10000
        return Int16(v)
    }

    func testMicFramesAreBitExactWithTheFirmwareCodec() {
        var framer = MicFramer()
        // the firmware vector starts at seq 254 to cross the wrap; advance 254 frames first
        for _ in 0..<254 { _ = framer.append([Int16](repeating: 0, count: Wire.frameSamples)) }
        framer.reset()
        // fed in uneven pieces, as the audio engine delivers them
        var messages: [Data] = []
        messages += framer.append(Array(signal[0..<100]))
        messages += framer.append(Array(signal[100..<700]))
        messages += framer.append(Array(signal[700..<960]))
        XCTAssertEqual(messages.count, 3)
        XCTAssertEqual(messages.map { $0.count }, [164, 164, 164])
        XCTAssertEqual(messages.map { $0[$0.startIndex] }, [254, 255, 0])
        XCTAssertEqual(fnv(messages.flatMap { [UInt8]($0) }), 0x6E0C_8F54)
    }

    func testSpeakerFramesDecodeBitExactAndEachFrameStandsAlone() {
        var st = ADPCMState()
        var frames: [AudioFrame] = []
        for f in 0..<3 {
            let before = st
            let bytes = ADPCM.encode(Array(signal[f * 320..<(f + 1) * 320]), state: &st)
            frames.append(AudioFrame(seq: UInt8(f), state: before, data: bytes))
        }
        XCTAssertEqual(st, ADPCMState(predictor: -8773, index: 77))
        var pcm: [UInt8] = []
        for f in frames {
            let parsed = AudioFrame(data: f.encoded())
            XCTAssertEqual(parsed, f)
            for s in parsed!.samples() {
                pcm.append(UInt8(truncatingIfNeeded: s))
                pcm.append(UInt8(truncatingIfNeeded: s >> 8))
            }
        }
        XCTAssertEqual(fnv(pcm), 0x9A85_3D78)
        // the last frame alone gives the same samples as it did in sequence
        let alone = frames[2].samples()
        XCTAssertEqual(alone.count, 320)
        var all = ADPCMState()
        let inSequence = ADPCM.decode(frames.flatMap { $0.data }, state: &all)
        XCTAssertEqual(alone, Array(inSequence[640...]))
    }

    func testBadAudioMessagesAreDropped() {
        XCTAssertNil(AudioFrame(data: Data(count: 163)))
        XCTAssertNil(AudioFrame(data: Data(count: 165)))
        var bad = Data(count: 164)
        bad[3] = 89  // step index outside the table would crash a careless decoder
        XCTAssertNil(AudioFrame(data: bad))
        bad[3] = 88
        XCTAssertNotNil(AudioFrame(data: bad))
    }
}

final class GeoTests: XCTestCase {
    private let tokyoTower = Fix(latitude: 35.6585805, longitude: 139.7454329)!
    private let skytree = Fix(latitude: 35.7100627, longitude: 139.8107004)!

    func testDistanceAndBearingBetweenKnownPlaces() {
        // Tokyo Tower -> Skytree: about 8.2 km to the north-east
        let d = Geo.distance(from: tokyoTower, to: skytree)
        XCTAssertEqual(d, 8230, accuracy: 60)
        let b = Geo.bearing(from: tokyoTower, to: skytree)
        XCTAssertEqual(b, 45.8, accuracy: 1.0)
        XCTAssertEqual(Geo.bearing(from: skytree, to: tokyoTower), b + 180, accuracy: 0.2)
        XCTAssertEqual(Geo.distance(from: tokyoTower, to: tokyoTower), 0, accuracy: 0.001)
    }

    func testShortDistancesAndCardinalDirections() {
        let here = Fix(latitude: 35.0, longitude: 139.0)!
        let north = Fix(latitude: 35.0009, longitude: 139.0)!      // ~100 m north
        let east = Fix(latitude: 35.0, longitude: 139.0011)!       // ~100 m east
        XCTAssertEqual(Geo.distance(from: here, to: north), 100, accuracy: 1)
        XCTAssertEqual(Geo.bearing(from: here, to: north), 0, accuracy: 0.01)
        XCTAssertEqual(Geo.distance(from: here, to: east), 100, accuracy: 1)
        XCTAssertEqual(Geo.bearing(from: here, to: east), 90, accuracy: 0.01)
        XCTAssertEqual(Geo.bearing(from: north, to: here), 180, accuracy: 0.01)
        XCTAssertEqual(Geo.bearing(from: east, to: here), 270, accuracy: 0.01)
    }

    func testAcrossTheDateLineAndSouthOfTheEquator() {
        let fiji = Fix(latitude: -17.0, longitude: 179.9)!
        let other = Fix(latitude: -17.0, longitude: -179.9)!
        XCTAssertEqual(Geo.distance(from: fiji, to: other), 21_270, accuracy: 100)  // 0.2 deg, not 359.8
        XCTAssertEqual(Geo.bearing(from: fiji, to: other), 90, accuracy: 0.1)
    }

    func testTurnIsTheShortWayRound() {
        XCTAssertEqual(Geo.turn(bearing: 10, heading: 350), 20)
        XCTAssertEqual(Geo.turn(bearing: 350, heading: 10), -20)
        XCTAssertEqual(Geo.turn(bearing: 90, heading: 90), 0)
        XCTAssertEqual(Geo.turn(bearing: 270, heading: 90), -180)
        XCTAssertEqual(Geo.turn(bearing: 0, heading: 359.5), 0.5, accuracy: 1e-9)
    }

    func testDirectionKnowsWhenTheArrowCannotBeTrusted() {
        let me = Fix(latitude: 35.0, longitude: 139.0, accuracy: 5)!
        let far = Fix(latitude: 35.0009, longitude: 139.0, accuracy: 10)!
        let d = Direction(from: me, heading: 90, to: far)!
        XCTAssertEqual(d.distance, 100, accuracy: 1)
        XCTAssertEqual(d.turn!, -90, accuracy: 0.01)    // target is north, I face east: turn left
        XCTAssertTrue(d.reliable)
        let close = Fix(latitude: 35.0001, longitude: 139.0, accuracy: 10)!   // 11 m away, 15 m of error
        XCTAssertFalse(Direction(from: me, heading: 90, to: close)!.reliable)
        XCTAssertNil(Direction(from: nil, heading: 90, to: far))
        XCTAssertNil(Direction(from: me, heading: 90, to: nil))
        XCTAssertNil(Direction(from: me, heading: nil, to: far)!.turn)
    }

    func testLabels() {
        // radar: a round outer ring that contains the farthest person
        XCTAssertEqual(Geo.ringScale(for: 0), 25)
        XCTAssertEqual(Geo.ringScale(for: 30), 50)
        XCTAssertEqual(Geo.ringScale(for: 100), 100)
        XCTAssertEqual(Geo.ringScale(for: 120), 250)
        XCTAssertEqual(Geo.ringScale(for: 800), 1000)
        XCTAssertEqual(Geo.ringScale(for: 1200), 2500)
        // someone 50 m to the east: right of centre when north is up, straight ahead (up) when I face east
        var p = Geo.radarPoint(distance: 50, bearing: 90, heading: 0, scale: 100)
        XCTAssertEqual(p.x, 0.5, accuracy: 1e-9); XCTAssertEqual(p.y, 0, accuracy: 1e-9)
        p = Geo.radarPoint(distance: 50, bearing: 90, heading: 90, scale: 100)
        XCTAssertEqual(p.x, 0, accuracy: 1e-9); XCTAssertEqual(p.y, -0.5, accuracy: 1e-9)
        // behind me: below centre; beyond the ring: on its edge, same direction
        p = Geo.radarPoint(distance: 500, bearing: 180, heading: 0, scale: 100)
        XCTAssertEqual(p.x, 0, accuracy: 1e-9); XCTAssertEqual(p.y, 1, accuracy: 1e-9)
        // distance labels: trust GPS only when it can tell
        let here = Fix(latitude: 36.7, longitude: 137.8, accuracy: 5)!
        let far = Fix(latitude: 36.7045, longitude: 137.8, accuracy: 5)!          // ~500 m north
        XCTAssertEqual(Direction(from: here, heading: nil, to: far)!.label(rssi: -90), "500 m")
        let roughFar = Fix(latitude: 36.7045, longitude: 137.8, accuracy: 40)!
        XCTAssertEqual(Direction(from: here, heading: nil, to: roughFar)!.label(rssi: nil), "500 m ±45 m")
        // indoors: two phones on one table, GPS says 150 m apart with ±65 m each
        let indoorA = Fix(latitude: 36.7, longitude: 137.8, accuracy: 65)!
        let indoorB = Fix(latitude: 36.70135, longitude: 137.8, accuracy: 65)!    // ~150 m
        let indoor = Direction(from: indoorA, heading: nil, to: indoorB)!
        XCTAssertFalse(indoor.reliable)
        XCTAssertEqual(indoor.label(rssi: -45), "under 5 m")                       // strong signal: right next to each other
        XCTAssertEqual(indoor.label(rssi: nil), "near (GPS ±130 m)")
        XCTAssertEqual(Geo.compassPoint(0), "N")
        XCTAssertEqual(Geo.compassPoint(359), "N")
        XCTAssertEqual(Geo.compassPoint(46), "NE")
        XCTAssertEqual(Geo.compassPoint(-90), "W")
        XCTAssertEqual(Geo.formatDistance(3), "5 m")
        XCTAssertEqual(Geo.formatDistance(87), "85 m")
        XCTAssertEqual(Geo.formatDistance(994), "995 m")
        XCTAssertEqual(Geo.formatDistance(1234), "1.2 km")
        XCTAssertEqual(Geo.formatDistance(12_600), "13 km")
        XCTAssertEqual(Geo.formatAge(2), "now")
        XCTAssertEqual(Geo.formatAge(45), "45 s")
        XCTAssertEqual(Geo.formatAge(200), "3 min")
        XCTAssertEqual(Signal.percent(rssi: -65), 100)
        XCTAssertEqual(Signal.percent(rssi: -108), 0)
        XCTAssertEqual(Signal.percent(rssi: 0), 0)       // 0 = never heard directly
        XCTAssertEqual(Signal.percent(rssi: -87), 48)    // same integer maths as the firmware
        // distance from signal alone is a wide band, and says so
        XCTAssertNil(Signal.distanceBand(rssi: 0))
        let b = Signal.distanceBand(rssi: -80)!
        XCTAssertEqual(b.near, 21.5, accuracy: 0.1)     // obstructed path
        XCTAssertEqual(b.far, 100, accuracy: 0.1)       // open air
        XCTAssertEqual(Signal.formatDistanceBand(rssi: -80), "20 m-100 m")
        XCTAssertEqual(Signal.formatDistanceBand(rssi: -100), "100 m-1.0 km")
        XCTAssertEqual(Signal.formatDistanceBand(rssi: -45), "under 5 m")
        XCTAssertEqual(Signal.formatDistanceBand(rssi: -30), "under 5 m")
        XCTAssertNil(Signal.formatDistanceBand(rssi: 0))
        XCTAssertEqual(Signal.bars(rssi: -60), 4)
        XCTAssertEqual(Signal.bars(rssi: -100), 1)
        XCTAssertEqual(Signal.bars(rssi: -120), 0)
    }
}

final class LinkModelTests: XCTestCase {
    private let t0 = Date(timeIntervalSince1970: 1_000_000)
    private let nodeA: UInt32 = 0xA
    private let nodeB: UInt32 = 0xB
    private func person(_ m: UInt32) -> UInt64 { Teammate.key(member: m) }

    func testThreePhonesOnOneNodeAreThreePeople() {
        var m = LinkModel()
        _ = m.apply(.peer(PeerInfo(id: nodeB, flags: [.talking], rssi: -80, hops: 1, name: "Car")), now: t0)
        XCTAssertEqual(m.sorted.map { $0.name }, ["Car"])                // nobody announced yet: the node itself
        XCTAssertFalse(m.sorted[0].isPerson)
        let tokyo = Fix(latitude: 35.0, longitude: 139.0)!
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 1, flags: [.talking], name: "Ani")), now: t0)
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 2, flags: [.hasFix], name: "Budi", fix: tokyo, posAgeS: 4)), now: t0)
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 3, name: "Citra")), now: t0)
        XCTAssertEqual(m.sorted.map { $0.name }, ["Ani", "Budi", "Citra"])   // the node row is replaced by its people
        XCTAssertEqual(m.sorted.map { $0.nodeName }, ["Car", "Car", "Car"])
        XCTAssertEqual(m.sorted.map { $0.rssi }, [-80, -80, -80])           // they share the node's radio signal
        XCTAssertEqual(m.sorted.map { $0.hops }, [1, 1, 1])
        XCTAssertEqual(m.talking.map { $0.name }, ["Ani"])                  // only the one holding the mic
        XCTAssertEqual(m.teammate(person(2))?.fix, tokyo)
        XCTAssertNil(m.teammate(person(3))?.fix)
        XCTAssertEqual(m.teammate(person(2))!.positionAge(now: t0 + 6), 10, accuracy: 0.001)
        // The node says "talking stopped" at once; Ani's own flag only follows with her next
        // announcement. Nobody is shown talking in between.
        _ = m.apply(.peer(PeerInfo(id: nodeB, rssi: -80, hops: 1, name: "Car")), now: t0 + 1)
        XCTAssertTrue(m.talking.isEmpty)
        // Citra (no position) is forgotten when the node stops hearing her; Budi, who shared a
        // position, stays listed with his last known place
        _ = m.apply(.memberGone(3), now: t0 + 2)
        _ = m.apply(.memberGone(2), now: t0 + 2)
        XCTAssertEqual(m.sorted.map { $0.name }, ["Ani", "Budi"])
        XCTAssertEqual(m.teammate(person(2))?.fix, tokyo)
    }

    func testSomeoneOnMyOwnNodeHasNoRadioSignalAndShowsTalkingAtOnce() {
        var m = LinkModel()
        _ = m.apply(.member(MemberInfo(node: nodeA, member: 9, flags: [.local, .talking], name: "Dewi")), now: t0)
        let dewi = m.teammate(person(9))!
        XCTAssertTrue(dewi.isLocal)
        XCTAssertNil(dewi.rssi)
        XCTAssertTrue(dewi.talking)
        XCTAssertTrue(dewi.online(now: t0 + 3))
    }

    func testSOSBelongsToThePersonNotTheNode() {
        var m = LinkModel()
        _ = m.apply(.peer(PeerInfo(id: nodeB, name: "Car")), now: t0)
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 1, name: "Ani")), now: t0)
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 2, name: "Budi")), now: t0)
        XCTAssertEqual(m.apply(.member(MemberInfo(node: nodeB, member: 2, flags: [.sos], name: "Budi")), now: t0 + 1),
                       [.sosStarted(id: person(2), name: "Budi")])
        // the node's alert arrives too: it is Budi's, Ani is not flagged
        XCTAssertEqual(m.apply(.peer(PeerInfo(id: nodeB, flags: [.sos], name: "Car")), now: t0 + 1), [])
        XCTAssertEqual(m.inDistress.map { $0.name }, ["Budi"])
        XCTAssertEqual(m.sorted.map { $0.name }, ["Budi", "Ani"])           // in distress first
        XCTAssertEqual(m.apply(.member(MemberInfo(node: nodeB, member: 2, flags: [.sos], name: "Budi")), now: t0 + 3), [])
        // Budi cancels. The node's alert flag reaches the phone a little later than Budi's
        // own: in between, and long after, Ani must not be shown in distress.
        XCTAssertEqual(m.apply(.member(MemberInfo(node: nodeB, member: 2, name: "Budi")), now: t0 + 5),
                       [.sosCleared(id: person(2), name: "Budi")])
        XCTAssertEqual(m.apply(.member(MemberInfo(node: nodeB, member: 1, name: "Ani")), now: t0 + 30), [])
        XCTAssertTrue(m.inDistress.isEmpty)
        XCTAssertEqual(m.apply(.peer(PeerInfo(id: nodeB, name: "Car")), now: t0 + 31), [])
    }

    func testSOSFromTheNodeButtonFlagsEveryoneOnThatNode() {
        var m = LinkModel()
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 1, name: "Ani")), now: t0)
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 2, name: "Budi")), now: t0)
        // Five clicks on the node's headset button: nobody's name is on it. For a few seconds
        // it could still turn out to be one person's SOS whose own flag is on its way...
        XCTAssertEqual(m.apply(.peer(PeerInfo(id: nodeB, flags: [.sos], name: "Car")), now: t0), [])
        XCTAssertEqual(m.apply(.member(MemberInfo(node: nodeB, member: 1, name: "Ani")), now: t0 + 3), [])
        // ...after that it is anybody's on that node.
        XCTAssertEqual(m.apply(.peer(PeerInfo(id: nodeB, flags: [.sos], name: "Car")), now: t0 + 6),
                       [.sosStarted(id: person(1), name: "Ani"), .sosStarted(id: person(2), name: "Budi")])
        // a headset-only node in distress is listed as itself
        XCTAssertEqual(m.apply(.peer(PeerInfo(id: 0xC, flags: [.sos], name: "Solo")), now: t0 + 7),
                       [.sosStarted(id: Teammate.key(node: 0xC), name: "Solo")])
        XCTAssertEqual(m.inDistress.count, 3)
    }

    func testSOSIsNotCalledOffWhenTheyOnlyWentOutOfRange() {
        var m = LinkModel()
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 2, flags: [.sos, .hasFix], ageS: 1, name: "Budi",
                                       fix: Fix(latitude: 35.0, longitude: 139.0)!, posAgeS: 3)), now: t0)
        // Out of range: the node keeps reporting the last announcement, growing older.
        XCTAssertEqual(m.apply(.member(MemberInfo(node: nodeB, member: 2, flags: [.sos], ageS: 60, name: "Budi")), now: t0 + 60), [])
        // Even a report without the flag does not clear it while they are not being heard...
        XCTAssertEqual(m.apply(.member(MemberInfo(node: nodeB, member: 2, ageS: 90, name: "Budi")), now: t0 + 90), [])
        // ...nor does the node dropping them from its list: the row and last position stay.
        XCTAssertEqual(m.apply(.memberGone(2), now: t0 + 130), [])
        XCTAssertEqual(m.inDistress.map { $0.name }, ["Budi"])
        XCTAssertFalse(m.inDistress[0].online(now: t0 + 130))
        // Heard again without the flag: now it really was cancelled.
        XCTAssertEqual(m.apply(.member(MemberInfo(node: nodeB, member: 2, ageS: 2, name: "Budi")), now: t0 + 200),
                       [.sosCleared(id: person(2), name: "Budi")])
    }

    func testDismissedSOSStaysAwayUntilANewOne() {
        var m = LinkModel()
        let sos = Event.member(MemberInfo(node: nodeB, member: 2, flags: [.sos], name: "Budi"))
        XCTAssertEqual(m.apply(sos, now: t0), [.sosStarted(id: person(2), name: "Budi")])
        m.dismissSOS(id: person(2), now: t0 + 1)
        XCTAssertTrue(m.inDistress.isEmpty)
        XCTAssertEqual(m.apply(sos, now: t0 + 2), [])                       // still on: no second alarm
        XCTAssertEqual(m.apply(.member(MemberInfo(node: nodeB, member: 2, name: "Budi")), now: t0 + 4), [])
        XCTAssertEqual(m.apply(sos, now: t0 + 60), [.sosStarted(id: person(2), name: "Budi")])   // a new emergency
    }

    func testAgesKeepCountingAndLongSilentPeopleGo() {
        var m = LinkModel()
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 2, ageS: 4, name: "Budi")), now: t0)
        let t = m.teammate(person(2))!
        XCTAssertEqual(t.silence(now: t0 + 3), 7, accuracy: 0.001)
        XCTAssertTrue(t.online(now: t0 + 3))
        XCTAssertTrue(t.online(now: t0 + 30))     // people standing still are announced only every 15 s
        XCTAssertFalse(t.online(now: t0 + 50))
        XCTAssertEqual(t.silence(now: t0 - 5), 4, accuracy: 0.001)   // clock stepped back: never negative
        // the "gone" event was missed; any later event sweeps out who has been silent for minutes
        _ = m.apply(.peer(PeerInfo(id: nodeA, name: "Hut")), now: t0 + 200)
        XCTAssertEqual(m.sorted.map { $0.name }, ["Hut"])
    }

    func testNetworkTreeShowsWhoIsReachedThroughWhom() {
        var m = LinkModel()
        XCTAssertTrue(m.network(now: t0, me: "Liko", myFix: nil).isEmpty)     // no node linked
        _ = m.apply(.state(NodeState(version: 2, selfID: nodeA, channel: 13, flags: [], voltageMV: 0, sosPeer: 0, name: "Alpha")), now: t0)
        let tokyo = Fix(latitude: 35.0, longitude: 139.0)!
        // A hears B directly; C only through B; D through a node A does not list; E went silent
        _ = m.apply(.peer(PeerInfo(id: nodeB, rssi: -70, name: "Bravo")), now: t0)
        _ = m.apply(.peer(PeerInfo(id: 0xC, rssi: -95, hops: 1, name: "Charlie", relayID: nodeB)), now: t0)
        _ = m.apply(.peer(PeerInfo(id: 0xD, hops: 1, name: "Delta", relayID: 0x99)), now: t0)
        _ = m.apply(.peer(PeerInfo(id: 0xE, rssi: -100, ageS: 40, name: "Echo")), now: t0)
        _ = m.apply(.member(MemberInfo(node: nodeA, member: 5, flags: [.local], name: "Dewi")), now: t0)
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 1, name: "Ani")), now: t0)
        _ = m.apply(.member(MemberInfo(node: 0xC, member: 2, flags: [.hasFix, .sos], name: "Budi", fix: tokyo)), now: t0)

        let rows = m.network(now: t0, me: "Liko", myFix: tokyo)
        let shape = rows.map { String(repeating: " ", count: $0.depth) + ($0.isNode ? "[" + $0.name + "]" : $0.name) }
        XCTAssertEqual(shape, [
            "[Alpha]",
            " Liko",
            " Dewi",
            " [Bravo]",
            "  Ani",
            "  [Charlie]",
            "   Budi",
            " [Delta]",
            " [Echo]",
        ])
        XCTAssertEqual(rows.compactMap { $0.reach }, [.mine, .direct(rssi: -70), .relayed(via: "Bravo"), .relayed(via: nil),
                                                       .lost(seconds: 40)])
        XCTAssertTrue(rows[1].isMe)
        XCTAssertEqual(rows[1].fix, tokyo)
        XCTAssertEqual(rows[6].fix, tokyo)
        XCTAssertTrue(rows[6].sos)
        XCTAssertEqual(rows[6].teammateID, Teammate.key(member: 2))         // opens Budi in Find
        XCTAssertNil(rows[3].teammateID)                                    // Bravo has people: open them instead
        XCTAssertEqual(rows[7].teammateID, Teammate.key(node: 0xD))         // Delta has no phone: the node itself
        XCTAssertEqual(Set(rows.map { $0.id }).count, rows.count)

        // Bravo goes silent: Charlie can no longer be heard "through Bravo" either
        let later = m.network(now: t0 + 20, me: "Liko", myFix: nil)
        XCTAssertEqual(later.compactMap { $0.reach }.filter { if case .lost = $0 { return true } else { return false } }.count, 4)

        // two nodes each claiming to be heard through the other must not loop or vanish
        var loop = LinkModel()
        _ = loop.apply(.state(NodeState(version: 2, selfID: nodeA, channel: 13, flags: [], voltageMV: 0, sosPeer: 0, name: "")), now: t0)
        _ = loop.apply(.peer(PeerInfo(id: 1, hops: 1, name: "X", relayID: 2)), now: t0)
        _ = loop.apply(.peer(PeerInfo(id: 2, hops: 1, name: "Y", relayID: 1)), now: t0)
        let lr = loop.network(now: t0, me: "Me", myFix: nil)
        XCTAssertEqual(lr.filter { $0.isNode }.map { $0.name }, ["0000000A", "X", "Y"])
    }

    func testBuzzReachesOnlyItsTargetAndIsAnsweredOnce() {
        var budi = LinkModel()
        budi.myMember = 2
        _ = budi.apply(.member(MemberInfo(node: nodeA, member: 1, name: "Liko")), now: t0)
        // Liko buzzes Budi; the node sends it twice, the phone gets it once
        let ask = Event.buzz(node: nodeA, from: 1, msgID: 77, target: 2, answer: false)
        XCTAssertEqual(budi.apply(ask, now: t0), [.buzzed(by: "Liko", reply: .buzz(id: 77, target: 1, answer: true))])
        XCTAssertEqual(budi.apply(ask, now: t0 + 1), [])
        XCTAssertEqual(budi.messages.map { $0.text }, ["Buzzed you"])
        // a buzz for somebody else is none of Budi's business
        XCTAssertEqual(budi.apply(.buzz(node: nodeA, from: 1, msgID: 78, target: 3, answer: false), now: t0), [])
        XCTAssertEqual(budi.messages.count, 1)

        var liko = LinkModel()
        liko.myMember = 1
        _ = liko.apply(.member(MemberInfo(node: nodeB, member: 2, name: "Budi")), now: t0)
        let mate = liko.teammate(Teammate.key(member: 2))!
        XCTAssertEqual(liko.buzz(mate, id: 77, now: t0), .buzz(id: 77, target: 2, answer: false))
        XCTAssertEqual(liko.apply(.buzz(node: nodeB, from: 2, msgID: 77, target: 1, answer: true), now: t0 + 2),
                       [.buzzAnswered(by: "Budi")])
        XCTAssertEqual(liko.messages.map { $0.text }, ["Buzzed Budi", "Got your buzz"])
        // a node without a phone cannot be buzzed
        _ = liko.apply(.peer(PeerInfo(id: 0xC, name: "Solo")), now: t0)
        XCTAssertNil(liko.buzz(liko.teammate(Teammate.key(node: 0xC))!, id: 79, now: t0))
        // before the phone knows who it is, nothing is "for me"
        var nobody = LinkModel()
        XCTAssertEqual(nobody.apply(.buzz(node: nodeA, from: 1, msgID: 1, target: 0, answer: false), now: t0), [])
    }

    func testSomeoneOutOfRangeKeepsTheirLastPositionAndIsAnnouncedOnce() {
        var m = LinkModel()
        m.myMember = 1
        _ = m.apply(.state(NodeState(version: 2, selfID: 0xA, channel: 13, flags: [], voltageMV: 0, sosPeer: 0, name: "Mine")), now: t0)
        let fix = Fix(latitude: 36.7, longitude: 137.8)!
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 2, name: "Budi", fix: fix)), now: t0)
        XCTAssertEqual(m.tick(now: t0 + 10), [])
        // silent for a minute: said once
        XCTAssertEqual(m.tick(now: t0 + 60), [.lostContact(id: Teammate.key(member: 2), name: "Budi")])
        XCTAssertEqual(m.tick(now: t0 + 61), [])
        // the node forgets them; the phone keeps the last known place
        _ = m.apply(.memberGone(2), now: t0 + 130)
        _ = m.apply(.state(NodeState(version: 2, selfID: 0xA, channel: 13, flags: [], voltageMV: 0, sosPeer: 0, name: "Mine")), now: t0 + 600)
        let kept = m.teammate(Teammate.key(member: 2))
        XCTAssertEqual(kept?.fix, fix)
        XCTAssertEqual(kept?.online(now: t0 + 600), false)
        XCTAssertEqual(kept?.talking, false)
        // the Bluetooth link drops and returns: still there
        m.reset()
        XCTAssertEqual(m.tick(now: t0 + 700), [])
        _ = m.apply(.state(NodeState(version: 2, selfID: 0xA, channel: 13, flags: [], voltageMV: 0, sosPeer: 0, name: "Mine")), now: t0 + 800)
        XCTAssertNotNil(m.teammate(Teammate.key(member: 2)))
        // heard again
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 2, name: "Budi", fix: fix)), now: t0 + 900)
        XCTAssertEqual(m.tick(now: t0 + 901), [.backInRange(id: Teammate.key(member: 2), name: "Budi")])
        // someone who never shared a position is dropped when the node says so
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 3, name: "Cici")), now: t0 + 900)
        _ = m.apply(.memberGone(3), now: t0 + 1100)
        XCTAssertNil(m.teammate(Teammate.key(member: 3)))
        // after two hours the last known place is too old to keep
        _ = m.apply(.peer(PeerInfo(id: 0xC, name: "Solo")), now: t0 + 900 + 7300)
        XCTAssertNil(m.teammate(Teammate.key(member: 2)))
    }

    func testStandingStillIsNoticedAndEndsWithTheFirstMove() {
        var d = StillnessDetector()
        let spot = Fix(latitude: 36.7, longitude: 137.8, accuracy: 5)!
        let wobble = Fix(latitude: 36.70005, longitude: 137.8, accuracy: 5)!     // ~5.5 m: GPS noise
        let away = Fix(latitude: 36.7003, longitude: 137.8, accuracy: 5)!        // ~33 m
        XCTAssertFalse(d.update(spot, speed: 0, now: t0))
        XCTAssertFalse(d.update(wobble, speed: 0.2, now: t0 + 60))
        XCTAssertTrue(d.update(spot, speed: nil, now: t0 + 121))                 // two minutes on the spot
        XCTAssertTrue(d.update(wobble, speed: 0, now: t0 + 300))
        XCTAssertFalse(d.update(wobble, speed: 4, now: t0 + 301))                // riding off: speed says so at once
        XCTAssertFalse(d.update(away, speed: nil, now: t0 + 310))                // or the distance does
        XCTAssertFalse(d.update(away, speed: 0, now: t0 + 400))                  // counts again from the new place
        XCTAssertTrue(d.update(away, speed: 0, now: t0 + 431))
    }

    func testPongAndReset() {
        var m = LinkModel()
        _ = m.apply(.peer(PeerInfo(id: nodeB, name: "Car")), now: t0)
        XCTAssertEqual(m.apply(.pong(id: nodeB, rttMs: 80, rssi: -70, hops: 0), now: t0),
                       [.pong(node: nodeB, name: "Car", rttMs: 80, rssi: -70, hops: 0)])
        XCTAssertEqual(m.apply(.pong(id: 0x99, rttMs: 80, rssi: -70, hops: 1), now: t0),
                       [.pong(node: 0x99, name: "00000099", rttMs: 80, rssi: -70, hops: 1)])
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 1, flags: [.sos], name: "Ani")), now: t0)
        m.reset()
        XCTAssertNil(m.node)
        XCTAssertTrue(m.sorted.isEmpty)
        // after a reconnect an SOS still in progress is announced again
        XCTAssertEqual(m.apply(.member(MemberInfo(node: nodeB, member: 1, flags: [.sos], name: "Ani")), now: t0),
                       [.sosStarted(id: person(1), name: "Ani")])
    }

    func testMessageThreadNamesThePersonAndDropsDuplicates() {
        var m = LinkModel()
        _ = m.apply(.peer(PeerInfo(id: nodeB, name: "Car")), now: t0)
        _ = m.apply(.member(MemberInfo(node: nodeB, member: 2, name: "Budi")), now: t0)
        XCTAssertNil(m.compose("   ", id: 1, now: t0))
        XCTAssertNil(m.compose(String(repeating: "x", count: 161), id: 1, now: t0))
        XCTAssertTrue(m.messages.isEmpty)
        XCTAssertEqual(m.compose("  where are you?\n", id: 0xAA, now: t0), .text(id: 0xAA, "where are you?"))
        // held 30 s by the node while the phone was away: shown at the time it was received
        XCTAssertEqual(m.apply(.text(node: nodeB, member: 2, msgID: 5, ageS: 30, text: "at the hut"), now: t0 + 60),
                       [.text(name: "Budi", text: "at the hut")])
        XCTAssertEqual(m.apply(.text(node: nodeB, member: 2, msgID: 5, ageS: 31, text: "at the hut"), now: t0 + 61), [])
        // same message number from another person on the same node is another message
        XCTAssertEqual(m.apply(.text(node: nodeB, member: 3, msgID: 5, ageS: 0, text: "me too"), now: t0 + 62),
                       [.text(name: "Car", text: "me too")])               // not announced yet: the node's name
        XCTAssertEqual(m.apply(.text(node: 0x99, member: 0x77, msgID: 5, ageS: 0, text: "hello"), now: t0 + 63),
                       [.text(name: "00000077", text: "hello")])
        XCTAssertEqual(m.messages.map { $0.text }, ["where are you?", "at the hut", "me too", "hello"])
        XCTAssertEqual(m.messages.map { $0.mine }, [true, false, false, false])
        XCTAssertEqual(m.messages[1].date, t0 + 30)
        XCTAssertEqual(Set(m.messages.map { $0.id }).count, 4)
        // the thread survives a Bluetooth drop
        m.reset()
        XCTAssertEqual(m.messages.count, 4)
        // and is bounded
        for i in 0..<300 { _ = m.compose("m\(i)", id: UInt32(i), now: t0) }
        XCTAssertEqual(m.messages.count, 200)
        XCTAssertEqual(m.messages.last?.text, "m299")
    }

    func testPositionIsSentOnMovementAndKeptAlive() {
        var th = PositionThrottle()
        let a = Fix(latitude: 35.0, longitude: 139.0, heading: 10)!
        XCTAssertTrue(th.shouldSend(a, now: t0))                       // first fix at once
        XCTAssertFalse(th.shouldSend(a, now: t0 + 0.5))
        XCTAssertFalse(th.shouldSend(a, now: t0 + 2))                  // standing still
        XCTAssertTrue(th.shouldSend(a, now: t0 + 3))                   // keep-alive
        let moved = Fix(latitude: 35.0001, longitude: 139.0, heading: 10)!   // 11 m
        XCTAssertFalse(th.shouldSend(moved, now: t0 + 3.5))            // not more than once a second
        XCTAssertTrue(th.shouldSend(moved, now: t0 + 4.1))
        let turned = Fix(latitude: 35.0001, longitude: 139.0, heading: 350)!  // 20 deg through north
        XCTAssertTrue(th.shouldSend(turned, now: t0 + 5.2))
        let jitter = Fix(latitude: 35.00011, longitude: 139.0, heading: 352)!
        XCTAssertFalse(th.shouldSend(jitter, now: t0 + 6.3))           // GPS noise is not movement
    }
}

final class FallDetectorTests: XCTestCase {
    /// Feeds `seconds` of samples at 50 Hz; `g` gives the magnitude for each sample time.
    private func feed(_ d: inout FallDetector, from start: Double, seconds: Double, _ g: (Double) -> Double) -> (fired: Int, end: Double) {
        var fired = 0
        let n = Int((seconds * 50).rounded())
        for i in 0..<n {
            let t = start + Double(i) / 50
            if d.add(time: t, magnitude: g(t - start)) { fired += 1 }
        }
        return (fired, start + seconds)
    }

    /// 0.4 s of free fall, a 4 g hit, 0.3 s of bouncing.
    private func fall(_ t: Double) -> Double {
        if t < 0.4 { return 0.15 }
        if t < 0.46 { return 4.0 }
        if t < 0.76 { return 1.0 + 0.8 * sin(t * 60) }
        return 1.0
    }

    func testFallThenLyingStillIsSuspectedOnce() {
        var d = FallDetector()
        var r = feed(&d, from: 0, seconds: 5) { t in 1.0 + 0.02 * sin(t * 9) }   // standing
        XCTAssertEqual(r.fired, 0)
        r = feed(&d, from: r.end, seconds: 0.76, fall)
        XCTAssertEqual(r.fired, 0)
        XCTAssertEqual(d.phase, .settling)
        let still = feed(&d, from: r.end, seconds: 9.0) { _ in 1.01 }             // not yet 10 s after the hit
        XCTAssertEqual(still.fired, 0)
        let more = feed(&d, from: still.end, seconds: 5.0) { _ in 1.01 }
        XCTAssertEqual(more.fired, 1)                                             // exactly once
        XCTAssertEqual(d.phase, .watching)
    }

    func testStumbleAndWalkingOnIsNotAFall() {
        var d = FallDetector()
        var r = feed(&d, from: 0, seconds: 0.76, fall)
        r = feed(&d, from: r.end, seconds: 1.5) { _ in 1.0 }
        // got up and walks: 2 Hz steps swinging between 0.5 and 1.5 g
        r = feed(&d, from: r.end, seconds: 20) { 1.0 + 0.5 * sin($0 * 2 * .pi * 2) }
        XCTAssertEqual(r.fired, 0)
        XCTAssertEqual(d.phase, .watching)
    }

    func testRunningSittingDownHardAndPuttingThePhoneDown() {
        var d = FallDetector()
        // running: flight phases near 0.3 g and 3 g landings, 3 strides a second, for a minute
        var r = feed(&d, from: 0, seconds: 60) { t in
            let phase = (t * 3).truncatingRemainder(dividingBy: 1)
            return phase < 0.35 ? 0.3 : (phase < 0.5 ? 3.0 : 1.2)
        }
        XCTAssertEqual(r.fired, 0)
        r = feed(&d, from: r.end, seconds: 20) { _ in 1.0 }       // stops and stands: last landing is far behind
        // The final stride before stopping does look like a fall followed by stillness. That is
        // the known false alarm this detector has, and why the app counts down first.
        XCTAssertLessThanOrEqual(r.fired, 1)

        var s = FallDetector()
        // dropping into a chair: a 3 g hit with no weightless moment before it
        var q = feed(&s, from: 0, seconds: 3) { _ in 1.0 }
        q = feed(&s, from: q.end, seconds: 0.1) { _ in 3.0 }
        q = feed(&s, from: q.end, seconds: 15) { _ in 1.0 }
        XCTAssertEqual(q.fired, 0)
        // phone laid on a table, then lifted briefly (0.5 g) without any hit
        q = feed(&s, from: q.end, seconds: 0.3) { _ in 0.5 }
        q = feed(&s, from: q.end, seconds: 15) { _ in 1.0 }
        XCTAssertEqual(q.fired, 0)
    }

    func testSensorPauseStartsOverAndBadSamplesAreIgnored() {
        var d = FallDetector()
        var r = feed(&d, from: 0, seconds: 0.76, fall)
        XCTAssertEqual(d.phase, .settling)
        XCTAssertFalse(d.add(time: r.end, magnitude: .nan))
        XCTAssertEqual(d.phase, .settling)
        // iOS suspended the app for a minute: what happened in between is unknown
        r = feed(&d, from: r.end + 60, seconds: 15) { _ in 1.0 }
        XCTAssertEqual(r.fired, 0)
        XCTAssertEqual(d.phase, .watching)
        // weightless moment long before the hit does not count
        var e = FallDetector()
        var q = feed(&e, from: 0, seconds: 0.3) { _ in 0.2 }
        q = feed(&e, from: q.end, seconds: 1.5) { _ in 1.0 }
        q = feed(&e, from: q.end, seconds: 0.1) { _ in 3.5 }
        q = feed(&e, from: q.end, seconds: 15) { _ in 1.0 }
        XCTAssertEqual(q.fired, 0)
    }
}
