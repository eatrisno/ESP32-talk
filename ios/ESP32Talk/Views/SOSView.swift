import SwiftUI
import TalkCore

struct SOSView: View {
    @EnvironmentObject var model: AppModel
    @Environment(\.dismiss) private var dismiss
    @State private var holding = false
    @State private var holdTimer: Timer?

    private static let holdSeconds = 2.0

    var body: some View {
        NavigationView {
            VStack(spacing: 0) {
                LinkBanner()
                List {
                    if !model.link.inDistress.isEmpty {
                        Section(header: Text("Calling for help")) {
                            ForEach(model.link.inDistress) { mate in
                                NavigationLink(destination: FinderView(id: mate.id)) {
                                    TeammateRow(mate: mate)
                                }
                                .swipeActions {
                                    Button("Dismiss") { model.dismissSOS(mate.id) }
                                }
                            }
                        }
                    }
                    Section(footer: Text(footer)) {
                        VStack(spacing: 12) {
                            sosButton
                            Text(model.sosActive ? "Your SOS is on" : (model.nodeSOSByOthers ? "SOS is on at your node" : (holding ? "Keep holding…" : "Hold 2 seconds to send SOS")))
                                .font(.headline)
                        }
                        .frame(maxWidth: .infinity)
                        .padding(.vertical, 12)
                    }
                    if model.fallDetectionAvailable {
                        Section(footer: Text("While a node is connected, a hard fall followed by about 10 seconds without movement starts a \(AppModel.fallCountdownSeconds)-second countdown, then sends the SOS unless you tap I'm OK. It can miss a fall (a slow slide has no impact) and it can be fooled (a dropped phone looks the same), so treat it as a backup, not a guarantee.")) {
                            Toggle("Fall detection", isOn: $model.fallDetection)
                        }
                    }
                }
                .listStyle(.insetGrouped)
            }
            .navigationTitle("Emergency")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Close") { dismiss() }
                }
            }
        }
        .navigationViewStyle(.stack)
    }

    private var footer: String {
        if !model.ble.isReady { return "Connect to your node first: the SOS goes out through it." }
        if model.nodeSOSByOthers {
            return "The SOS alert is on at your node: someone sharing it started it, or its button was pressed. If everyone here is fine, cancel it."
        }
        if model.sosActive {
            return "Every node in range is sounding an alert and showing your position, repeated every 2 seconds. Your microphone is open to all of them."
        }
        return "Sends an alert with your name and position to everyone in range (and through relays), and opens your microphone so they can hear you."
    }

    private var sosButton: some View {
        Group {
            if model.sosActive || model.nodeSOSByOthers {
                Button(action: { model.setSOS(false) }) {
                    Text(model.sosActive ? "I'm OK — cancel SOS" : "Cancel the node's SOS")
                        .font(.headline)
                        .frame(maxWidth: .infinity)
                        .padding()
                }
                .buttonStyle(.borderedProminent)
                .tint(.green)
            } else {
                ZStack {
                    Circle()
                        .fill(model.ble.isReady ? Color.red : Color.gray)
                        .frame(width: 170, height: 170)
                    Circle()
                        .trim(from: 0, to: holding ? 1 : 0)
                        .stroke(Color.white, style: StrokeStyle(lineWidth: 8, lineCap: .round))
                        .rotationEffect(.degrees(-90))
                        .frame(width: 150, height: 150)
                        .animation(holding ? .linear(duration: Self.holdSeconds) : .easeOut(duration: 0.15), value: holding)
                    Text("SOS")
                        .font(.system(size: 44, weight: .heavy, design: .rounded))
                        .foregroundColor(.white)
                }
                .gesture(DragGesture(minimumDistance: 0)
                    .onChanged { _ in startHold() }
                    .onEnded { _ in cancelHold() })
                .accessibilityLabel("Send SOS")
                .accessibilityHint("Hold for two seconds")
                .accessibilityAddTraits(.isButton)
            }
        }
    }

    private func startHold() {
        guard !holding, model.ble.isReady else { return }
        holding = true
        holdTimer = Timer.scheduledTimer(withTimeInterval: Self.holdSeconds, repeats: false) { _ in
            holding = false
            holdTimer = nil
            model.setSOS(true)
        }
    }

    private func cancelHold() {
        holdTimer?.invalidate()
        holdTimer = nil
        holding = false
    }
}
