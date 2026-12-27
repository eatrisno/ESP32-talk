// The Bluetooth LE protocol between the app and a node. The firmware side and the byte layouts
// are in lib/wt_core/src/phone_link.hpp; both sides are tested against the same byte vectors.
// All integers are little-endian.
import Foundation

public enum Wire {
    public static let version: UInt8 = 2
    public static let serviceUUID = "8E400001-F315-4F60-9FB8-838830DAEA50"
    public static let controlUUID = "8E400002-F315-4F60-9FB8-838830DAEA50"  // write
    public static let eventsUUID = "8E400003-F315-4F60-9FB8-838830DAEA50"   // notify
    public static let micUUID = "8E400004-F315-4F60-9FB8-838830DAEA50"      // write without response
    public static let speakerUUID = "8E400005-F315-4F60-9FB8-838830DAEA50"  // notify

    public static let sampleRate = 8000
    public static let frameSamples = 320              // 40 ms
    public static let frameBytes = frameSamples / 2   // ADPCM
    public static let audioMessageLength = 4 + frameBytes
    /// Largest write the audio needs; `maximumWriteValueLength(for: .withoutResponse)` must reach it.
    public static let minimumWriteLength = audioMessageLength
    public static let headingUnknown: UInt16 = 0xFFFF
    public static let maxNameLength = 11
    /// A text message is at most this many bytes of UTF-8 (one radio packet).
    public static let maxTextBytes = 160

    /// Bytes `text` takes on the wire.
    public static func textBytes(_ text: String) -> Int { text.utf8.count }
}

/// A GPS fix as it travels: fixed-point, as in the firmware.
public struct Fix: Equatable {
    public var latE7: Int32
    public var lonE7: Int32
    public var altM: Int16
    public var accM: UInt16          // 0xFFFF = unknown
    public var headingCdeg: UInt16   // 0.01 deg from true north, Wire.headingUnknown

    public init(latE7: Int32, lonE7: Int32, altM: Int16 = 0, accM: UInt16 = 0xFFFF,
                headingCdeg: UInt16 = Wire.headingUnknown) {
        self.latE7 = latE7
        self.lonE7 = lonE7
        self.altM = altM
        self.accM = accM
        self.headingCdeg = headingCdeg
    }

    /// From degrees and metres. Returns nil for coordinates outside the globe, NaN, or 0,0
    /// (which phones report when they have no fix).
    public init?(latitude: Double, longitude: Double, altitude: Double = 0, accuracy: Double = -1,
                 heading: Double? = nil) {
        guard latitude.isFinite, longitude.isFinite, abs(latitude) <= 90, abs(longitude) <= 180,
              !(latitude == 0 && longitude == 0) else { return nil }
        latE7 = Int32((latitude * 1e7).rounded())
        lonE7 = Int32((longitude * 1e7).rounded())
        let alt = altitude.isFinite ? altitude.rounded() : 0
        altM = Int16(max(-32768, min(32767, alt)))
        accM = accuracy.isFinite && accuracy >= 0 ? UInt16(min(65534, accuracy.rounded(.up))) : 0xFFFF
        if let h = heading, h.isFinite, h >= 0 {
            let c = (h.truncatingRemainder(dividingBy: 360) * 100).rounded()
            headingCdeg = UInt16(c >= 36000 ? 0 : c)
        } else {
            headingCdeg = Wire.headingUnknown
        }
    }

    public var latitude: Double { Double(latE7) / 1e7 }
    public var longitude: Double { Double(lonE7) / 1e7 }
    public var heading: Double? { headingCdeg == Wire.headingUnknown ? nil : Double(headingCdeg) / 100 }
    public var accuracy: Double? { accM == 0xFFFF ? nil : Double(accM) }
}

// MARK: - phone -> node

public enum Command: Equatable {
    /// Who this phone is: a number picked once (never 0) and the name the others see.
    /// Sent again to change the name.
    case hello(member: UInt32, name: String)
    case ptt(Bool)
    case position(Fix)
    case sos(Bool)
    case ping
    /// Renames the NODE (the phone's own name travels in `hello`).
    case setName(String)
    /// `id`: any number that is new for each message (the mesh uses it to drop repeats).
    case text(id: UInt32, String)
    /// A buzz for one person ("are you there?"), or with `answer` their phone's automatic reply.
    /// Five bytes on the air instead of a sentence.
    case buzz(id: UInt32, target: UInt32, answer: Bool)

    /// A name the node accepts: 1 to 11 printable ASCII characters.
    public static func validName(_ name: String) -> Bool {
        let bytes = Array(name.utf8)
        return !bytes.isEmpty && bytes.count <= Wire.maxNameLength && bytes.allSatisfy { $0 >= 0x20 && $0 <= 0x7E }
    }

    /// Bytes for the control characteristic; nil for what the node would refuse (a bad name,
    /// member id 0, an empty or too long text).
    public func encoded() -> Data? {
        var w = ByteWriter()
        switch self {
        case .hello(let member, let name):
            guard member != 0, Command.validName(name) else { return nil }
            w.u8(0x01); w.u8(Wire.version); w.u32(member); w.bytes.append(contentsOf: Array(name.utf8))
        case .ptt(let on):
            w.u8(0x02); w.u8(on ? 1 : 0)
        case .position(let f):
            w.u8(0x03); w.fix(f)
        case .sos(let on):
            w.u8(0x04); w.u8(on ? 1 : 0)
        case .ping:
            w.u8(0x05)
        case .setName(let name):
            guard Command.validName(name) else { return nil }
            w.u8(0x06); w.bytes.append(contentsOf: Array(name.utf8))
        case .text(let id, let text):
            let bytes = Array(text.utf8)
            guard !bytes.isEmpty, bytes.count <= Wire.maxTextBytes else { return nil }
            w.u8(0x07); w.u32(id); w.bytes.append(contentsOf: bytes)
        case .buzz(let id, let target, let answer):
            guard target != 0 else { return nil }
            w.u8(0x07); w.u32(id); w.u8(answer ? 0x02 : 0x01); w.u32(target)
        }
        return Data(w.bytes)
    }
}

// MARK: - node -> phone

public struct StateFlags: OptionSet, Equatable {
    public let rawValue: UInt8
    public init(rawValue: UInt8) { self.rawValue = rawValue }
    /// The node wants microphone audio from this phone now (its PTT is held, or its SOS is on).
    public static let micOpen = StateFlags(rawValue: 0x01)
    /// This phone's own SOS is on.
    public static let sos = StateFlags(rawValue: 0x02)
    public static let sending = StateFlags(rawValue: 0x04)
    public static let receiving = StateFlags(rawValue: 0x08)
    /// A USB headset is plugged into the node and has the audio; the phone's is not used.
    public static let headset = StateFlags(rawValue: 0x10)
    /// Somebody else on this node holds the microphone.
    public static let busy = StateFlags(rawValue: 0x20)
    /// The node's SOS alert is on (this phone's, or another member's, or its button).
    public static let nodeSOS = StateFlags(rawValue: 0x40)
}

public struct PeerFlags: OptionSet, Equatable {
    public let rawValue: UInt8
    public init(rawValue: UInt8) { self.rawValue = rawValue }
    public static let talking = PeerFlags(rawValue: 0x01)
    /// The node's SOS alert is being received.
    public static let sos = PeerFlags(rawValue: 0x02)
    public static let paired = PeerFlags(rawValue: 0x08)
}

public struct MemberFlags: OptionSet, Equatable {
    public let rawValue: UInt8
    public init(rawValue: UInt8) { self.rawValue = rawValue }
    public static let talking = MemberFlags(rawValue: 0x01)
    public static let sos = MemberFlags(rawValue: 0x02)
    public static let hasFix = MemberFlags(rawValue: 0x04)
    /// On the same node as this phone.
    public static let local = MemberFlags(rawValue: 0x08)
}

public struct NodeState: Equatable {
    public var version: UInt8
    public var selfID: UInt32
    public var channel: UInt8
    public var flags: StateFlags
    public var voltageMV: UInt16   // 0 = not measured
    public var sosPeer: UInt32     // 0 = none
    public var name: String
}

/// Another node (a radio).
public struct PeerInfo: Equatable {
    public var id: UInt32
    public var flags: PeerFlags
    public var rssi: Int8          // dBm of the last packet heard directly
    public var hops: UInt8         // 0 = direct
    public var ageS: UInt16        // seconds since anything was heard
    public var voltageMV: UInt16
    public var name: String
    /// The node this one is heard through; nil when it is heard directly.
    public var relayID: UInt32?

    public init(id: UInt32, flags: PeerFlags = [], rssi: Int8 = 0, hops: UInt8 = 0, ageS: UInt16 = 0,
                voltageMV: UInt16 = 0, name: String = "", relayID: UInt32? = nil) {
        self.relayID = relayID
        self.id = id
        self.flags = flags
        self.rssi = rssi
        self.hops = hops
        self.ageS = ageS
        self.voltageMV = voltageMV
        self.name = name
    }

    /// Name to show: the node's name, or its id when it has none.
    public var displayName: String { name.isEmpty ? String(format: "%08X", id) : name }
}

/// A person: a phone linked to a node.
public struct MemberInfo: Equatable {
    public var node: UInt32
    public var member: UInt32
    public var flags: MemberFlags
    public var ageS: UInt16        // seconds since the member was last announced
    public var name: String
    public var fix: Fix?
    public var posAgeS: UInt16

    public init(node: UInt32, member: UInt32, flags: MemberFlags = [], ageS: UInt16 = 0, name: String = "",
                fix: Fix? = nil, posAgeS: UInt16 = 0) {
        self.node = node
        self.member = member
        self.flags = flags
        self.ageS = ageS
        self.name = name
        self.fix = fix
        self.posAgeS = posAgeS
    }

    public var displayName: String { name.isEmpty ? String(format: "%08X", member) : name }
}

public enum Event: Equatable {
    case state(NodeState)
    case peer(PeerInfo)
    case peerGone(UInt32)
    case pong(id: UInt32, rttMs: UInt16, rssi: Int8, hops: UInt8)
    /// `ageS`: how long the node held the message before this phone took it.
    case text(node: UInt32, member: UInt32, msgID: UInt32, ageS: UInt16, text: String)
    case member(MemberInfo)
    case memberGone(UInt32)
    /// `from` buzzed `target`, or (`answer`) `from`'s phone confirms it got `target`'s buzz.
    case buzz(node: UInt32, from: UInt32, msgID: UInt32, target: UInt32, answer: Bool)

    /// Parses one notification of the events characteristic. nil for anything malformed or of a
    /// type this version does not know (a newer firmware may send more).
    public init?(data: Data) {
        var r = ByteReader(data)
        guard let type = r.u8() else { return nil }
        switch type {
        case 0x81:
            guard r.remaining == 25, let ver = r.u8(), let id = r.u32(), let ch = r.u8(), let fl = r.u8(),
                  let mv = r.u16(), let sos = r.u32(), let name = r.name() else { return nil }
            self = .state(NodeState(version: ver, selfID: id, channel: ch, flags: StateFlags(rawValue: fl),
                                    voltageMV: mv, sosPeer: sos, name: name))
        case 0x82:
            guard r.remaining == 27, let id = r.u32(), let fl = r.u8(), let rssi = r.u8(),
                  let hops = r.u8(), let age = r.u16(), let mv = r.u16(), let name = r.name(), let relay = r.u32()
            else { return nil }
            self = .peer(PeerInfo(id: id, flags: PeerFlags(rawValue: fl), rssi: Int8(bitPattern: rssi), hops: hops,
                                  ageS: age, voltageMV: mv, name: name, relayID: hops > 0 && relay != 0 ? relay : nil))
        case 0x83:
            guard r.remaining == 4, let id = r.u32() else { return nil }
            self = .peerGone(id)
        case 0x84:
            guard r.remaining == 8, let id = r.u32(), let rtt = r.u16(), let rssi = r.u8(), let hops = r.u8()
            else { return nil }
            self = .pong(id: id, rttMs: rtt, rssi: Int8(bitPattern: rssi), hops: hops)
        case 0x85:
            guard r.remaining > 14, r.remaining <= 14 + Wire.maxTextBytes, let node = r.u32(), let member = r.u32(),
                  let id = r.u32(), let age = r.u16() else { return nil }
            let body = r.rest()
            if body.count == 5, body[0] == 0x01 || body[0] == 0x02 {
                let target = UInt32(body[1]) | UInt32(body[2]) << 8 | UInt32(body[3]) << 16 | UInt32(body[4]) << 24
                self = .buzz(node: node, from: member, msgID: id, target: target, answer: body[0] == 0x02)
                return
            }
            // Lossy on purpose: a message cut in the middle of a character still shows.
            self = .text(node: node, member: member, msgID: id, ageS: age, text: String(decoding: body, as: UTF8.self))
        case 0x86:
            guard r.remaining == 23 || r.remaining == 39, let node = r.u32(), let member = r.u32(), let fl = r.u8(),
                  let age = r.u16(), let name = r.name() else { return nil }
            var m = MemberInfo(node: node, member: member, flags: MemberFlags(rawValue: fl), ageS: age, name: name)
            if m.flags.contains(.hasFix) {
                guard let f = r.fix(), let pa = r.u16() else { return nil }
                m.fix = f
                m.posAgeS = pa
            }
            guard r.remaining == 0 else { return nil }
            self = .member(m)
        case 0x87:
            guard r.remaining == 4, let id = r.u32() else { return nil }
            self = .memberGone(id)
        default:
            return nil
        }
    }
}

// MARK: - audio

/// One 40 ms voice frame as it travels in either direction: seq(1) predictor(2) index(1) data(160).
/// The codec state before the first sample travels with it, so a lost frame costs only itself.
public struct AudioFrame: Equatable {
    public var seq: UInt8
    public var state: ADPCMState
    public var data: [UInt8]

    public init(seq: UInt8, state: ADPCMState, data: [UInt8]) {
        self.seq = seq
        self.state = state
        self.data = data
    }

    public init?(data message: Data) {
        guard message.count == Wire.audioMessageLength else { return nil }
        var r = ByteReader(message)
        guard let seq = r.u8(), let pred = r.u16(), let idx = r.u8(), idx <= 88 else { return nil }
        self.seq = seq
        self.state = ADPCMState(predictor: Int16(bitPattern: pred), index: Int8(idx))
        self.data = r.rest()
    }

    public func encoded() -> Data {
        var w = ByteWriter()
        w.u8(seq)
        w.u16(UInt16(bitPattern: state.predictor))
        w.u8(UInt8(state.index))
        w.bytes.append(contentsOf: data)
        return Data(w.bytes)
    }

    /// The frame's 320 samples.
    public func samples() -> [Int16] {
        var st = state
        return ADPCM.decode(data, state: &st)
    }
}

/// Cuts microphone samples (8 kHz mono) into 40 ms frames ready to write to the mic characteristic.
public struct MicFramer {
    private var pending: [Int16] = []
    private var state = ADPCMState()
    private var seq: UInt8 = 0

    public init() {}

    /// Start of a new over: drop the unfinished frame and start the codec clean.
    public mutating func reset() {
        pending.removeAll(keepingCapacity: true)
        state = ADPCMState()
    }

    public mutating func append(_ samples: [Int16]) -> [Data] {
        pending.append(contentsOf: samples)
        var out: [Data] = []
        while pending.count >= Wire.frameSamples {
            let frame = Array(pending[0..<Wire.frameSamples])
            pending.removeFirst(Wire.frameSamples)
            let before = state
            let bytes = ADPCM.encode(frame, state: &state)
            out.append(AudioFrame(seq: seq, state: before, data: bytes).encoded())
            seq &+= 1
        }
        return out
    }
}

// MARK: - bytes

struct ByteWriter {
    var bytes: [UInt8] = []
    mutating func u8(_ v: UInt8) { bytes.append(v) }
    mutating func u16(_ v: UInt16) { bytes.append(UInt8(v & 0xFF)); bytes.append(UInt8(v >> 8)) }
    mutating func u32(_ v: UInt32) { u16(UInt16(v & 0xFFFF)); u16(UInt16(v >> 16)) }
    mutating func fix(_ f: Fix) {
        u32(UInt32(bitPattern: f.latE7))
        u32(UInt32(bitPattern: f.lonE7))
        u16(UInt16(bitPattern: f.altM))
        u16(f.accM)
        u16(f.headingCdeg)
    }
}

struct ByteReader {
    private let bytes: [UInt8]
    private var pos = 0
    init(_ data: Data) { bytes = [UInt8](data) }
    var remaining: Int { bytes.count - pos }
    mutating func u8() -> UInt8? {
        guard remaining >= 1 else { return nil }
        defer { pos += 1 }
        return bytes[pos]
    }
    mutating func u16() -> UInt16? {
        guard let lo = u8(), let hi = u8() else { return nil }
        return UInt16(lo) | (UInt16(hi) << 8)
    }
    mutating func u32() -> UInt32? {
        guard let lo = u16(), let hi = u16() else { return nil }
        return UInt32(lo) | (UInt32(hi) << 16)
    }
    mutating func fix() -> Fix? {
        guard let lat = u32(), let lon = u32(), let alt = u16(), let acc = u16(), let h = u16() else { return nil }
        return Fix(latE7: Int32(bitPattern: lat), lonE7: Int32(bitPattern: lon), altM: Int16(bitPattern: alt),
                   accM: acc, headingCdeg: h)
    }
    /// 12 bytes, zero-padded.
    mutating func name() -> String? {
        guard remaining >= 12 else { return nil }
        let raw = bytes[pos..<pos + 12].prefix { $0 != 0 }
        pos += 12
        return String(decoding: raw, as: UTF8.self)
    }
    mutating func rest() -> [UInt8] {
        defer { pos = bytes.count }
        return Array(bytes[pos...])
    }
}
