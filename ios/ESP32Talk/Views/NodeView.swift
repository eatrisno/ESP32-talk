import SwiftUI
import TalkCore

/// Choosing, pairing and naming the node this phone talks through.
struct NodeView: View {
    @EnvironmentObject var model: AppModel
    @State private var newName = ""
    @State private var nameRefused = false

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
                    if let node = model.node {
                        linked(node)
                    } else {
                        chooser
                    }
                    Section(header: Text("How it connects")) {
                        Text("Your phone talks to one node over Bluetooth. The node carries voice, positions and SOS to the other nodes over long-range radio, and their phones do the same on the other side.")
                        Text("The first phone pairs with a new node straight away. To pair another phone, click the node's BOOT button three times quickly, then connect within two minutes.")
                    }
                    .font(.footnote)
                    .foregroundColor(.secondary)
                }
                .listStyle(.insetGrouped)
            }
            .navigationTitle("Node")
            .navigationBarTitleDisplayMode(.inline)
        }
        .navigationViewStyle(.stack)
        .onDisappear { model.ble.stopScan() }
    }

    @ViewBuilder
    private func linked(_ node: NodeState) -> some View {
        Section(header: Text("Connected")) {
            row("Name", node.name.isEmpty ? "(none)" : node.name)
            row("Node ID", String(format: "%08X", node.selfID))
            row("Radio channel", "\(node.channel)")
            if node.voltageMV > 0 {
                row("Supply", String(format: "%.2f V", Double(node.voltageMV) / 1000))
            }
            row("Audio", model.headsetOnNode ? "USB headset on the node" : (model.micDenied ? "Phone (listen only)" : "This phone"))
        }
        Section(header: Text("Rename node"), footer: Text(nameRefused ? "Use 1 to 11 plain letters, digits or symbols." : "Shown to everyone in the group.")) {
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
            Button("Cancel", role: .destructive) { model.ble.disconnect(forget: true) }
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
