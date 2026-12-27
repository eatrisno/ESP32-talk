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
        XCTAssertEqual(Command.hello.encoded(), hex("01 01"))
        XCTAssertEqual(Command.ptt(true).encoded(), hex("02 01"))
        XCTAssertEqual(Command.ptt(false).encoded(), hex("02 00"))
        XCTAssertEqual(Command.sos(true).encoded(), hex("04 01"))
        XCTAssertEqual(Command.ping.encoded(), hex("05"))
        XCTAssertEqual(Command.setName("Eko").encoded(), hex("06 45 6B 6F"))
        // Tokyo Tower, 150 m, accuracy 5 m, heading 123.45 deg: same bytes as the firmware test
        let fix = Fix(latitude: 35.6585805, longitude: 139.7454329, altitude: 150, accuracy: 5, heading: 123.45)
        XCTAssertEqual(Command.position(fix!).encoded(), hex("03 4D 11 41 15 F9 75 4B 53 96 00 05 00 39 30"))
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
        let state = Event(data: hex("81 01 D4 C3 B2 A1 0D 03 48 0F 04 03 02 01 4E 6F 64 65 2D 41 00 00 00 00 00 00"))
        XCTAssertEqual(state, .state(NodeState(version: 1, selfID: 0xA1B2_C3D4, channel: 13, flags: [.micOpen, .sos],
                                               voltageMV: 3912, sosPeer: 0x0102_0304, name: "Node-A")))
        let peer = Event(data: hex("82 44 33 22 11 01 A9 01 2C 01 04 10 42 72 61 76 6F 00 00 00 00 00 00 00"))
        XCTAssertEqual(peer, .peer(PeerInfo(id: 0x1122_3344, flags: [.talking], rssi: -87, hops: 1, ageS: 300,
                                            voltageMV: 4100, name: "Bravo")))
        let withPos = Event(data: hex("""
            82 44 33 22 11 05 A9 01 2C 01 04 10 42 72 61 76 6F 00 00 00 00 00 00 00
            5C DD D1 EB 87 9F 21 5A FD FF 0C 00 FF FF 07 00
            """))
        guard case .peer(let p)? = withPos else { return XCTFail("peer with position did not parse") }
        XCTAssertEqual(p.fix, Fix(latE7: -338_567_844, lonE7: 1_512_152_967, altM: -3, accM: 12))
        XCTAssertEqual(p.posAgeS, 7)
        XCTAssertEqual(Event(data: hex("83 44 33 22 11")), .peerGone(0x1122_3344))
        XCTAssertEqual(Event(data: hex("84 44 33 22 11 A4 01 A5 02")),
                       .pong(id: 0x1122_3344, rttMs: 420, rssi: -91, hops: 2))
    }

    func testMalformedEventsAreIgnoredNotCrashed() {
        XCTAssertNil(Event(data: Data()))
        XCTAssertNil(Event(data: hex("81 01")))
        XCTAssertNil(Event(data: hex("7F 00 00")))                  // unknown type
        XCTAssertNil(Event(data: hex("83 44 33 22")))               // short
        XCTAssertNil(Event(data: hex("83 44 33 22 11 00")))         // long
        // flag says "has position" but the position is missing
        XCTAssertNil(Event(data: hex("82 44 33 22 11 04 A9 01 2C 01 04 10 42 72 61 76 6F 00 00 00 00 00 00 00")))
        // position present but the flag is not set
        XCTAssertNil(Event(data: hex("""
            82 44 33 22 11 01 A9 01 2C 01 04 10 42 72 61 76 6F 00 00 00 00 00 00 00
            5C DD D1 EB 87 9F 21 5A FD FF 0C 00 FF FF 07 00
            """)))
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
        XCTAssertEqual(Signal.bars(rssi: -60), 4)
        XCTAssertEqual(Signal.bars(rssi: -100), 1)
        XCTAssertEqual(Signal.bars(rssi: -120), 0)
    }
}

final class LinkModelTests: XCTestCase {
    private let t0 = Date(timeIntervalSince1970: 1_000_000)

    func testSOSIsAnnouncedOnceAndClearedOnce() {
        var m = LinkModel()
        var p = PeerInfo(id: 7, name: "Bravo")
        XCTAssertEqual(m.apply(.peer(p), now: t0), [])
        p.flags = [.sos]
        XCTAssertEqual(m.apply(.peer(p), now: t0), [.sosStarted(id: 7, name: "Bravo")])
        XCTAssertEqual(m.apply(.peer(p), now: t0 + 2), [])       // repeated every 2 s by the node
        XCTAssertEqual(m.inDistress.map { $0.id }, [7])
        p.flags = []
        XCTAssertEqual(m.apply(.peer(p), now: t0 + 4), [.sosCleared(id: 7, name: "Bravo")])
        XCTAssertEqual(m.apply(.peer(p), now: t0 + 6), [])
        XCTAssertTrue(m.inDistress.isEmpty)
    }

    func testSOSIsNotCalledOffWhenTheTeammateOnlyWentOutOfRange() {
        var m = LinkModel()
        var p = PeerInfo(id: 7, flags: [.sos], ageS: 1, name: "Bravo")
        _ = m.apply(.peer(p), now: t0)
        // Out of range: the node drops the flag after ~8 s without packets, and says how long
        // it has not heard them.
        p.flags = []
        p.ageS = 9
        XCTAssertEqual(m.apply(.peer(p), now: t0 + 9), [])
        p.ageS = 60
        XCTAssertEqual(m.apply(.peer(p), now: t0 + 60), [])
        XCTAssertEqual(m.inDistress.map { $0.id }, [7])
        // Back in range and still in distress: no second alarm, still listed.
        p.flags = [.sos]
        p.ageS = 0
        XCTAssertEqual(m.apply(.peer(p), now: t0 + 90), [])
        // Heard again without the flag: now it really was cancelled.
        p.flags = []
        p.ageS = 2
        XCTAssertEqual(m.apply(.peer(p), now: t0 + 95), [.sosCleared(id: 7, name: "Bravo")])
    }

    func testTeammateInDistressStaysWithLastPositionWhenItGoesSilent() {
        var m = LinkModel()
        let fix = Fix(latitude: 35.0, longitude: 139.0)!
        _ = m.apply(.peer(PeerInfo(id: 7, flags: [.sos, .hasPosition], name: "Bravo", fix: fix, posAgeS: 3)), now: t0)
        _ = m.apply(.peer(PeerInfo(id: 8, name: "Charlie")), now: t0)
        _ = m.apply(.peerGone(7), now: t0 + 130)
        _ = m.apply(.peerGone(8), now: t0 + 130)
        XCTAssertEqual(m.sorted.map { $0.id }, [7])
        XCTAssertEqual(m.teammates[7]?.info.fix, fix)
        XCTAssertEqual(m.teammates[7]!.positionAge(now: t0 + 130), 133, accuracy: 0.001)
        m.dismissSOS(id: 7)
        XCTAssertTrue(m.inDistress.isEmpty)
        XCTAssertFalse(m.teammates[7]!.info.flags.contains(.sos))
    }

    func testAgesKeepCountingBetweenReports() {
        var m = LinkModel()
        _ = m.apply(.peer(PeerInfo(id: 7, ageS: 4, name: "Bravo")), now: t0)
        let t = m.teammates[7]!
        XCTAssertEqual(t.silence(now: t0 + 3), 7, accuracy: 0.001)
        XCTAssertTrue(t.online(now: t0 + 3))
        XCTAssertFalse(t.online(now: t0 + 12))
        XCTAssertEqual(t.silence(now: t0 - 5), 4, accuracy: 0.001)   // clock stepped back: never negative
    }

    func testSortingPongAndReset() {
        var m = LinkModel()
        _ = m.apply(.peer(PeerInfo(id: 3, name: "Zulu")), now: t0)
        _ = m.apply(.peer(PeerInfo(id: 2, name: "Alpha")), now: t0)
        _ = m.apply(.peer(PeerInfo(id: 1, flags: [.sos], name: "Mike")), now: t0)
        _ = m.apply(.peer(PeerInfo(id: 0xAB, name: "")), now: t0)
        XCTAssertEqual(m.sorted.map { $0.info.displayName }, ["Mike", "000000AB", "Alpha", "Zulu"])
        XCTAssertEqual(m.apply(.pong(id: 2, rttMs: 80, rssi: -70, hops: 0), now: t0),
                       [.pong(id: 2, name: "Alpha", rttMs: 80, rssi: -70, hops: 0)])
        XCTAssertEqual(m.apply(.pong(id: 0x99, rttMs: 80, rssi: -70, hops: 1), now: t0),
                       [.pong(id: 0x99, name: "00000099", rttMs: 80, rssi: -70, hops: 1)])
        m.reset()
        XCTAssertNil(m.node)
        XCTAssertTrue(m.sorted.isEmpty)
        // after a reconnect an SOS still in progress is announced again
        XCTAssertEqual(m.apply(.peer(PeerInfo(id: 1, flags: [.sos], name: "Mike")), now: t0),
                       [.sosStarted(id: 1, name: "Mike")])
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
