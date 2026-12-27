// Ties Bluetooth, audio and location together and holds what the screens show.
import AudioToolbox
import Combine
import Foundation
import TalkCore
import UIKit
import UserNotifications

final class AppModel: ObservableObject {
    let ble = BLEManager()
    let location = LocationService()
    private let audio = AudioIO()
    private let motion = MotionService()

    @Published private(set) var link = LinkModel()
    /// Ticks once a second so ages on screen keep counting.
    @Published private(set) var now = Date()
    @Published private(set) var pttHeld = false
    @Published private(set) var micDenied = false
    /// A teammate's SOS the user has not looked at yet.
    @Published var sosAlert: SOSAlert?
    @Published private(set) var lastPong: String?
    /// Sound from the loudspeaker (true) or the earpiece (false).
    @Published var speakerOn: Bool = UserDefaults.standard.object(forKey: "speakerOn") as? Bool ?? true {
        didSet {
            UserDefaults.standard.set(speakerOn, forKey: "speakerOn")
            audio.loudspeaker = speakerOn
        }
    }
    /// Watch the accelerometer for a fall while a node is linked.
    @Published var fallDetection: Bool = UserDefaults.standard.bool(forKey: "fallDetection") {
        didSet {
            UserDefaults.standard.set(fallDetection, forKey: "fallDetection")
            updateFallWatch()
        }
    }
    /// One-tap messages on the Talk screen. Short on purpose: a short text is a short packet.
    @Published var quickTexts: [String] = UserDefaults.standard.stringArray(forKey: "quickTexts") ?? AppModel.defaultQuickTexts {
        didSet { UserDefaults.standard.set(quickTexts, forKey: "quickTexts") }
    }
    /// Draw the radar, faded, behind the messages on the Talk screen.
    @Published var radarBehindChat: Bool = UserDefaults.standard.object(forKey: "radarBehindChat") as? Bool ?? true {
        didSet { UserDefaults.standard.set(radarBehindChat, forKey: "radarBehindChat") }
    }
    /// Coarser GPS while standing still, no compass or GPS when nothing needs them.
    @Published var batterySaver: Bool = UserDefaults.standard.object(forKey: "batterySaver") as? Bool ?? true {
        didSet {
            UserDefaults.standard.set(batterySaver, forKey: "batterySaver")
            location.saver = batterySaver
        }
    }
    static let defaultQuickTexts = ["OK", "On my way", "Where are you?", "Come to me", "Wait for me", "Need help"]
    /// Who was buzzed last and what came of it ("Buzzed Budi…", "Budi got your buzz").
    @Published private(set) var buzzNote: String?
    private var buzzNoteUntil = Date.distantPast
    /// The SOS button was used and the node has not confirmed yet: true = switching on.
    @Published private(set) var sosPending: Bool?
    private var sosPendingSince = Date.distantPast
    /// The node did not answer an SOS command: shown until the next attempt.
    @Published private(set) var sosProblem: String?

    /// Seconds left before a suspected fall sends the SOS; nil when no countdown runs.
    @Published private(set) var fallCountdown: Int?
    var fallDetectionAvailable: Bool { motion.available }
    static let fallCountdownSeconds = 30

    struct SOSAlert: Identifiable, Equatable {
        let id: UInt64
        let name: String
    }

    /// The name the others see for this phone (1 to 11 plain characters).
    @Published private(set) var myName: String
    /// This phone's identity in the group: a random number picked at first launch.
    let memberID: UInt32

    private var throttle = PositionThrottle()
    private var pttSince = Date.distantPast
    private var bag = Set<AnyCancellable>()
    private var clock: Timer?

    var node: NodeState? { link.node }
    /// This person's own SOS.
    var sosActive: Bool { link.node?.flags.contains(.sos) ?? false }
    /// The node's alert is on although this person did not start it (someone sharing the node,
    /// or its button).
    var nodeSOSByOthers: Bool { !sosActive && (link.node?.flags.contains(.nodeSOS) ?? false) }
    /// Somebody else on this node holds the microphone.
    var micBusy: Bool { link.node?.flags.contains(.busy) ?? false }
    /// A USB headset on the node has the microphone; this phone still plays what the group says.
    var headsetOnNode: Bool { link.node?.flags.contains(.headset) ?? false }

    init() {
        let defaults = UserDefaults.standard
        var id = UInt32(truncatingIfNeeded: defaults.integer(forKey: "memberID"))
        if id == 0 {
            id = UInt32.random(in: 1...UInt32.max)
            defaults.set(Int(id), forKey: "memberID")
        }
        memberID = id
        let saved = defaults.string(forKey: "myName") ?? ""
        myName = Command.validName(saved) ? saved : String(format: "P-%04X", id & 0xFFFF)
        ble.hello = .hello(member: memberID, name: myName)
        link.myMember = memberID
        ble.onEvent = { [weak self] event in self?.handle(event) }
        ble.onSpeakerFrame = { [weak self] frame in self?.audio.play(frame) }
        ble.onLinkDown = { [weak self] in self?.linkDown() }
        audio.onMicFrame = { [weak self] data in self?.ble.sendMic(data) }
        audio.loudspeaker = speakerOn
        motion.onFallSuspected = { [weak self] in self?.fallSuspected() }

        // Views observe `ble` and `location` through this object.
        ble.objectWillChange.sink { [weak self] _ in self?.objectWillChange.send() }.store(in: &bag)
        location.objectWillChange.sink { [weak self] _ in self?.objectWillChange.send() }.store(in: &bag)
        location.$fix.sink { [weak self] fix in self?.positionChanged(fix) }.store(in: &bag)

        location.saver = batterySaver
        let nc = NotificationCenter.default
        nc.addObserver(forName: UIApplication.didEnterBackgroundNotification, object: nil, queue: .main) { [weak self] _ in
            self?.location.foreground = false
        }
        nc.addObserver(forName: UIApplication.willEnterForegroundNotification, object: nil, queue: .main) { [weak self] _ in
            self?.location.foreground = true
        }

        clock = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in
            guard let self = self else { return }
            self.now = Date()
            // Standing still: the node hears from us every 10 s instead of every 3.
            self.throttle.keepAlive = (self.batterySaver && self.location.still && !self.sosActive) ? 10 : 3
            self.location.urgent = self.sosActive || !self.link.inDistress.isEmpty
            if let fix = self.location.fix { self.positionChanged(fix) }  // keep-alive
            self.tickFallCountdown()
            if self.buzzNote != nil && self.now > self.buzzNoteUntil { self.buzzNote = nil }
            self.checkSOSPending()
            for effect in self.link.tick(now: self.now) { self.handle(effect) }
        }
    }

    /// Called once the first screen is up: ask for what the app needs.
    func start() {
        location.start()
        UNUserNotificationCenter.current().requestAuthorization(options: [.alert, .sound]) { _, _ in }
    }

    // MARK: - talk

    func ptt(_ down: Bool) {
        guard down != pttHeld else { return }
        if down {
            guard ble.isReady, !sosActive, !nodeSOSByOthers, !micBusy, !micDenied else { return }
            pttHeld = true
            pttSince = Date()
            ble.send(.ptt(true))
            audio.capturing = true
            UIImpactFeedbackGenerator(style: .medium).impactOccurred()
        } else {
            pttHeld = false
            ble.send(.ptt(false))
            audio.capturing = sosActive
        }
    }

    func setSOS(_ on: Bool) {
        guard ble.isReady else {
            sosProblem = "No node connected: the SOS cannot go out."
            return
        }
        if pttHeld { ptt(false) }
        ble.send(.sos(on))
        sosPending = on
        sosPendingSince = Date()
        sosProblem = nil
        UINotificationFeedbackGenerator().notificationOccurred(on ? .warning : .success)
    }

    /// The node answers an SOS command with its new state within a moment. If it has not after
    /// 2 s, send it again; after 6 s say so instead of leaving the button looking dead.
    private func checkSOSPending() {
        guard let want = sosPending else { return }
        if (want && sosActive) || (!want && !sosActive && !nodeSOSByOthers) {
            sosPending = nil
            return
        }
        let waited = now.timeIntervalSince(sosPendingSince)
        if waited > 6 {
            sosPending = nil
            sosProblem = want ? "The node did not confirm the SOS. Check the connection and try again."
                              : "The node did not confirm the cancel. Try again."
        } else if waited > 2, ble.isReady {
            ble.send(.sos(want))
        }
    }

    /// Buzz one person: their phone vibrates and rings, and answers by itself.
    func buzz(_ mate: Teammate) {
        guard ble.isReady, let command = link.buzz(mate, id: UInt32.random(in: 1...UInt32.max), now: Date()) else { return }
        ble.send(command)
        UIImpactFeedbackGenerator(style: .rigid).impactOccurred()
        showBuzzNote("Buzzed \(mate.name)…", seconds: 8)
    }

    private func showBuzzNote(_ text: String, seconds: TimeInterval) {
        buzzNote = text
        buzzNoteUntil = Date().addingTimeInterval(seconds)
    }

    /// Sends a text to everyone. False if it is empty, too long, or there is no node.
    func sendText(_ text: String) -> Bool {
        guard ble.isReady, let command = link.compose(text, id: UInt32.random(in: 1...UInt32.max), now: Date())
        else { return false }
        ble.send(command)
        return true
    }

    // MARK: - fall detection

    private func updateFallWatch() {
        if fallDetection && ble.isReady && !sosActive {  // one's own SOS; somebody else's is no reason to stop
            motion.start()
        } else {
            motion.stop()
        }
    }

    private func fallSuspected() {
        guard fallCountdown == nil, ble.isReady, !sosActive else { return }
        fallCountdown = Self.fallCountdownSeconds
        notify(title: "Did you fall?", body: "SOS goes out in \(Self.fallCountdownSeconds) seconds. Open the app and tap I'm OK to stop it.")
        AudioServicesPlayAlertSound(kSystemSoundID_Vibrate)
    }

    /// "I'm OK".
    func cancelFallCountdown() {
        fallCountdown = nil
    }

    private func tickFallCountdown() {
        guard let left = fallCountdown else { return }
        if left <= 1 {
            fallCountdown = nil
            setSOS(true)
        } else {
            fallCountdown = left - 1
            AudioServicesPlayAlertSound(kSystemSoundID_Vibrate)  // buzz every second
        }
    }

    func ping() {
        lastPong = nil
        ble.send(.ping)
    }

    /// Changes the name the others see for this phone. False for a name the node would refuse.
    func setMyName(_ name: String) -> Bool {
        guard Command.validName(name) else { return false }
        myName = name
        UserDefaults.standard.set(name, forKey: "myName")
        ble.hello = .hello(member: memberID, name: name)
        return true
    }

    /// Renames the node.
    func rename(_ name: String) -> Bool {
        guard Command.setName(name).encoded() != nil else { return false }
        ble.send(.setName(name))
        return true
    }

    func dismissSOS(_ id: UInt64) {
        link.dismissSOS(id: id, now: Date())
        if sosAlert?.id == id { sosAlert = nil }
    }

    // MARK: - where is everyone

    func direction(to mate: Teammate) -> Direction? {
        Direction(from: location.fix, heading: location.heading, to: mate.fix)
    }

    // MARK: - events

    private func handle(_ event: Event) {
        let wasLinked = link.node != nil
        let effects = link.apply(event, now: Date())
        if case .state(let s) = event {
            if !wasLinked { linkUp() }
            // The node closes the mic by itself after a minute of talking, and opens it for an
            // SOS: follow what it says.
            let open = s.flags.contains(.micOpen)
            if pttHeld && !open && Date().timeIntervalSince(pttSince) > 1 { pttHeld = false }
            audio.capturing = pttHeld || (open && s.flags.contains(.sos))
            updateFallWatch()  // no need to watch while the SOS is already on
            if let want = sosPending, s.flags.contains(.sos) == want || (!want && !s.flags.contains(.nodeSOS)) {
                sosPending = nil
            }
        }
        for effect in effects { handle(effect) }
    }

    private func handle(_ effect: LinkEffect) {
        do {
            switch effect {
            case .lostContact(let id, let name):
                var where_ = ""
                if let mate = link.teammate(id), let d = direction(to: mate) {
                    where_ = " Last seen \(Geo.formatDistance(d.distance)) \(Geo.compassPoint(d.bearing)) of you."
                }
                showBuzzNote("Lost contact with \(name).\(where_)", seconds: 20)
                UINotificationFeedbackGenerator().notificationOccurred(.warning)
                notify(title: "Lost contact with \(name)", body: "Out of radio range.\(where_) Their last position stays on the radar.")
            case .backInRange(_, let name):
                showBuzzNote("\(name) is back in range", seconds: 8)
                UIImpactFeedbackGenerator(style: .light).impactOccurred()
            case .sosStarted(let id, let name):
                sosAlert = SOSAlert(id: id, name: name)
                UINotificationFeedbackGenerator().notificationOccurred(.error)
                notify(title: "SOS from \(name)", body: "Open the app to see where they are.")
            case .sosCleared(let id, let name):
                if sosAlert?.id == id { sosAlert = nil }
                notify(title: "\(name) cancelled the SOS", body: "They are still in range.")
            case .text(let name, let text):
                notify(title: name, body: text)
            case .buzzed(let name, let reply):
                ble.send(reply)
                AudioServicesPlayAlertSound(kSystemSoundID_Vibrate)
                AudioServicesPlaySystemSound(1005)  // short alarm tone; silent switch still vibrates
                showBuzzNote("\(name) buzzed you", seconds: 15)
                notify(title: "\(name) buzzed you", body: "Open the app to answer or see where they are.")
            case .buzzAnswered(let name):
                UINotificationFeedbackGenerator().notificationOccurred(.success)
                showBuzzNote("\(name) got your buzz", seconds: 8)
            case .pong(_, let name, let rtt, let rssi, let hops):
                let via = hops == 0 ? "direct" : "via \(hops) relay\(hops == 1 ? "" : "s")"
                lastPong = "\(name): \(rtt) ms, \(via), \(rssi) dBm"
            }
        }
    }

    private func linkUp() {
        location.linked = true
        throttle.reset()
        audio.start { [weak self] granted in self?.micDenied = !granted }
        if let fix = location.fix { positionChanged(fix) }
        updateFallWatch()
    }

    private func linkDown() {
        location.linked = false
        pttHeld = false
        audio.stop()
        link.reset()
        sosAlert = nil
        lastPong = nil
        if sosPending != nil {
            sosPending = nil
            sosProblem = "The node disconnected before it confirmed. Try again when it is back."
        }
        fallCountdown = nil  // without a node the SOS could not go out anyway
        motion.stop()
    }

    private func positionChanged(_ fix: Fix?) {
        guard let fix = fix, ble.isReady, throttle.shouldSend(fix, now: Date()) else { return }
        ble.sendUnconfirmed(.position(fix))
    }

    private func notify(title: String, body: String) {
        guard UIApplication.shared.applicationState != .active else { return }
        let content = UNMutableNotificationContent()
        content.title = title
        content.body = body
        content.sound = .default
        UNUserNotificationCenter.current().add(UNNotificationRequest(identifier: UUID().uuidString, content: content, trigger: nil))
    }
}
