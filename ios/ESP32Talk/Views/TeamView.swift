import SwiftUI
import TalkCore

/// Everyone in the group: people (each phone, wherever it is linked) and nodes without a phone.
/// An arrow and a distance for those who share a position.
struct TeamView: View {
    @EnvironmentObject var model: AppModel
    @State private var mode = 0

    var body: some View {
        NavigationView {
            VStack(spacing: 0) {
                LinkBanner()
                Picker("View", selection: $mode) {
                    Text("People").tag(0)
                    Text("Radar").tag(3)
                    Text("Network").tag(1)
                    Text("Map").tag(2)
                }
                .pickerStyle(.segmented)
                .padding(.horizontal)
                .padding(.vertical, 8)
                if mode == 1 {
                    NetworkTreeView()
                } else if mode == 2 {
                    TeamMapView()
                } else if mode == 3 {
                    RadarView()
                } else {
                    people
                }
            }
            .navigationTitle("Find")
            .navigationBarTitleDisplayMode(.inline)
        }
        .navigationViewStyle(.stack)
    }

    private var people: some View {
                List {
                    Section {
                        ownPosition
                    }
                    Section(header: Text("Team")) {
                        if model.link.sorted.isEmpty {
                            Text(model.ble.isReady ? "Nobody else heard yet." : "Connect to your node first.")
                                .foregroundColor(.secondary)
                        }
                        ForEach(model.link.sorted) { mate in
                            NavigationLink(destination: FinderView(id: mate.id)) {
                                TeammateRow(mate: mate)
                            }
                            .swipeActions {
                                if model.link.isInDistress(mate.id) {
                                    Button("Dismiss SOS") { model.dismissSOS(mate.id) }
                                }
                            }
                        }
                    }
                }
                .listStyle(.insetGrouped)
    }

    private var ownPosition: some View {
        HStack {
            Image(systemName: model.location.fix == nil ? "location.slash" : "location.fill")
            if model.location.denied {
                Text("Location is off for this app. Others cannot find you and arrows cannot be shown.")
            } else if model.location.approximateOnly {
                Text("Precise Location is off for this app, so your position is wrong by a kilometre or more and is not shared. Turn it on: Settings > Privacy & Security > Location Services > ESP32Talk > Precise Location.")
            } else if model.location.fix == nil, let acc = model.location.accuracy {
                Text("Your position is too rough to share (±\(Int(acc)) m). This is normal indoors; go outside or near a window. Others see how far you are from the radio signal instead.")
            } else if let fix = model.location.fix {
                VStack(alignment: .leading) {
                    Text("Sharing your position as \(model.myName)").font(.subheadline)
                    Text(Coordinates.text(fix) + " · ±\(Int(fix.accuracy ?? 0)) m" + (model.location.heading == nil ? " · no compass" : ""))
                        .font(.caption)
                        .foregroundColor(.secondary)
                        .textSelection(.enabled)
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
                    Text(mate.name).font(.headline)
                    if !mate.isPerson {
                        Image(systemName: "antenna.radiowaves.left.and.right")
                            .font(.caption)
                            .foregroundColor(.secondary)
                            .accessibilityLabel("Node without a phone")
                    }
                    if model.link.isInDistress(mate.id) {
                        Text("SOS").font(.caption.weight(.bold)).foregroundColor(.white)
                            .padding(.horizontal, 6).padding(.vertical, 1)
                            .background(Color.red).cornerRadius(4)
                    }
                    if mate.talking {
                        Image(systemName: "waveform").foregroundColor(.green)
                    }
                }
                Text(subtitle(direction: direction, online: online))
                    .font(.caption)
                    .foregroundColor(.secondary)
            }
            Spacer()
            if mate.isPerson && online {
                Button(action: { model.buzz(mate) }) {
                    Image(systemName: "bell.badge.fill").font(.body).padding(8)
                        .background(Circle().fill(Color(.secondarySystemBackground)))
                }
                .buttonStyle(.borderless)   // so the row's own tap (open the arrow) still works
                .disabled(!model.ble.isReady)
                .accessibilityLabel("Buzz \(mate.name)")
            }
            if !online {
                Image(systemName: "wifi.slash").foregroundColor(.secondary)
            } else if let rssi = mate.rssi {
                SignalBars(rssi: rssi)
            } else {
                Image(systemName: "person.2.fill").foregroundColor(.secondary)
                    .accessibilityLabel("On your node")
            }
        }
        .opacity(online ? 1 : 0.55)
    }

    private func subtitle(direction: Direction?, online: Bool) -> String {
        var parts: [String] = []
        if let d = direction {
            parts.append(d.reliable ? "\(d.label(rssi: mate.rssi)) \(Geo.compassPoint(d.bearing))" : d.label(rssi: mate.rssi))
            let age = mate.positionAge(now: model.now)
            if age > 20 { parts.append("position \(Geo.formatAge(age)) old") }
        } else if !mate.isPerson {
            parts.append("no phone, no position")
        } else if mate.fix == nil {
            parts.append("no GPS yet")
        } else {
            parts.append("waiting for your GPS")
        }
        if mate.isLocal {
            parts.append("on your node")
        } else if let node = mate.nodeName {
            parts.append("on \(node)")
        }
        if !online {
            parts.append("not heard for \(Geo.formatAge(mate.silence(now: model.now)))")
        } else if mate.hops > 0 {
            parts.append("via relay")
        }
        return parts.joined(separator: " · ")
    }
}

/// Full-screen arrow to one teammate: turn until it points up, then walk.
struct FinderView: View {
    @EnvironmentObject var model: AppModel
    let id: UInt64

    var body: some View {
        VStack(spacing: 16) {
            if let mate = model.link.teammate(id) {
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
                    Text(noDirection(mate))
                        .multilineTextAlignment(.center)
                        .padding(.horizontal)
                }
                if let fix = mate.fix {
                    VStack(spacing: 6) {
                        Text(Coordinates.text(fix))
                            .font(.callout.monospacedDigit())
                            .textSelection(.enabled)
                        Button("Open in Maps") { Coordinates.openInMaps(fix, name: mate.name) }
                            .font(.footnote)
                    }
                }
                Spacer()
                signal(mate)
                if let pong = model.lastPong {
                    Text(pong).font(.footnote).foregroundColor(.secondary)
                }
                if let note = model.buzzNote {
                    Text(note).font(.footnote.weight(.semibold))
                }
                HStack(spacing: 12) {
                    if mate.isPerson {
                        Button(action: { model.buzz(mate) }) {
                            Label("Buzz \(mate.name)", systemImage: "bell.badge.fill")
                        }
                        .buttonStyle(.borderedProminent)
                        .disabled(!model.ble.isReady)
                    }
                    Button("Test radio") { model.ping() }
                        .buttonStyle(.bordered)
                }
                .padding(.bottom)
                .navigationTitle(mate.name)
            } else {
                Text("This teammate is no longer listed.")
                    .foregroundColor(.secondary)
            }
        }
        .navigationBarTitleDisplayMode(.inline)
    }

    private func noDirection(_ mate: Teammate) -> String {
        if !mate.isPerson {
            return "\(mate.name) is a node without a phone, so it has no position. Use the signal strength: it rises as you get closer."
        }
        if mate.fix == nil {
            return "\(mate.name)'s phone has no GPS position yet."
        }
        return "Waiting for your own GPS position."
    }

    private func signal(_ mate: Teammate) -> some View {
        HStack(spacing: 10) {
            if !mate.online(now: model.now) {
                Text("Not heard for \(Geo.formatAge(mate.silence(now: model.now)))").font(.footnote)
            } else if let rssi = mate.rssi {
                SignalBars(rssi: rssi)
                Text("Radio signal \(Signal.percent(rssi: rssi)) % (\(rssi) dBm)\(mate.hops > 0 ? ", via relay" : "")"
                     + (mate.nodeName.map { ", node \($0)" } ?? ""))
                    .font(.footnote)
            } else {
                Text("Linked to the same node as you: within Bluetooth range of it.").font(.footnote)
            }
        }
    }

    private func explanation(_ d: Direction, mate: Teammate) -> String {
        var lines: [String] = []
        if d.turn == nil {
            lines.append("No compass heading: \(mate.name) is to the \(Geo.compassPoint(d.bearing)).")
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
