// What the watch app knows and does: the same Bluetooth link, audio and team model as the phone
// app (BLEManager, AudioIO, LocationService and TalkCore are shared), without the phone-only parts.
import Combine
import Foundation
import TalkCore
import WatchKit

final class WatchModel: ObservableObject {
    let ble = BLEManager()
    let location = LocationService()
    private let audio = AudioIO()

    @Published private(set) var link = LinkModel()
    @Published private(set) var now = Date()
    /// The talk switch on the watch is on.
    @Published private(set) var talkOn = false
    @Published private(set) var micDenied = false
    /// One line about the last thing that happened ("Budi buzzed you").
    @Published private(set) var note: String?
    private var noteUntil = Date.distantPast

    let memberID: UInt32
    let myName: String
    static let quickTexts = ["OK", "On my way", "Where are you?", "Come to me", "Wait for me", "Need help"]

    private var throttle = PositionThrottle()
    private var talkSince = Date.distantPast
    private var bag = Set<AnyCancellable>()
    private var clock: Timer?

    var node: NodeState? { link.node }
    var sosActive: Bool { link.node?.flags.contains(.sos) ?? false }
    var nodeSOSByOthers: Bool { !sosActive && (link.node?.flags.contains(.nodeSOS) ?? false) }
    var micBusy: Bool { link.node?.flags.contains(.busy) ?? false }
    var canTalk: Bool { ble.isReady && !sosActive && !nodeSOSByOthers && !micBusy && !micDenied }

    init() {
        let defaults = UserDefaults.standard
        var id = UInt32(truncatingIfNeeded: defaults.integer(forKey: "memberID"))
        if id == 0 {
            id = UInt32.random(in: 1...UInt32.max)
            defaults.set(Int(id), forKey: "memberID")
        }
        memberID = id
        myName = String(format: "W-%04X", id & 0xFFFF)
        link.myMember = id
        ble.hello = .hello(member: id, name: myName)
        ble.onEvent = { [weak self] event in self?.handle(event) }
        ble.onSpeakerFrame = { [weak self] frame in self?.audio.play(frame) }
        ble.onLinkDown = { [weak self] in self?.linkDown() }
        audio.onMicFrame = { [weak self] data in self?.ble.sendMic(data) }
        location.saver = false   // the app only runs while it is on the wrist's screen anyway

        ble.objectWillChange.sink { [weak self] _ in self?.objectWillChange.send() }.store(in: &bag)
        location.objectWillChange.sink { [weak self] _ in self?.objectWillChange.send() }.store(in: &bag)
        location.$fix.sink { [weak self] fix in self?.positionChanged(fix) }.store(in: &bag)

        clock = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in
            guard let self = self else { return }
            self.now = Date()
            if let fix = self.location.fix { self.positionChanged(fix) }
            if self.note != nil && self.now > self.noteUntil { self.note = nil }
            for effect in self.link.tick(now: self.now) { self.handle(effect) }
        }
    }

    func start() {
        location.start()
    }

    // MARK: - actions

    func setTalk(_ on: Bool) {
        guard on != talkOn else { return }
        if on {
            guard canTalk else { return }
            talkOn = true
            talkSince = Date()
            ble.send(.ptt(true))
            audio.capturing = true
            WKInterfaceDevice.current().play(.start)
        } else {
            talkOn = false
            ble.send(.ptt(false))
            audio.capturing = sosActive
            WKInterfaceDevice.current().play(.stop)
        }
    }

    func setSOS(_ on: Bool) {
        guard ble.isReady else {
            show("No node connected", seconds: 6)
            return
        }
        if talkOn { setTalk(false) }
        ble.send(.sos(on))
        WKInterfaceDevice.current().play(on ? .notification : .success)
        show(on ? "Sending SOS…" : "Cancelling SOS…", seconds: 5)
    }

    func sendText(_ text: String) {
        guard ble.isReady, let command = link.compose(text, id: UInt32.random(in: 1...UInt32.max), now: Date()) else { return }
        ble.send(command)
        WKInterfaceDevice.current().play(.click)
        show("Sent: \(text)", seconds: 4)
    }

    func buzz(_ mate: Teammate) {
        guard ble.isReady, mate.online(now: now),
              let command = link.buzz(mate, id: UInt32.random(in: 1...UInt32.max), now: Date()) else { return }
        ble.send(command)
        WKInterfaceDevice.current().play(.click)
        show("Buzzed \(mate.name)…", seconds: 8)
    }

    func direction(to mate: Teammate) -> Direction? {
        Direction(from: location.fix, heading: location.heading, to: mate.fix)
    }

    func distanceText(_ mate: Teammate) -> String {
        if mate.isLocal { return "with you" }
        if let d = direction(to: mate) { return d.label(rssi: mate.rssi) }
        if let rssi = mate.rssi, let band = Signal.formatDistanceBand(rssi: rssi) {
            return band.hasPrefix("under") ? band : "~" + band
        }
        return "no position"
    }

    private func show(_ text: String, seconds: TimeInterval) {
        note = text
        noteUntil = Date().addingTimeInterval(seconds)
    }

    // MARK: - events

    private func handle(_ event: Event) {
        let wasLinked = link.node != nil
        let effects = link.apply(event, now: Date())
        if case .state(let s) = event {
            if !wasLinked { linkUp() }
            let open = s.flags.contains(.micOpen)
            // The node can close the microphone itself (time limit, someone's SOS).
            if talkOn && !open && Date().timeIntervalSince(talkSince) > 1 { talkOn = false }
            audio.capturing = talkOn || (open && s.flags.contains(.sos))
            location.urgent = s.flags.contains(.sos)
        }
        for effect in effects { handle(effect) }
    }

    private func handle(_ effect: LinkEffect) {
        let device = WKInterfaceDevice.current()
        switch effect {
        case .sosStarted(_, let name):
            device.play(.failure)
            show("SOS from \(name)", seconds: 60)
        case .sosCleared(_, let name):
            show("\(name) cancelled the SOS", seconds: 10)
        case .text(let name, let text):
            device.play(.notification)
            show("\(name): \(text)", seconds: 15)
        case .buzzed(let name, let reply):
            ble.send(reply)
            device.play(.notification)
            show("\(name) buzzed you", seconds: 15)
        case .buzzAnswered(let name):
            device.play(.success)
            show("\(name) got your buzz", seconds: 8)
        case .lostContact(_, let name):
            device.play(.retry)
            show("Lost contact with \(name)", seconds: 20)
        case .backInRange(_, let name):
            show("\(name) is back in range", seconds: 8)
        case .pong:
            break
        }
    }

    private func linkUp() {
        location.linked = true
        throttle.reset()
        audio.start { [weak self] granted in self?.micDenied = !granted }
        if let fix = location.fix { positionChanged(fix) }
    }

    private func linkDown() {
        location.linked = false
        talkOn = false
        audio.stop()
        link.reset()
    }

    private func positionChanged(_ fix: Fix?) {
        guard let fix = fix, ble.isReady, throttle.shouldSend(fix, now: Date()) else { return }
        ble.sendUnconfirmed(.position(fix))
    }
}
