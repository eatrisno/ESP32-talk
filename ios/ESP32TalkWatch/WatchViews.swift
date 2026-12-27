import SwiftUI
import TalkCore

/// Five pages, turned with the crown or a swipe: Talk, Team, Messages, SOS, Node.
struct WatchRootView: View {
    @EnvironmentObject var model: WatchModel

    var body: some View {
        TabView {
            TalkPage()
            TeamPage()
            MessagesPage()
            SOSPage()
            NodePage()
        }
        .tabViewStyle(.verticalPage)
    }
}

// MARK: - talk

struct TalkPage: View {
    @EnvironmentObject var model: WatchModel

    var body: some View {
        VStack(spacing: 6) {
            Text(status)
                .font(.footnote)
                .multilineTextAlignment(.center)
                .lineLimit(3)
                .foregroundColor(.secondary)
            Button(action: { model.setTalk(!model.talkOn) }) {
                ZStack {
                    Circle().fill(model.talkOn ? Color.red : (model.canTalk ? Color.accentColor : Color.gray))
                    VStack(spacing: 2) {
                        Image(systemName: model.talkOn ? "mic.fill" : "mic").font(.title2)
                        Text(model.talkOn ? "On air" : "Talk").font(.caption.weight(.semibold))
                    }
                    .foregroundColor(.white)
                }
            }
            .buttonStyle(.plain)
            .frame(width: 104, height: 104)
            .accessibilityLabel(model.talkOn ? "Stop talking" : "Talk")
        }
        .padding(.horizontal, 4)
    }

    private var status: String {
        guard model.ble.isReady else { return "Not connected. Scroll down to Node." }
        if let note = model.note { return note }
        if model.sosActive { return "Your SOS is on" }
        if model.nodeSOSByOthers { return "SOS is on at your node" }
        if model.micDenied { return "Microphone is off for this app" }
        if model.talkOn { return "Tap to stop" }
        let talkers = model.link.talking.map { $0.name }
        if !talkers.isEmpty { return talkers.joined(separator: ", ") + " talking" }
        if model.micBusy { return "Someone on your node is talking" }
        let online = model.link.sorted.filter { $0.online(now: model.now) }.count
        return online == 0 ? "Nobody else in range" : "\(online) in range"
    }
}

// MARK: - team

struct TeamPage: View {
    @EnvironmentObject var model: WatchModel

    var body: some View {
        List {
            if model.link.sorted.isEmpty {
                Text(model.ble.isReady ? "Nobody else heard yet." : "Not connected.")
                    .font(.footnote)
                    .foregroundColor(.secondary)
            }
            ForEach(model.link.sorted) { mate in
                Button(action: { model.buzz(mate) }) { row(mate) }
                    .disabled(!mate.isPerson || !mate.online(now: model.now))
            }
        }
    }

    private func row(_ mate: Teammate) -> some View {
        let direction = model.direction(to: mate)
        let online = mate.online(now: model.now)
        let sos = model.link.isInDistress(mate.id)
        return HStack(spacing: 8) {
            if let d = direction, d.reliable, let turn = d.turn {
                Image(systemName: "location.north.fill").rotationEffect(.degrees(turn))
            } else {
                Image(systemName: mate.isPerson ? "person.fill" : "antenna.radiowaves.left.and.right")
            }
            VStack(alignment: .leading, spacing: 0) {
                Text(mate.name + (sos ? "  SOS" : "")).font(.headline).foregroundColor(sos ? .red : .primary)
                Text(model.distanceText(mate) + (online ? "" : " · lost \(Geo.formatAge(mate.silence(now: model.now)))"))
                    .font(.caption2)
                    .foregroundColor(.secondary)
            }
            Spacer()
            if mate.talking { Image(systemName: "waveform").foregroundColor(.green) }
        }
        .opacity(online ? 1 : 0.6)
    }
}

// MARK: - messages

struct MessagesPage: View {
    @EnvironmentObject var model: WatchModel

    var body: some View {
        List {
            Section(header: Text("Send")) {
                ForEach(WatchModel.quickTexts, id: \.self) { text in
                    Button(text) { model.sendText(text) }.disabled(!model.ble.isReady)
                }
            }
            Section(header: Text("Latest")) {
                if model.link.messages.isEmpty {
                    Text("No messages yet.").font(.footnote).foregroundColor(.secondary)
                }
                ForEach(model.link.messages.suffix(6).reversed()) { message in
                    VStack(alignment: .leading, spacing: 0) {
                        Text(message.mine ? "Me" : message.name).font(.caption2).foregroundColor(.secondary)
                        Text(message.text).font(.footnote)
                    }
                }
            }
        }
    }
}

// MARK: - SOS

struct SOSPage: View {
    @EnvironmentObject var model: WatchModel
    @State private var pressing = false

    var body: some View {
        let on = model.sosActive || model.nodeSOSByOthers
        VStack(spacing: 8) {
            ZStack {
                Circle().fill(model.ble.isReady ? Color.red : Color.gray)
                Circle()
                    .trim(from: 0, to: pressing ? 1 : 0)
                    .stroke(Color.white, style: StrokeStyle(lineWidth: 5, lineCap: .round))
                    .rotationEffect(.degrees(-90))
                    .padding(8)
                    .animation(pressing ? .linear(duration: 2) : .easeOut(duration: 0.15), value: pressing)
                Text(on ? "OK" : "SOS").font(.system(size: 26, weight: .heavy, design: .rounded)).foregroundColor(.white)
            }
            .frame(width: 100, height: 100)
            // Two seconds of holding: a brush of a sleeve or a glove does nothing.
            .onLongPressGesture(minimumDuration: 2, maximumDistance: 40, perform: {
                model.setSOS(!on)
            }, onPressingChanged: { pressing = $0 })
            Text(on ? "Hold 2 s to cancel" : "Hold 2 s to call for help")
                .font(.footnote)
                .foregroundColor(.secondary)
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(on ? "Cancel SOS" : "Send SOS")
        .accessibilityHint("Hold for two seconds")
    }
}

// MARK: - node

struct NodePage: View {
    @EnvironmentObject var model: WatchModel

    var body: some View {
        List {
            Section(header: Text("You are \(model.myName)")) {
                Text(statusText).font(.footnote)
                if let problem = model.ble.problem {
                    Text(problem).font(.footnote).foregroundColor(.orange)
                }
            }
            if model.ble.isReady {
                Button("Disconnect", role: .destructive) { model.ble.disconnect(forget: true) }
            } else {
                Section(header: Text("Nodes nearby"),
                        footer: Text("Press BOOT three times quickly on the node to let a new watch or phone pair for two minutes.")) {
                    if model.ble.found.isEmpty {
                        Text("Searching…").font(.footnote).foregroundColor(.secondary)
                    }
                    ForEach(model.ble.found) { node in
                        Button(node.name) { model.ble.connect(node) }
                    }
                    Button("Search again") { model.ble.startScan() }
                }
            }
        }
        .onAppear { if !model.ble.isReady { model.ble.startScan() } }
    }

    private var statusText: String {
        switch model.ble.status {
        case .bluetoothOff: return "Bluetooth is off"
        case .unauthorized: return "Bluetooth is not allowed for this app"
        case .idle: return "Not connected"
        case .scanning: return "Searching for nodes"
        case .connecting(let name): return "Connecting to \(name)"
        case .securing(let name): return "Pairing with \(name)"
        case .ready(let name): return "Connected to \(name)"
        }
    }
}
