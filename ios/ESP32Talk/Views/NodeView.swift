import SwiftUI
import TalkCore

/// Settings: your name, the node this phone talks through, fall detection.
struct NodeView: View {
    @EnvironmentObject var model: AppModel
    @State private var newName = ""
    @State private var nameRefused = false
    @State private var myNewName = ""
    @State private var myNameRefused = false

    var body: some View {
        NavigationView {
            VStack(spacing: 0) {
                LinkBanner()
                List {
                    if let problem = model.ble.problem {
                        Section {
                            Label(problem, systemImage: "exclamationmark.triangle")
                                .foregroundColor(.orange)
                                .font(.subheadline)
                        }
                    }
                    Section(header: Text("You"),
                            footer: Text(myNameRefused ? "Use 1 to 11 plain letters, digits or symbols."
                                                       : "The name the others see for you, on messages, on the Find tab and on an SOS.")) {
                        HStack {
                            Text("Your name")
                            Spacer()
                            Text(model.myName).foregroundColor(.secondary)
                        }
                        HStack {
                            TextField("New name", text: $myNewName)
                                .textInputAutocapitalization(.never)
                                .autocorrectionDisabled()
                            Button("Set") {
                                myNameRefused = !model.setMyName(myNewName.trimmingCharacters(in: .whitespaces))
                                if !myNameRefused { myNewName = "" }
                            }
                            .disabled(myNewName.trimmingCharacters(in: .whitespaces).isEmpty)
                        }
                    }
                    if let node = model.node {
                        linked(node)
                    } else {
                        chooser
                    }
                    if model.fallDetectionAvailable {
                        Section(header: Text("Safety"),
                                footer: Text("While a node is connected, a hard fall followed by about 10 seconds without movement starts a \(AppModel.fallCountdownSeconds)-second countdown with an I'm OK button, then sends your SOS. It can miss a fall (a slow slide has no impact) and a dropped phone looks the same, so treat it as a backup, not a guarantee.")) {
                            Toggle("Fall detection", isOn: $model.fallDetection)
                        }
                    }
                    Section(header: Text("Battery"),
                            footer: Text("Uses coarser GPS after two minutes without moving and full accuracy again as soon as you move, switches the compass off while the app is not on screen, and stops GPS when no node is connected and the app is closed. An SOS always uses full accuracy.")) {
                        Toggle("Battery saver", isOn: $model.batterySaver)
                    }
                    Section(header: Text("Talk screen"),
                            footer: Text("Shows everyone around you behind the messages. The round button next to the status line on the Talk screen switches it too. Needs GPS on both phones.")) {
                        Toggle("Radar behind the chat", isOn: $model.radarBehindChat)
                    }
                    Section(header: Text("Quick messages"),
                            footer: Text("Shown above the keyboard on the Talk screen; one tap sends. Keep them short: every letter is radio time.")) {
                        NavigationLink("Edit quick messages (\(model.quickTexts.count))") { QuickTextEditor() }
                    }
                    Section(header: Text("How it connects")) {
                        Text("Your phone talks to one node over Bluetooth. The node carries voice, messages, positions and SOS to the other nodes over long-range radio, and their phones do the same on the other side.")
                        Text("The app remembers up to five nodes you have used. It links to one at a time, and when that one is off or out of reach it links to another known node by itself.")
                        Text("Up to three phones can share one node. Each is its own person in the group; one of them talks at a time.")
                        Text("The first phone pairs with a new node straight away. To pair more, click the node's BOOT button three times quickly, then connect within two minutes.")
                    }
                    .font(.footnote)
                    .foregroundColor(.secondary)
                }
                .listStyle(.insetGrouped)
            }
            .navigationTitle("Settings")
            .navigationBarTitleDisplayMode(.inline)
        }
        .navigationViewStyle(.stack)
        .onDisappear { model.ble.stopScan() }
    }

    /// The other people whose phones are linked to the same node.
    private var sharing: [String] { model.link.sorted.filter { $0.isLocal }.map { $0.name } }

    @ViewBuilder
    private func linked(_ node: NodeState) -> some View {
        Section(header: Text("Connected")) {
            row("Node name", node.name.isEmpty ? "(none)" : node.name)
            row("Also on this node", sharing.isEmpty ? "nobody" : sharing.joined(separator: ", "))
            row("Node ID", String(format: "%08X", node.selfID))
            row("Radio channel", "\(node.channel)")
            if node.voltageMV > 0 {
                row("Node supply", String(format: "%.2f V", Double(node.voltageMV) / 1000)
                    + (node.voltageMV < 3500 ? "  (low)" : ""))
            }
            row("Audio", model.headsetOnNode ? "This phone, and the node's USB headset" : (model.micDenied ? "Phone (listen only)" : "This phone"))
        }
        Section(header: Text("Rename node"), footer: Text(nameRefused ? "Use 1 to 11 plain letters, digits or symbols." : "The radio's name, shared by everyone linked to it.")) {
            HStack {
                TextField("New name", text: $newName)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                Button("Set") {
                    nameRefused = !model.rename(newName.trimmingCharacters(in: .whitespaces))
                    if !nameRefused { newName = "" }
                }
                .disabled(newName.trimmingCharacters(in: .whitespaces).isEmpty)
            }
        }
        Section {
            Button("Ping all nodes") { model.ping() }
            if let pong = model.lastPong {
                Text(pong).font(.footnote).foregroundColor(.secondary)
            }
            Button("Disconnect and forget this node", role: .destructive) {
                model.ble.disconnect(forget: true)
            }
        }
    }

    @ViewBuilder
    private var chooser: some View {
        Section(header: Text("Nodes nearby")) {
            if case .connecting = model.ble.status {
                waiting("Waiting for the node to come into range…")
            } else if case .securing = model.ble.status {
                waiting("Pairing… tap Pair if iOS asks.")
            } else {
                ForEach(model.ble.found) { found in
                    Button(action: { model.ble.connect(found) }) {
                        HStack {
                            Text(found.name)
                            Spacer()
                            Text("\(found.rssi) dBm").font(.caption).foregroundColor(.secondary)
                        }
                    }
                }
                if model.ble.status == .scanning {
                    HStack {
                        ProgressView()
                        Text(model.ble.found.isEmpty ? "  Looking… power the node and keep it close." : "  Looking for more…")
                            .foregroundColor(.secondary)
                    }
                } else {
                    Button("Look for nodes") { model.ble.startScan() }
                }
            }
        }
    }

    private func waiting(_ text: String) -> some View {
        Group {
            HStack {
                ProgressView()
                Text("  " + text).foregroundColor(.secondary)
            }
            Button("Cancel", role: .destructive) { model.ble.disconnect(forget: false) }
        }
    }

    private func row(_ title: String, _ value: String) -> some View {
        HStack {
            Text(title)
            Spacer()
            Text(value).foregroundColor(.secondary)
        }
    }
}

/// The list of one-tap messages: add, delete, reorder, or go back to the defaults.
struct QuickTextEditor: View {
    @EnvironmentObject var model: AppModel
    @State private var draft = ""
    static let limit = 12
    static let maxBytes = 40

    var body: some View {
        let text = draft.trimmingCharacters(in: .whitespacesAndNewlines)
        let bytes = Wire.textBytes(text)
        List {
            Section(footer: Text(bytes > Self.maxBytes ? "Too long for a quick message (\(Self.maxBytes) letters at most)."
                                 : "Up to \(Self.limit) messages.")) {
                HStack {
                    TextField("New quick message", text: $draft)
                    Button("Add") {
                        model.quickTexts.append(text)
                        draft = ""
                    }
                    .disabled(bytes == 0 || bytes > Self.maxBytes || model.quickTexts.count >= Self.limit
                              || model.quickTexts.contains(text))
                }
            }
            Section {
                ForEach(Array(model.quickTexts.enumerated()), id: \.offset) { _, text in Text(text) }
                    .onDelete { model.quickTexts.remove(atOffsets: $0) }
                    .onMove { model.quickTexts.move(fromOffsets: $0, toOffset: $1) }
            }
            Section {
                Button("Back to the defaults") { model.quickTexts = AppModel.defaultQuickTexts }
            }
        }
        .navigationTitle("Quick messages")
        .navigationBarTitleDisplayMode(.inline)
        .toolbar { EditButton() }
    }
}
