import SwiftUI
import TalkCore

/// Everyone the node hears, with an arrow and a distance for those whose phone shares a position.
struct TeamView: View {
    @EnvironmentObject var model: AppModel

    var body: some View {
        NavigationView {
            VStack(spacing: 0) {
                LinkBanner()
                List {
                    Section {
                        ownPosition
                    }
                    Section(header: Text("Team")) {
                        if model.link.sorted.isEmpty {
                            Text(model.ble.isReady ? "No other node heard yet." : "Connect to your node first.")
                                .foregroundColor(.secondary)
                        }
                        ForEach(model.link.sorted) { mate in
                            NavigationLink(destination: FinderView(id: mate.id)) {
                                TeammateRow(mate: mate)
                            }
                        }
                    }
                }
                .listStyle(.insetGrouped)
            }
            .navigationTitle("Find")
            .navigationBarTitleDisplayMode(.inline)
        }
        .navigationViewStyle(.stack)
    }

    private var ownPosition: some View {
        HStack {
            Image(systemName: model.location.fix == nil ? "location.slash" : "location.fill")
            if model.location.denied {
                Text("Location is off for this app. Others cannot find you and arrows cannot be shown.")
            } else if let fix = model.location.fix {
                VStack(alignment: .leading) {
                    Text("Sharing your position").font(.subheadline)
                    Text(String(format: "%.5f, %.5f", fix.latitude, fix.longitude)
                         + (fix.accuracy.map { " · ±\(Int($0)) m" } ?? "")
                         + (model.location.heading == nil ? " · no compass" : ""))
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
            } else {
                Text("Waiting for GPS…")
            }
        }
        .font(.subheadline)
    }
}

struct TeammateRow: View {
    @EnvironmentObject var model: AppModel
    let mate: Teammate

    var body: some View {
        let direction = model.direction(to: mate)
        let online = mate.online(now: model.now)
        HStack(spacing: 12) {
            DirectionArrow(direction: direction, size: 34)
                .foregroundColor(model.link.isInDistress(mate.id) ? .red : .accentColor)
            VStack(alignment: .leading, spacing: 2) {
                HStack(spacing: 6) {
                    Text(mate.info.displayName).font(.headline)
                    if model.link.isInDistress(mate.id) {
                        Text("SOS").font(.caption.weight(.bold)).foregroundColor(.white)
                            .padding(.horizontal, 6).padding(.vertical, 1)
                            .background(Color.red).cornerRadius(4)
                    }
                    if mate.info.flags.contains(.talking) {
                        Image(systemName: "waveform").foregroundColor(.green)
                    }
                }
                Text(subtitle(direction: direction, online: online))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }
            Spacer()
            if online {
                SignalBars(rssi: mate.info.rssi)
            } else {
                Image(systemName: "wifi.slash").foregroundColor(.secondary)
            }
        }
        .opacity(online ? 1 : 0.55)
    }

    private func subtitle(direction: Direction?, online: Bool) -> String {
        var parts: [String] = []
        if let d = direction {
            parts.append("\(Geo.formatDistance(d.distance)) \(Geo.compassPoint(d.bearing))")
            let age = mate.positionAge(now: model.now)
            if age > 20 { parts.append("position \(Geo.formatAge(age)) old") }
        } else if mate.info.fix == nil {
            parts.append("no position shared")
        } else {
            parts.append("waiting for your GPS")
        }
        if !online {
            parts.append("not heard for \(Geo.formatAge(mate.silence(now: model.now)))")
        } else if mate.info.hops > 0 {
            parts.append("via relay")
        }
        return parts.joined(separator: " · ")
    }
}

/// Full-screen arrow to one teammate: turn until it points up, then walk.
struct FinderView: View {
    @EnvironmentObject var model: AppModel
    let id: UInt32

    var body: some View {
        VStack(spacing: 16) {
            if let mate = model.link.teammates[id] {
                let direction = model.direction(to: mate)
                Spacer()
                DirectionArrow(direction: direction, size: 220)
                    .foregroundColor(model.link.isInDistress(id) ? .red : .accentColor)
                if let d = direction {
                    Text(Geo.formatDistance(d.distance))
                        .font(.system(size: 56, weight: .bold, design: .rounded))
                    Text(explanation(d, mate: mate))
                        .font(.subheadline)
                        .foregroundColor(.secondary)
                        .multilineTextAlignment(.center)
                        .padding(.horizontal)
                } else {
                    Text(mate.info.fix == nil
                         ? "\(mate.info.displayName)'s node has no phone sharing a position. Use the signal strength: it rises as you get closer."
                         : "Waiting for your own GPS position.")
                        .multilineTextAlignment(.center)
                        .padding(.horizontal)
                }
                Spacer()
                HStack(spacing: 10) {
                    SignalBars(rssi: mate.info.rssi)
                    Text(mate.online(now: model.now)
                         ? "Radio signal \(Signal.percent(rssi: mate.info.rssi)) % (\(mate.info.rssi) dBm)\(mate.info.hops > 0 ? ", via relay" : "")"
                         : "Not heard for \(Geo.formatAge(mate.silence(now: model.now)))")
                        .font(.footnote)
                }
                if let pong = model.lastPong {
                    Text(pong).font(.footnote).foregroundColor(.secondary)
                }
                Button("Ping all nodes") { model.ping() }
                    .buttonStyle(.bordered)
                    .padding(.bottom)
                    .navigationTitle(mate.info.displayName)
            } else {
                Text("This teammate is no longer in the node's list.")
                    .foregroundColor(.secondary)
            }
        }
        .navigationBarTitleDisplayMode(.inline)
    }

    private func explanation(_ d: Direction, mate: Teammate) -> String {
        var lines: [String] = []
        if d.turn == nil {
            lines.append("No compass heading: \(mate.info.displayName) is to the \(Geo.compassPoint(d.bearing)).")
        } else if !d.reliable {
            lines.append("Within GPS error (±\(Int(d.uncertainty)) m): you are about there. Look around or call out.")
        } else {
            lines.append("Hold the phone flat and turn until the arrow points up. Bearing \(Int(d.bearing.rounded()))° \(Geo.compassPoint(d.bearing)).")
        }
        let age = mate.positionAge(now: model.now)
        if age > 20 { lines.append("Their position is \(Geo.formatAge(age)) old.") }
        return lines.joined(separator: "\n")
    }
}
