import SwiftUI
import TalkCore

struct RootView: View {
    @EnvironmentObject var model: AppModel
    @State private var tab = 0
    @State private var showSOS = false

    var body: some View {
        TabView(selection: $tab) {
            TalkView(showSOS: $showSOS)
                .tabItem { Label("Talk", systemImage: "dot.radiowaves.left.and.right") }
                .tag(0)
            TeamView()
                .tabItem { Label("Find", systemImage: "location.north.circle") }
                .tag(1)
            NodeView()
                .tabItem { Label("Node", systemImage: "antenna.radiowaves.left.and.right") }
                .tag(2)
        }
        .onAppear {
            if !model.ble.hasSavedNode { tab = 2 }  // first launch: nothing to talk to yet
        }
        .sheet(isPresented: $showSOS) { SOSView().environmentObject(model) }
        .alert(item: $model.sosAlert) { alert in
            Alert(title: Text("SOS from \(alert.name)"),
                  message: Text("Their emergency alert is on."),
                  primaryButton: .destructive(Text("Show where")) { showSOS = true },
                  secondaryButton: .cancel(Text("Later")))
        }
        .fullScreenCover(isPresented: Binding(get: { model.fallCountdown != nil },
                                              set: { if !$0 { model.cancelFallCountdown() } })) {
            FallCountdownView().environmentObject(model)
        }
    }
}

/// One line saying whether there is a node to talk through.
struct LinkBanner: View {
    @EnvironmentObject var model: AppModel

    var body: some View {
        HStack(spacing: 8) {
            Circle().fill(color).frame(width: 10, height: 10)
            Text(text).font(.subheadline)
            Spacer()
        }
        .padding(.horizontal)
        .padding(.vertical, 8)
        .background(Color(.secondarySystemBackground))
    }

    private var color: Color {
        switch model.ble.status {
        case .ready: return .green
        case .connecting, .securing, .scanning: return .orange
        default: return .red
        }
    }

    private var text: String {
        switch model.ble.status {
        case .bluetoothOff: return "Bluetooth is off"
        case .unauthorized: return "Bluetooth is not allowed for this app (Settings)"
        case .idle: return "No node connected"
        case .scanning: return "Looking for nodes…"
        case .connecting(let n): return "Waiting for \(n)…"
        case .securing(let n): return "Pairing with \(n)…"
        case .ready(let n):
            let count = model.link.sorted.filter { $0.online(now: model.now) }.count
            return "\(n) · channel \(model.node?.channel ?? 0) · \(count) in range"
        }
    }
}

/// An arrow that points at a teammate, with the distance under it.
struct DirectionArrow: View {
    let direction: Direction?
    var size: CGFloat = 44

    var body: some View {
        Group {
            if let d = direction, let turn = d.turn, d.reliable {
                Image(systemName: "location.north.fill")
                    .resizable()
                    .scaledToFit()
                    .rotationEffect(.degrees(turn))
                    .animation(.easeOut(duration: 0.2), value: turn)
            } else if direction != nil {
                // Too close for GPS to tell a direction, or no compass.
                Image(systemName: "circle.dotted").resizable().scaledToFit()
            } else {
                Image(systemName: "location.slash").resizable().scaledToFit().foregroundColor(.secondary)
            }
        }
        .frame(width: size, height: size)
    }
}

struct SignalBars: View {
    let rssi: Int8

    var body: some View {
        let bars = Signal.bars(rssi: rssi)
        HStack(alignment: .bottom, spacing: 2) {
            ForEach(0..<4, id: \.self) { i in
                RoundedRectangle(cornerRadius: 1)
                    .fill(i < bars ? Color.primary : Color.secondary.opacity(0.3))
                    .frame(width: 4, height: CGFloat(5 + i * 4))
            }
        }
        .accessibilityLabel("Signal \(Signal.percent(rssi: rssi)) percent")
    }
}

/// Shown when the phone thinks its owner fell: the SOS goes out unless they say they are fine.
struct FallCountdownView: View {
    @EnvironmentObject var model: AppModel

    var body: some View {
        ZStack {
            Color.red.ignoresSafeArea()
            VStack(spacing: 24) {
                Spacer()
                Text("Did you fall?")
                    .font(.largeTitle.weight(.bold))
                Text("\(model.fallCountdown ?? 0)")
                    .font(.system(size: 120, weight: .heavy, design: .rounded))
                    .monospacedDigit()
                Text("SOS goes out to your group when this reaches zero.")
                    .multilineTextAlignment(.center)
                    .padding(.horizontal)
                Spacer()
                Button(action: { model.cancelFallCountdown() }) {
                    Text("I'm OK")
                        .font(.title.weight(.bold))
                        .foregroundColor(.red)
                        .frame(maxWidth: .infinity)
                        .padding(.vertical, 28)
                        .background(Color.white)
                        .cornerRadius(20)
                }
                .padding(.horizontal)
                Button("Send SOS now") {
                    model.cancelFallCountdown()
                    model.setSOS(true)
                }
                .padding(.bottom, 24)
            }
            .foregroundColor(.white)
        }
    }
}
