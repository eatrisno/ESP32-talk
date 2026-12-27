import MapKit
import SwiftUI
import TalkCore

/// The radio network as a tree, seen from this phone's node: which nodes it hears directly,
/// which only through another node, which have gone silent, and who is linked to each.
struct NetworkTreeView: View {
    @EnvironmentObject var model: AppModel

    var body: some View {
        let rows = model.link.network(now: model.now, me: model.myName, myFix: model.location.fix)
        List {
            if rows.isEmpty {
                Text("Connect to your node first.").foregroundColor(.secondary)
            }
            ForEach(rows) { row in
                if let id = row.teammateID {
                    NavigationLink(destination: FinderView(id: id)) { NetworkRowView(row: row, gpsDistance: distance(to: row)) }
                } else {
                    NetworkRowView(row: row, gpsDistance: nil)
                }
            }
            Section(footer: Text("The tree is what your node knows: who it hears directly and through whom it hears the rest. It does not show every link between the other nodes. A node appears as lost after 15 seconds of silence. Distance by signal is a wide guess (walls and bodies make a node look much further); distance by GPS is the one to trust.")) {
                EmptyView()
            }
        }
        .listStyle(.plain)
    }

    /// Distance by GPS from this phone to the person in a row, when both have a position.
    private func distance(to row: NetworkRow) -> String? {
        guard !row.isNode, let own = model.location.fix, let theirs = row.fix else { return nil }
        return Geo.formatDistance(Geo.distance(from: own, to: theirs)) + " " + Geo.compassPoint(Geo.bearing(from: own, to: theirs))
    }
}

struct NetworkRowView: View {
    let row: NetworkRow
    /// "120 m NE" by GPS, for people.
    let gpsDistance: String?

    var body: some View {
        HStack(alignment: .top, spacing: 8) {
            // one step of indent per level, so "heard through" reads as a tree
            Color.clear.frame(width: CGFloat(row.depth) * 18, height: 1)
            Image(systemName: icon)
                .foregroundColor(color)
                .frame(width: 22)
            VStack(alignment: .leading, spacing: 2) {
                HStack(spacing: 6) {
                    Text(row.isMe ? "\(row.name) (you)" : row.name)
                        .font(row.isNode ? .headline : .body)
                    if row.sos {
                        Text("SOS").font(.caption.weight(.bold)).foregroundColor(.white)
                            .padding(.horizontal, 6).padding(.vertical, 1)
                            .background(Color.red).cornerRadius(4)
                    }
                    if row.talking { Image(systemName: "waveform").foregroundColor(.green) }
                }
                Text(detail)
                    .font(.caption)
                    .foregroundColor(.secondary)
                    .textSelection(.enabled)
            }
            Spacer()
            if case .direct(let rssi)? = row.reach { SignalBars(rssi: rssi) }
        }
        .opacity(lost ? 0.55 : 1)
    }

    private var lost: Bool {
        if case .lost? = row.reach { return true }
        return false
    }

    private var icon: String {
        guard let reach = row.reach else { return row.fix == nil ? "person" : "person.fill" }
        switch reach {
        case .mine: return "dot.radiowaves.left.and.right"
        case .direct: return "antenna.radiowaves.left.and.right"
        case .relayed: return "arrow.triangle.branch"
        case .lost: return "wifi.slash"
        }
    }

    private var color: Color {
        if row.sos { return .red }
        guard let reach = row.reach else { return .primary }
        switch reach {
        case .mine: return .accentColor
        case .direct: return .green
        case .relayed: return .orange
        case .lost: return .secondary
        }
    }

    private var detail: String {
        if let reach = row.reach {
            switch reach {
            case .mine: return "Your node"
            case .direct(let rssi):
                let band = Signal.formatDistanceBand(rssi: rssi).map { " · by signal about \($0)" } ?? ""
                return "Reached directly · \(Signal.percent(rssi: rssi)) % (\(rssi) dBm)" + band
            case .relayed(let via): return via.map { "Not reached directly · through \($0)" } ?? "Not reached directly · through a relay"
            case .lost(let seconds): return "Not reached · silent for \(Geo.formatAge(Double(seconds)))"
            }
        }
        if let fix = row.fix {
            return (gpsDistance.map { $0 + " by GPS · " } ?? "") + Coordinates.text(fix)
        }
        return "No GPS position"
    }
}

/// Everyone with a position, on a map. The map picture needs an internet connection; without
/// one the pins still show where people are relative to each other and to you.
struct TeamMapView: View {
    @EnvironmentObject var model: AppModel
    @State private var region = MKCoordinateRegion(center: CLLocationCoordinate2D(latitude: 35.68, longitude: 139.76),
                                                   span: MKCoordinateSpan(latitudeDelta: 0.02, longitudeDelta: 0.02))
    @State private var framed = false

    struct Pin: Identifiable {
        let id: UInt64
        let name: String
        let coordinate: CLLocationCoordinate2D
        let sos: Bool
    }

    private var pins: [Pin] {
        model.link.sorted.compactMap { mate in
            guard let fix = mate.fix else { return nil }
            return Pin(id: mate.id, name: mate.name,
                       coordinate: CLLocationCoordinate2D(latitude: fix.latitude, longitude: fix.longitude),
                       sos: model.link.isInDistress(mate.id))
        }
    }

    var body: some View {
        VStack(spacing: 0) {
            Map(coordinateRegion: $region, showsUserLocation: true, annotationItems: pins) { pin in
                MapAnnotation(coordinate: pin.coordinate) {
                    VStack(spacing: 2) {
                        Image(systemName: "mappin.circle.fill")
                            .font(.title)
                            .foregroundColor(pin.sos ? .red : .accentColor)
                        Text(pin.name)
                            .font(.caption.weight(.semibold))
                            .padding(.horizontal, 4)
                            .background(Color(.systemBackground).opacity(0.8))
                            .cornerRadius(4)
                    }
                }
            }
            HStack {
                Text(pins.isEmpty ? "Nobody is sharing a position yet." : "\(pins.count) with a position")
                    .font(.footnote)
                    .foregroundColor(.secondary)
                Spacer()
                Button("Show everyone") { frame() }.font(.footnote)
            }
            .padding(.horizontal)
            .padding(.vertical, 8)
        }
        .onAppear { if !framed { frame() } }
        .onChange(of: pins.count) { _ in if !framed { frame() } }
    }

    /// Zooms so that every pin and this phone fit.
    private func frame() {
        var points = pins.map { $0.coordinate }
        if let own = model.location.fix {
            points.append(CLLocationCoordinate2D(latitude: own.latitude, longitude: own.longitude))
        }
        guard let first = points.first else { return }
        var minLat = first.latitude, maxLat = first.latitude, minLon = first.longitude, maxLon = first.longitude
        for p in points {
            minLat = min(minLat, p.latitude); maxLat = max(maxLat, p.latitude)
            minLon = min(minLon, p.longitude); maxLon = max(maxLon, p.longitude)
        }
        region = MKCoordinateRegion(
            center: CLLocationCoordinate2D(latitude: (minLat + maxLat) / 2, longitude: (minLon + maxLon) / 2),
            span: MKCoordinateSpan(latitudeDelta: max(0.002, (maxLat - minLat) * 1.6),
                                   longitudeDelta: max(0.002, (maxLon - minLon) * 1.6)))
        framed = true
    }
}

enum Coordinates {
    /// "35.658581, 139.745433 ±5 m": six decimals is about 10 cm, finer than any phone GPS.
    static func text(_ fix: Fix) -> String {
        String(format: "%.6f, %.6f", fix.latitude, fix.longitude) + (fix.accuracy.map { " ±\(Int($0)) m" } ?? "")
    }

    /// Opens the position in Apple Maps.
    static func openInMaps(_ fix: Fix, name: String) {
        var parts = URLComponents(string: "http://maps.apple.com/")!
        parts.queryItems = [URLQueryItem(name: "ll", value: String(format: "%.6f,%.6f", fix.latitude, fix.longitude)),
                            URLQueryItem(name: "q", value: name)]
        if let url = parts.url { UIApplication.shared.open(url) }
    }
}
