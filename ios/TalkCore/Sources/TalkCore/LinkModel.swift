// What the app knows from the node: its state, the people and nodes around, the message thread,
// and who is calling for help. Pure state: the app feeds it events and a clock, and draws what
// it holds.
import Foundation

/// One row of the team list: a person (a phone on some node), or a node nobody's phone is
/// linked to (a headset-only node).
public struct Teammate: Equatable, Identifiable {
    /// Stable key: people and nodes cannot collide.
    public let id: UInt64
    public var name: String
    public var nodeID: UInt32
    /// The node this person is on; nil for a node row, or when the node itself is not listed.
    public var nodeName: String?
    /// nil for a node row.
    public var memberID: UInt32?
    /// On the same node as this phone (so within Bluetooth range of it).
    public var isLocal: Bool
    public var talking: Bool
    public var sos: Bool
    public var fix: Fix?
    /// Radio signal of the teammate's node; nil for someone on this phone's own node.
    public var rssi: Int8?
    public var hops: UInt8
    var silenceAtReceipt: Double
    var posAgeAtReceipt: Double
    /// When this report arrived (the ages count from then).
    public var receivedAt: Date

    public var isPerson: Bool { memberID != nil }

    public static func key(member: UInt32) -> UInt64 { (1 << 32) | UInt64(member) }
    public static func key(node: UInt32) -> UInt64 { UInt64(node) }

    /// Seconds since this teammate was last heard.
    public func silence(now: Date) -> Double { silenceAtReceipt + max(0, now.timeIntervalSince(receivedAt)) }
    /// Seconds since the teammate's GPS fix was taken.
    public func positionAge(now: Date) -> Double { posAgeAtReceipt + max(0, now.timeIntervalSince(receivedAt)) }
    /// A node announces itself every 5 s; a person standing still only every 15 s, to keep the
    /// air free for voice. Three missed in a row is "lost".
    public func online(now: Date) -> Bool { silence(now: now) < (isPerson && !isLocal ? 50 : 15) }
}

/// How this phone's node reaches another node by radio.
public enum Reach: Equatable {
    /// This phone's own node.
    case mine
    /// Heard directly, at this signal strength.
    case direct(rssi: Int8)
    /// Not heard directly: packets come through another node (nil: through one we cannot name).
    case relayed(via: String?)
    /// Nothing heard for this many seconds.
    case lost(seconds: Int)
}

/// One line of the network tree: a node, or a person linked to the node above it.
public struct NetworkRow: Equatable, Identifiable {
    public let id: String
    /// 0 = this phone's node; a node heard through another is one deeper than that node;
    /// people are one deeper than their node.
    public var depth: Int
    public var name: String
    /// Set on node rows.
    public var reach: Reach?
    /// Set on person rows, and on nodes nobody's phone is linked to: the entry to open in Find.
    public var teammateID: UInt64?
    public var isMe: Bool
    public var fix: Fix?
    public var talking: Bool
    public var sos: Bool
    public var isNode: Bool { reach != nil }
}

/// One line of the message thread.
public struct ChatMessage: Equatable, Identifiable {
    public let id: Int
    /// The sender's member id; nil = written on this phone.
    public var from: UInt32?
    public var name: String
    public var text: String
    public var date: Date
    public var mine: Bool { from == nil }
}

public enum LinkEffect: Equatable {
    case text(name: String, text: String)
    /// Someone buzzed this phone: make noise, and send `reply` back so they know it arrived.
    case buzzed(by: String, reply: Command)
    /// The phone of someone we buzzed has confirmed it.
    case buzzAnswered(by: String)
    /// A person who was being heard has gone silent (out of range, behind a ridge, node off).
    case lostContact(id: UInt64, name: String)
    case backInRange(id: UInt64, name: String)
    case sosStarted(id: UInt64, name: String)
    case sosCleared(id: UInt64, name: String)
    case pong(node: UInt32, name: String, rttMs: UInt16, rssi: Int8, hops: UInt8)
}

public struct LinkModel {
    public private(set) var node: NodeState?
    /// The team, people calling for help first, then by name. Rebuilt after every event.
    public private(set) var sorted: [Teammate] = []
    /// The message thread, oldest first. Survives a Bluetooth drop; lost when the app quits.
    public private(set) var messages: [ChatMessage] = []
    /// This phone's own member id: buzzes addressed to it are ours.
    public var myMember: UInt32 = 0

    private var nodes: [UInt32: (info: PeerInfo, at: Date)] = [:]
    private var members: [UInt32: (info: MemberInfo, at: Date)] = [:]
    private var sosIDs: Set<UInt64> = []
    /// Alerts the user dismissed while they are still on; they do not come back until the
    /// SOS has been off in between.
    private var dismissed: Set<UInt64> = []
    /// Since when each node's own alert has been on, and which of those alerts a person has
    /// put their name to.
    private var nodeAlertSince: [UInt32: Date] = [:]
    private var nodeAlertClaimed: Set<UInt32> = []
    /// A person's SOS and their node's alert travel separately and arrive in either order;
    /// the alert counts as nobody's (the node's button) only after this long unclaimed.
    static let unclaimedAfter: TimeInterval = 6
    private var seenTexts: [UInt64] = []
    private var nextMessageID = 0
    static let maxMessages = 200
    /// A report this recent means the teammate is being heard now (announcements every 5 s).
    static let freshSeconds: UInt16 = 16
    /// The node forgets a silent teammate after 2 minutes; a little longer here.
    static let forgetSeconds: Double = 180
    /// A person who shared a position stays listed this long after they were last heard, so
    /// the last known place can still be walked (or ridden) to.
    static let rememberSeconds: Double = 2 * 3600
    private var lost: Set<UInt64> = []

    public init() {}

    /// Bluetooth link lost: nothing we knew about the team is current any more.
    public mutating func reset() {
        node = nil
        nodes.removeAll()
        // People with a last known position stay (see rememberSeconds); those on our own node
        // come back by themselves when the link does.
        members = members.filter { !$0.value.info.flags.contains(.local) && $0.value.info.fix != nil }
        sosIDs = sosIDs.filter { id in members.keys.contains { Teammate.key(member: $0) == id } }
        dismissed.removeAll()
        nodeAlertSince.removeAll()
        nodeAlertClaimed.removeAll()
        sorted = sorted.filter { row in row.memberID.map { members[$0] != nil } ?? false }
    }

    /// Call about once a second: notices people who have gone silent or come back.
    public mutating func tick(now: Date) -> [LinkEffect] {
        guard node != nil else { return [] }   // without our own node everyone is silent; that is not news
        var effects: [LinkEffect] = []
        for row in sorted where row.isPerson && !row.isLocal {
            let online = row.online(now: now)
            if !online && !lost.contains(row.id) {
                lost.insert(row.id)
                effects.append(.lostContact(id: row.id, name: row.name))
            } else if online && lost.contains(row.id) {
                lost.remove(row.id)
                effects.append(.backInRange(id: row.id, name: row.name))
            }
        }
        lost.formIntersection(Set(sorted.map { $0.id }))
        return effects
    }

    public func teammate(_ id: UInt64) -> Teammate? { sorted.first { $0.id == id } }
    public var inDistress: [Teammate] { sorted.filter { sosIDs.contains($0.id) } }
    public var talking: [Teammate] { sorted.filter { $0.talking } }
    public func isInDistress(_ id: UInt64) -> Bool { sosIDs.contains(id) }

    /// Applies one event; returns what the user should be told about.
    public mutating func apply(_ event: Event, now: Date) -> [LinkEffect] {
        var effects: [LinkEffect] = []
        switch event {
        case .state(let s):
            node = s
            return effects
        case .peer(let p):
            nodes[p.id] = (p, now)
        case .member(let m):
            members[m.member] = (m, now)
        case .peerGone(let id):
            // Someone in distress stays on screen with the last position: that is when the
            // last known place matters most.
            if !sosIDs.contains(Teammate.key(node: id)) { nodes[id] = nil }
        case .memberGone(let id):
            // The node has stopped hearing them. With a last known position they stay listed.
            if !sosIDs.contains(Teammate.key(member: id)),
               members[id]?.info.fix == nil || members[id]?.info.flags.contains(.local) == true { members[id] = nil }
        case .pong(let id, let rtt, let rssi, let hops):
            let name = nodes[id]?.info.displayName ?? String(format: "%08X", id)
            return [.pong(node: id, name: name, rttMs: rtt, rssi: rssi, hops: hops)]
        case .buzz(let nodeID, let from, let msgID, let target, let answer):
            let key = (UInt64(from) << 32) | UInt64(msgID)
            guard target == myMember, myMember != 0, !seenTexts.contains(key) else { return effects }
            seenTexts.append(key)
            if seenTexts.count > 64 { seenTexts.removeFirst() }
            let name = members[from]?.info.displayName ?? nodes[nodeID]?.info.displayName
                ?? String(format: "%08X", from)
            if answer {
                append(ChatMessage(id: nextMessageID, from: from, name: name, text: "Got your buzz", date: now))
                return [.buzzAnswered(by: name)]
            }
            append(ChatMessage(id: nextMessageID, from: from, name: name, text: "Buzzed you", date: now))
            // the answer reuses the asker's message number: one buzz, one answer, however often it repeats
            return [.buzzed(by: name, reply: .buzz(id: msgID, target: from, answer: true))]
        case .text(let nodeID, let member, let msgID, let ageS, let text):
            // The node drops repeats already; this covers a message delivered twice around a
            // reconnect.
            let key = (UInt64(member) << 32) | UInt64(msgID)
            guard !seenTexts.contains(key), !text.isEmpty else { return effects }
            seenTexts.append(key)
            if seenTexts.count > 64 { seenTexts.removeFirst() }
            let name = members[member]?.info.displayName ?? nodes[nodeID]?.info.displayName
                ?? String(format: "%08X", member)
            append(ChatMessage(id: nextMessageID, from: member, name: name, text: text,
                               date: now.addingTimeInterval(-Double(ageS))))
            return [.text(name: name, text: text)]
        }
        effects += rebuild(now: now)
        return effects
    }

    /// Rebuilds the team list and works out whose SOS started or was called off.
    private mutating func rebuild(now: Date) -> [LinkEffect] {
        // Entries only kept for an alert that is over, and long silent, go.
        for (id, m) in members where !sosIDs.contains(Teammate.key(member: id))
            && Double(m.info.ageS) + now.timeIntervalSince(m.at)
                > (m.info.fix != nil && !m.info.flags.contains(.local) ? LinkModel.rememberSeconds : LinkModel.forgetSeconds) {
            members[id] = nil
        }
        for (id, n) in nodes where !sosIDs.contains(Teammate.key(node: id))
            && Double(n.info.ageS) + now.timeIntervalSince(n.at) > LinkModel.forgetSeconds { nodes[id] = nil }
        var rows: [Teammate] = []
        var fresh: [UInt64: Bool] = [:]
        var nodesWithPeople: Set<UInt32> = []
        for (id, n) in nodes {
            if n.info.flags.contains(.sos) {
                if nodeAlertSince[id] == nil { nodeAlertSince[id] = now }
            } else {
                nodeAlertSince[id] = nil
                nodeAlertClaimed.remove(id)
            }
        }
        for (_, m) in members {
            nodesWithPeople.insert(m.info.node)
            if m.info.flags.contains(.sos) { nodeAlertClaimed.insert(m.info.node) }
        }
        for (_, m) in members {
            let info = m.info
            let local = info.flags.contains(.local)
            let n = nodes[info.node]
            // The node's alert without anyone's name on it (its button was used): any of the
            // people on that node may be the one.
            var nodeAlert = false
            if let since = nodeAlertSince[info.node], !nodeAlertClaimed.contains(info.node) {
                nodeAlert = now.timeIntervalSince(since) >= LinkModel.unclaimedAfter
            }
            let id = Teammate.key(member: info.member)
            rows.append(Teammate(
                id: id, name: info.displayName, nodeID: info.node, nodeName: n?.info.displayName,
                memberID: info.member, isLocal: local,
                // The member flag says who; the node flag (sent the moment talking stops) says when.
                talking: info.flags.contains(.talking) && (local || n == nil || n!.info.flags.contains(.talking))
                    && Double(info.ageS) + now.timeIntervalSince(m.at) < 20,   // nobody long silent is "talking"
                sos: info.flags.contains(.sos) || nodeAlert,
                fix: info.fix, rssi: local ? nil : n?.info.rssi, hops: n?.info.hops ?? 0,
                silenceAtReceipt: Double(info.ageS), posAgeAtReceipt: Double(info.posAgeS), receivedAt: m.at))
            fresh[id] = info.ageS <= LinkModel.freshSeconds
        }
        for (_, n) in nodes where !nodesWithPeople.contains(n.info.id) {
            let id = Teammate.key(node: n.info.id)
            rows.append(Teammate(
                id: id, name: n.info.displayName, nodeID: n.info.id, nodeName: nil, memberID: nil, isLocal: false,
                talking: n.info.flags.contains(.talking), sos: n.info.flags.contains(.sos), fix: nil,
                rssi: n.info.rssi, hops: n.info.hops,
                silenceAtReceipt: Double(n.info.ageS), posAgeAtReceipt: 0, receivedAt: n.at))
            fresh[id] = n.info.ageS <= LinkModel.freshSeconds
        }

        var effects: [LinkEffect] = []
        let present = Set(rows.map { $0.id })
        sosIDs.formIntersection(present)  // a node row that turned into people rows, and the like
        for row in rows {
            if !row.sos { dismissed.remove(row.id) }
            if row.sos && !sosIDs.contains(row.id) && !dismissed.contains(row.id) {
                sosIDs.insert(row.id)
                effects.append(.sosStarted(id: row.id, name: row.name))
            } else if !row.sos && sosIDs.contains(row.id) && fresh[row.id] == true {
                // Only someone we still hear can have called the SOS off. One who walked out of
                // range also loses the flag on the node (after 8-10 s of silence), and that
                // must never read as "they are OK".
                sosIDs.remove(row.id)
                effects.append(.sosCleared(id: row.id, name: row.name))
            }
        }
        let distress = sosIDs
        sorted = rows.sorted { a, b in
            let sa = distress.contains(a.id), sb = distress.contains(b.id)
            if sa != sb { return sa }
            if a.name != b.name { return a.name < b.name }
            return a.id < b.id
        }
        effects.sort { String(describing: $0) < String(describing: $1) }  // stable order for callers
        return effects
    }

    /// The radio network as a tree, seen from this phone's node: the nodes it hears directly,
    /// under each of them the nodes that are only reached through it, then the nodes that have
    /// gone silent. Under every node, the people linked to it and their last position.
    /// `me` and `myFix`: this phone's own name and position, shown under its node.
    public func network(now: Date, me: String, myFix: Fix?) -> [NetworkRow] {
        guard let own = node else { return [] }
        var rows: [NetworkRow] = []
        let people = sorted.filter { $0.isPerson }

        func addPeople(of nodeID: UInt32, depth: Int) {
            for p in people where p.nodeID == nodeID {
                rows.append(NetworkRow(id: "p\(p.id)", depth: depth, name: p.name, reach: nil, teammateID: p.id,
                                       isMe: false, fix: p.fix, talking: p.talking, sos: isInDistress(p.id)))
            }
        }
        let ownName = own.name.isEmpty ? String(format: "%08X", own.selfID) : own.name
        rows.append(NetworkRow(id: "n\(own.selfID)", depth: 0, name: ownName, reach: .mine, teammateID: nil,
                               isMe: false, fix: nil, talking: false, sos: own.flags.contains(.nodeSOS)))
        rows.append(NetworkRow(id: "me", depth: 1, name: me, reach: nil, teammateID: nil, isMe: true, fix: myFix,
                               talking: own.flags.contains(.micOpen), sos: own.flags.contains(.sos)))
        addPeople(of: own.selfID, depth: 1)

        let all = nodes.values.sorted { $0.info.displayName == $1.info.displayName ? $0.info.id < $1.info.id
                                                                                   : $0.info.displayName < $1.info.displayName }
        func silence(_ n: (info: PeerInfo, at: Date)) -> Double { Double(n.info.ageS) + max(0, now.timeIntervalSince(n.at)) }
        let alive = all.filter { silence($0) < 15 }
        var placed: Set<UInt32> = []

        func add(_ n: (info: PeerInfo, at: Date), depth: Int, reach: Reach) {
            placed.insert(n.info.id)
            let hasPeople = people.contains { $0.nodeID == n.info.id }
            let key = Teammate.key(node: n.info.id)
            rows.append(NetworkRow(id: "n\(n.info.id)", depth: depth, name: n.info.displayName, reach: reach,
                                   teammateID: hasPeople ? nil : key, isMe: false, fix: nil,
                                   talking: n.info.flags.contains(.talking), sos: n.info.flags.contains(.sos)))
            addPeople(of: n.info.id, depth: depth + 1)
            // nodes that are only heard through this one
            for child in alive where !placed.contains(child.info.id) && child.info.relayID == n.info.id {
                add(child, depth: depth + 1, reach: .relayed(via: n.info.displayName))
            }
        }
        for n in alive where n.info.relayID == nil && !placed.contains(n.info.id) {
            add(n, depth: 1, reach: .direct(rssi: n.info.rssi))
        }
        // relayed through a node we do not list (or through each other): still shown, unattached
        for n in alive where !placed.contains(n.info.id) {
            let via = n.info.relayID.flatMap { nodes[$0]?.info.displayName }
            add(n, depth: 1, reach: .relayed(via: via))
        }
        for n in all where !placed.contains(n.info.id) {
            add(n, depth: 1, reach: .lost(seconds: Int(silence(n))))
        }
        return rows
    }

    /// A message typed here. Returns the command to send, nil if the text is empty or too long.
    public mutating func compose(_ text: String, id: UInt32, now: Date) -> Command? {
        let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
        let command = Command.text(id: id, trimmed)
        guard command.encoded() != nil else { return nil }
        append(ChatMessage(id: nextMessageID, from: nil, name: "Me", text: trimmed, date: now))
        return command
    }

    /// Buzz one person. Returns the command to send; nil for a node row (nobody's phone there).
    public mutating func buzz(_ mate: Teammate, id: UInt32, now: Date) -> Command? {
        guard let member = mate.memberID else { return nil }
        append(ChatMessage(id: nextMessageID, from: nil, name: "Me", text: "Buzzed \(mate.name)", date: now))
        return .buzz(id: id, target: member, answer: false)
    }

    private mutating func append(_ m: ChatMessage) {
        nextMessageID += 1
        messages.append(m)
        if messages.count > LinkModel.maxMessages { messages.removeFirst(messages.count - LinkModel.maxMessages) }
    }

    /// The user has seen an SOS and put it away (for example, they went out of range for good).
    public mutating func dismissSOS(id: UInt64, now: Date) {
        guard sosIDs.contains(id) else { return }
        sosIDs.remove(id)
        dismissed.insert(id)
        _ = rebuild(now: now)
    }
}

/// Decides when the phone's position is worth sending to the node: at once when it moved or
/// turned, and every few seconds anyway so the node knows the fix is still current.
/// Decides when this phone is standing still (a lift queue, lunch, waiting for the others), so
/// GPS and position reports can slow down and speed up again the moment it moves.
public struct StillnessDetector {
    public var afterSeconds: TimeInterval = 120
    public var moveMetres: Double = 20       // beyond GPS wobble
    public var movingSpeed: Double = 1.5     // m/s: a slow walk

    private var anchor: Fix?
    private var since: Date?

    public init() {}

    /// Feed every position; `speed` in m/s when the phone reports one. True while still.
    public mutating func update(_ fix: Fix, speed: Double?, now: Date) -> Bool {
        let moved = anchor.map { Geo.distance(from: $0, to: fix) >= moveMetres } ?? true
        if moved || (speed ?? 0) >= movingSpeed {
            anchor = fix
            since = now
            return false
        }
        return now.timeIntervalSince(since ?? now) >= afterSeconds
    }

    public mutating func reset() {
        anchor = nil
        since = nil
    }
}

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
