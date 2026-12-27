// What the app knows from the node: its state, the teammates, and who is calling for help.
// Pure state: the app feeds it events and a clock, and draws what it holds.
import Foundation

public struct Teammate: Equatable, Identifiable {
    public var info: PeerInfo
    /// When this report arrived (the ages inside `info` count from then).
    public var receivedAt: Date

    public var id: UInt32 { info.id }

    /// Seconds since the node last heard this teammate.
    public func silence(now: Date) -> Double { Double(info.ageS) + max(0, now.timeIntervalSince(receivedAt)) }
    /// Seconds since the teammate's GPS fix was taken.
    public func positionAge(now: Date) -> Double { Double(info.posAgeS) + max(0, now.timeIntervalSince(receivedAt)) }
    /// Beacons come every 5 s; three missed in a row is "lost", as on the node.
    public func online(now: Date) -> Bool { silence(now: now) < 15 }
}

public enum LinkEffect: Equatable {
    case sosStarted(id: UInt32, name: String)
    case sosCleared(id: UInt32, name: String)
    case pong(id: UInt32, name: String, rttMs: UInt16, rssi: Int8, hops: UInt8)
}

public struct LinkModel {
    public private(set) var node: NodeState?
    public private(set) var teammates: [UInt32: Teammate] = [:]
    private var sosIDs: Set<UInt32> = []
    /// A report this recent means the node is hearing the teammate now (beacons come every 5 s).
    static let freshSeconds: UInt16 = 6

    public init() {}

    /// Bluetooth link lost: nothing we knew is current any more.
    public mutating func reset() {
        node = nil
        teammates.removeAll()
        sosIDs.removeAll()
    }

    /// Applies one event; returns what the user should be told about.
    public mutating func apply(_ event: Event, now: Date) -> [LinkEffect] {
        var effects: [LinkEffect] = []
        switch event {
        case .state(let s):
            node = s
        case .peer(let p):
            teammates[p.id] = Teammate(info: p, receivedAt: now)
            let sos = p.flags.contains(.sos)
            if sos && !sosIDs.contains(p.id) {
                sosIDs.insert(p.id)
                effects.append(.sosStarted(id: p.id, name: p.displayName))
            } else if !sos && sosIDs.contains(p.id) && p.ageS <= LinkModel.freshSeconds {
                // Only a teammate we still hear can have called its SOS off. One that walked
                // out of range also loses the flag on the node (after 8-10 s of silence), and
                // that must never read as "they are OK".
                sosIDs.remove(p.id)
                effects.append(.sosCleared(id: p.id, name: p.displayName))
            }
        case .peerGone(let id):
            // A teammate in distress stays on screen with its last position: that is when the
            // last known place matters most.
            if !sosIDs.contains(id) { teammates[id] = nil }
        case .pong(let id, let rtt, let rssi, let hops):
            let name = teammates[id]?.info.displayName ?? String(format: "%08X", id)
            effects.append(.pong(id: id, name: name, rttMs: rtt, rssi: rssi, hops: hops))
        }
        return effects
    }

    /// The user dismissed a teammate's SOS that will never be cleared (it went out of range).
    public mutating func dismissSOS(id: UInt32) {
        sosIDs.remove(id)
        if var t = teammates[id] {
            t.info.flags.remove(.sos)
            teammates[id] = t
        }
    }

    /// Teammates calling for help, then the rest; within each group by name.
    public var sorted: [Teammate] {
        teammates.values.sorted { a, b in
            let sa = sosIDs.contains(a.id), sb = sosIDs.contains(b.id)
            if sa != sb { return sa }
            if a.info.displayName != b.info.displayName { return a.info.displayName < b.info.displayName }
            return a.id < b.id
        }
    }

    public var inDistress: [Teammate] { sorted.filter { sosIDs.contains($0.id) } }
    public var talking: [Teammate] { sorted.filter { $0.info.flags.contains(.talking) } }
    public func isInDistress(_ id: UInt32) -> Bool { sosIDs.contains(id) }
}

/// Decides when the phone's position is worth sending to the node: at once when it moved or
/// turned, and every few seconds anyway so the node knows the fix is still current.
public struct PositionThrottle {
    public var minInterval: TimeInterval = 1
    public var keepAlive: TimeInterval = 3
    public var moveMetres: Double = 5
    public var turnDegrees: Double = 15

    private var last: Fix?
    private var lastSent: Date?

    public init() {}

    public mutating func reset() {
        last = nil
        lastSent = nil
    }

    public mutating func shouldSend(_ fix: Fix, now: Date) -> Bool {
        guard let prev = last, let sent = lastSent else {
            last = fix
            lastSent = now
            return true
        }
        let dt = now.timeIntervalSince(sent)
        if dt < minInterval { return false }
        var changed = Geo.distance(from: prev, to: fix) >= moveMetres
        if let a = prev.heading, let b = fix.heading {
            changed = changed || abs(Geo.turn(bearing: b, heading: a)) >= turnDegrees
        } else if (prev.heading == nil) != (fix.heading == nil) {
            changed = true
        }
        if changed || dt >= keepAlive {
            last = fix
            lastSent = now
            return true
        }
        return false
    }
}
