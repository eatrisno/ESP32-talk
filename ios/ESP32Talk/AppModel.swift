// Ties Bluetooth, audio and location together and holds what the screens show.
import Combine
import Foundation
import TalkCore
import UIKit
import UserNotifications

final class AppModel: ObservableObject {
    let ble = BLEManager()
    let location = LocationService()
    private let audio = AudioIO()

    @Published private(set) var link = LinkModel()
    /// Ticks once a second so ages on screen keep counting.
    @Published private(set) var now = Date()
    @Published private(set) var pttHeld = false
    @Published private(set) var micDenied = false
    /// A teammate's SOS the user has not looked at yet.
    @Published var sosAlert: SOSAlert?
    @Published private(set) var lastPong: String?

    struct SOSAlert: Identifiable, Equatable {
        let id: UInt32
        let name: String
    }

    private var throttle = PositionThrottle()
    private var pttSince = Date.distantPast
    private var bag = Set<AnyCancellable>()
    private var clock: Timer?

    var node: NodeState? { link.node }
    var sosActive: Bool { link.node?.flags.contains(.sos) ?? false }
    /// A USB headset on the node has the audio; the phone's microphone and speaker are not used.
    var headsetOnNode: Bool { link.node?.flags.contains(.headset) ?? false }

    init() {
        ble.onEvent = { [weak self] event in self?.handle(event) }
        ble.onSpeakerFrame = { [weak self] frame in self?.audio.play(frame) }
        ble.onLinkDown = { [weak self] in self?.linkDown() }
        audio.onMicFrame = { [weak self] data in self?.ble.sendMic(data) }

        // Views observe `ble` and `location` through this object.
        ble.objectWillChange.sink { [weak self] _ in self?.objectWillChange.send() }.store(in: &bag)
        location.objectWillChange.sink { [weak self] _ in self?.objectWillChange.send() }.store(in: &bag)
        location.$fix.sink { [weak self] fix in self?.positionChanged(fix) }.store(in: &bag)

        clock = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in
            guard let self = self else { return }
            self.now = Date()
            if let fix = self.location.fix { self.positionChanged(fix) }  // keep-alive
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
            guard ble.isReady, !sosActive, !headsetOnNode, !micDenied else { return }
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
        guard ble.isReady else { return }
        if pttHeld { ptt(false) }
        ble.send(.sos(on))
        UINotificationFeedbackGenerator().notificationOccurred(on ? .warning : .success)
    }

    func ping() {
        lastPong = nil
        ble.send(.ping)
    }

    func rename(_ name: String) -> Bool {
        guard Command.setName(name).encoded() != nil else { return false }
        ble.send(.setName(name))
        return true
    }

    func dismissSOS(_ id: UInt32) {
        link.dismissSOS(id: id)
        if sosAlert?.id == id { sosAlert = nil }
    }

    // MARK: - where is everyone

    func direction(to mate: Teammate) -> Direction? {
        Direction(from: location.fix, heading: location.heading, to: mate.info.fix)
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
            audio.capturing = !s.flags.contains(.headset) && (pttHeld || (open && s.flags.contains(.sos)))
        }
        for effect in effects {
            switch effect {
            case .sosStarted(let id, let name):
                sosAlert = SOSAlert(id: id, name: name)
                UINotificationFeedbackGenerator().notificationOccurred(.error)
                notify(title: "SOS from \(name)", body: "Open the app to see where they are.")
            case .sosCleared(let id, let name):
                if sosAlert?.id == id { sosAlert = nil }
                notify(title: "\(name) cancelled the SOS", body: "Their node is still in range.")
            case .pong(_, let name, let rtt, let rssi, let hops):
                let via = hops == 0 ? "direct" : "via \(hops) relay\(hops == 1 ? "" : "s")"
                lastPong = "\(name): \(rtt) ms, \(via), \(rssi) dBm"
            }
        }
    }

    private func linkUp() {
        throttle.reset()
        audio.start { [weak self] granted in self?.micDenied = !granted }
        if let fix = location.fix { positionChanged(fix) }
    }

    private func linkDown() {
        pttHeld = false
        audio.stop()
        link.reset()
        sosAlert = nil
        lastPong = nil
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
