// Bluetooth LE central: finds a node, connects, and moves bytes. What the bytes mean is in
// TalkCore (Wire.swift). Everything here runs on the main queue.
import Combine
import CoreBluetooth
import Foundation
import TalkCore

final class BLEManager: NSObject, ObservableObject {
    enum Status: Equatable {
        case bluetoothOff
        case unauthorized
        case idle
        case scanning
        case connecting(String)
        case securing(String)   // connected, waiting for pairing/encryption and the first state
        case ready(String)
    }

    struct FoundNode: Identifiable, Equatable {
        let id: UUID
        var name: String
        var rssi: Int
    }

    @Published private(set) var status: Status = .idle
    @Published private(set) var found: [FoundNode] = []
    /// Last problem, in words for the user. Cleared when a link comes up.
    @Published private(set) var problem: String?

    /// Who this phone is, sent to the node on every connection. Set before connecting; setting
    /// it again while linked tells the node the new name.
    var hello: Command? {
        didSet { if isReady { sendHello() } }
    }

    var onEvent: ((Event) -> Void)?
    var onSpeakerFrame: ((AudioFrame) -> Void)?
    var onLinkDown: (() -> Void)?

    var isReady: Bool {
        if case .ready = status { return true }
        return false
    }
    var hasSavedNode: Bool { !savedIDs.isEmpty }
    /// How many nodes this phone has used and will link to again by itself.
    var knownNodes: Int { savedIDs.count }

    private static let savedKey = "nodePeripheralID"
    private static let restoreID = "esp32talk.central"
    private let serviceUUID = CBUUID(string: Wire.serviceUUID)
    private let controlUUID = CBUUID(string: Wire.controlUUID)
    private let eventsUUID = CBUUID(string: Wire.eventsUUID)
    private let micUUID = CBUUID(string: Wire.micUUID)
    private let speakerUUID = CBUUID(string: Wire.speakerUUID)

    private var central: CBCentralManager!
    private var peripheral: CBPeripheral?
    private var seen: [UUID: CBPeripheral] = [:]
    private var control: CBCharacteristic?
    private var mic: CBCharacteristic?
    private var helloTimer: Timer?
    private var wantScan = false

    /// Known nodes that connection attempts are pending for; the first one in range wins.
    private var candidates: [CBPeripheral] = []
    private static let savedListKey = "nodePeripheralIDs"
    private static let maxSaved = 5

    /// The nodes this phone has linked to, newest first. The phone is linked to ONE at a time
    /// (two at once would put every word on air twice and play it twice); when that one is out
    /// of range or off, it links to whichever other known node it finds.
    private var savedIDs: [UUID] {
        get {
            let d = UserDefaults.standard
            if let list = d.stringArray(forKey: Self.savedListKey) { return list.compactMap { UUID(uuidString: $0) } }
            return d.string(forKey: Self.savedKey).flatMap { UUID(uuidString: $0) }.map { [$0] } ?? []  // before lists
        }
        set { UserDefaults.standard.set(newValue.map { $0.uuidString }, forKey: Self.savedListKey) }
    }

    private func dropCandidates() {
        for p in candidates where p !== peripheral { central.cancelPeripheralConnection(p) }
        candidates = []
    }

    override init() {
        super.init()
        #if os(iOS)
        central = CBCentralManager(delegate: self, queue: nil,
                                   options: [CBCentralManagerOptionRestoreIdentifierKey: Self.restoreID])
        #else
        central = CBCentralManager(delegate: self, queue: nil)   // the watch has no state restoration
        #endif
    }

    // MARK: - actions

    func startScan() {
        wantScan = true
        guard central.state == .poweredOn else { return }
        found = []
        seen = [:]
        central.scanForPeripherals(withServices: [serviceUUID], options: nil)
        if peripheral == nil { status = .scanning }
    }

    func stopScan() {
        wantScan = false
        if central.state == .poweredOn { central.stopScan() }
        if status == .scanning { status = .idle }
    }

    func connect(_ node: FoundNode) {
        guard let p = seen[node.id] else { return }
        stopScan()
        disconnect(forget: false)
        begin(p, name: node.name)
    }

    /// Drops the link. With `forget` the node is not reconnected to until chosen again.
    func disconnect(forget: Bool) {
        if forget {  // the node in use, or every known node when none is linked
            if let p = peripheral { savedIDs.removeAll { $0 == p.identifier } } else { savedIDs = [] }
        }
        if central.state == .poweredOn { dropCandidates() } else { candidates = [] }
        helloTimer?.invalidate()
        if let p = peripheral {
            peripheral = nil
            control = nil
            mic = nil
            central.cancelPeripheralConnection(p)
            onLinkDown?()
        }
        status = central.state == .poweredOn ? .idle : status
    }

    /// Control commands are small and must arrive: written with response.
    func send(_ command: Command) {
        guard let p = peripheral, let c = control, let data = command.encoded() else { return }
        p.writeValue(data, for: c, type: .withResponse)
    }

    /// Positions repeat every few seconds; a lost one does not matter.
    func sendUnconfirmed(_ command: Command) {
        guard isReady, let p = peripheral, let c = control, let data = command.encoded(),
              p.canSendWriteWithoutResponse else { return }
        p.writeValue(data, for: c, type: .withoutResponse)
    }

    /// One 40 ms voice frame. While the node is transmitting, its radio has less time for
    /// Bluetooth and frames go through in bursts, so a few wait here instead of being thrown
    /// away; only when more than about a third of a second has piled up do the oldest go.
    func sendMic(_ frame: Data) {
        guard isReady, mic != nil else { return }
        micQueue.append(frame)
        if micQueue.count > Self.maxMicQueue { micQueue.removeFirst(micQueue.count - Self.maxMicQueue) }
        flushMic()
    }

    private var micQueue: [Data] = []
    private static let maxMicQueue = 8

    private func flushMic() {
        guard isReady, let p = peripheral, let c = mic else {
            micQueue = []
            return
        }
        while let next = micQueue.first, p.canSendWriteWithoutResponse,
              p.maximumWriteValueLength(for: .withoutResponse) >= next.count {
            p.writeValue(next, for: c, type: .withoutResponse)
            micQueue.removeFirst()
        }
    }

    // MARK: - internals

    private func begin(_ p: CBPeripheral, name: String) {
        peripheral = p
        p.delegate = self
        status = .connecting(name)
        // No timeout: a pending connection completes whenever the node comes into range.
        central.connect(p, options: nil)
    }

    private func reconnectSaved() {
        guard peripheral == nil, candidates.isEmpty else { return }
        let known = central.retrievePeripherals(withIdentifiers: savedIDs)
        if known.count == 1 {
            begin(known[0], name: name(of: known[0]))
        } else if known.count > 1 {
            // Ask for all of them; iOS completes whichever comes into range first.
            candidates = known
            for p in known {
                p.delegate = self
                central.connect(p, options: nil)
            }
            status = .connecting("\(known.count) known nodes")
        }
    }

    private func sendHello() {
        guard let p = peripheral, let c = control, let data = hello?.encoded() else { return }
        p.writeValue(data, for: c, type: .withResponse)
    }

    private func name(of p: CBPeripheral) -> String {
        let n = p.name ?? "node"
        return n.hasPrefix("WT-") ? String(n.dropFirst(3)) : n
    }

    private func explain(_ error: Error?, duringPairing: Bool = false) -> String? {
        let refused = "Pairing was refused. Open pairing on the node (three quick BOOT clicks, or `ble pair` on its console) and try again."
        guard let error = error else { return duringPairing ? refused : nil }
        let ns = error as NSError
        if ns.domain == CBErrorDomain, ns.code == CBError.peerRemovedPairingInformation.rawValue {
            return "The node has forgotten this phone. In iOS Settings > Bluetooth, forget the WT device, open pairing on the node (three quick BOOT clicks) and connect again."
        }
        if duringPairing || ns.domain == CBATTErrorDomain {
            return refused
        }
        return ns.localizedDescription
    }
}

extension BLEManager: CBCentralManagerDelegate {
    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        switch central.state {
        case .poweredOn:
            if status == .bluetoothOff || status == .unauthorized { status = .idle }
            if wantScan { startScan() }
            reconnectSaved()
        case .unauthorized:
            status = .unauthorized
        case .poweredOff, .resetting, .unsupported, .unknown:
            candidates = []
            if peripheral != nil {
                peripheral = nil
                control = nil
                mic = nil
                onLinkDown?()
            }
            status = .bluetoothOff
        @unknown default:
            status = .bluetoothOff
        }
    }

    #if os(iOS)
    func centralManager(_ central: CBCentralManager, willRestoreState dict: [String: Any]) {
        // Relaunched in the background for a connection we had: take it over again.
        guard let restored = dict[CBCentralManagerRestoredStatePeripheralsKey] as? [CBPeripheral],
              let p = restored.first(where: { $0.state == .connected }) ?? (restored.count == 1 ? restored.first : nil)
        else { return }  // several still pending: reconnectSaved() asks for them again
        peripheral = p
        p.delegate = self
        status = p.state == .connected ? .securing(name(of: p)) : .connecting(name(of: p))
        if p.state == .connected { p.discoverServices([serviceUUID]) }
    }
    #endif

    func centralManager(_ central: CBCentralManager, didDiscover p: CBPeripheral,
                        advertisementData: [String: Any], rssi RSSI: NSNumber) {
        seen[p.identifier] = p
        var n = (advertisementData[CBAdvertisementDataLocalNameKey] as? String) ?? p.name ?? "node"
        if n.hasPrefix("WT-") { n = String(n.dropFirst(3)) }
        let node = FoundNode(id: p.identifier, name: n, rssi: RSSI.intValue)
        if let i = found.firstIndex(where: { $0.id == node.id }) {
            found[i] = node
        } else {
            found.append(node)
        }
    }

    func centralManager(_ central: CBCentralManager, didConnect p: CBPeripheral) {
        if peripheral == nil, candidates.contains(where: { $0 === p }) {
            peripheral = p          // first known node in range: use it, stop asking for the others
            dropCandidates()
        }
        guard p === peripheral else {
            central.cancelPeripheralConnection(p)  // a second known node answered: one link only
            return
        }
        status = .securing(name(of: p))
        p.discoverServices([serviceUUID])
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect p: CBPeripheral, error: Error?) {
        if let i = candidates.firstIndex(where: { $0 === p }) {
            candidates.remove(at: i)
            if candidates.isEmpty && peripheral == nil { status = .idle }
            return
        }
        guard p === peripheral else { return }
        problem = explain(error) ?? "Could not connect."
        peripheral = nil
        status = .idle
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral p: CBPeripheral, error: Error?) {
        guard p === peripheral else { return }
        helloTimer?.invalidate()
        let wasReady = isReady
        control = nil
        mic = nil
        onLinkDown?()
        if !wasReady {
            // Dropped before the link came up: almost always a pairing the node refused.
            problem = explain(error, duringPairing: true)
        }
        if savedIDs.count > 1 {
            peripheral = nil
            reconnectSaved()             // this node or any other known one, whichever is in range
        } else if savedIDs.contains(p.identifier) || wasReady {
            begin(p, name: name(of: p))  // out of range or node rebooted: wait for it
        } else {
            peripheral = nil
            status = .idle
        }
    }
}

extension BLEManager: CBPeripheralDelegate {
    func peripheralIsReady(toSendWriteWithoutResponse p: CBPeripheral) {
        if p === peripheral { flushMic() }
    }

    func peripheral(_ p: CBPeripheral, didDiscoverServices error: Error?) {
        guard let service = p.services?.first(where: { $0.uuid == serviceUUID }) else {
            problem = "This device is not a walkie-talkie node, or its firmware has no phone link."
            disconnect(forget: false)
            return
        }
        p.discoverCharacteristics([controlUUID, eventsUUID, micUUID, speakerUUID], for: service)
    }

    func peripheral(_ p: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        for c in service.characteristics ?? [] {
            switch c.uuid {
            case controlUUID: control = c
            case micUUID: mic = c
            case eventsUUID, speakerUUID: p.setNotifyValue(true, for: c)
            default: break
            }
        }
        guard control != nil else {
            problem = "The node's phone link is incomplete (firmware too old?)."
            disconnect(forget: false)
            return
        }
        // The node answers HELLO with its state once the link is encrypted. Pairing can take as
        // long as the user needs to tap "Pair", so keep asking until the state arrives.
        sendHello()
        helloTimer?.invalidate()
        helloTimer = Timer.scheduledTimer(withTimeInterval: 2, repeats: true) { [weak self] _ in
            guard let self = self, !self.isReady else { return }
            self.sendHello()
        }
    }

    func peripheral(_ p: CBPeripheral, didUpdateValueFor c: CBCharacteristic, error: Error?) {
        guard error == nil, let data = c.value else { return }
        if c.uuid == speakerUUID {
            if let frame = AudioFrame(data: data) { onSpeakerFrame?(frame) }
            return
        }
        guard c.uuid == eventsUUID, let event = Event(data: data) else { return }
        if case .state(let s) = event, !isReady {
            helloTimer?.invalidate()
            savedIDs = Array(([p.identifier] + savedIDs.filter { $0 != p.identifier }).prefix(Self.maxSaved))
            problem = nil
            status = .ready(s.name.isEmpty ? name(of: p) : s.name)
        } else if case .state(let s) = event, case .ready(let shown) = status, shown != s.name, !s.name.isEmpty {
            status = .ready(s.name)  // renamed
        }
        onEvent?(event)
    }
}
