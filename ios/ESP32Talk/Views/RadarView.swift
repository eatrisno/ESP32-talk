import SwiftUI
import TalkCore

/// Everyone seen from above, you in the middle. With a compass the top of the screen is the way
/// the phone points; without one it is north. Needs GPS on both phones; people without a
/// position are listed underneath with a range guessed from the radio signal.
struct RadarView: View {
    @EnvironmentObject var model: AppModel
    @State private var selected: UInt64?

    typealias Blip = RadarDisc.Blip

    var body: some View {
        let mates = model.link.sorted.filter { $0.online(now: model.now) }
        let blips: [Blip] = mates.compactMap { mate in
            model.direction(to: mate).map { Blip(id: mate.id, mate: mate, direction: $0) }
        }
        let unplaced = mates.filter { mate in !blips.contains { $0.id == mate.id } }
        return VStack(spacing: 8) {
            RadarDisc()
            Text(caption(blips: blips.count))
                .font(.footnote)
                .foregroundColor(.secondary)
                .multilineTextAlignment(.center)
                .padding(.horizontal)
            if let note = model.buzzNote {
                Text(note).font(.footnote.weight(.semibold))
            }
            if !unplaced.isEmpty {
                VStack(alignment: .leading, spacing: 4) {
                    ForEach(unplaced) { mate in
                        HStack {
                            Text(mate.name).font(.subheadline)
                            Spacer()
                            Text(TeamStrip.distanceText(mate, direction: nil))
                                .font(.subheadline.monospacedDigit())
                                .foregroundColor(.secondary)
                        }
                    }
                }
                .padding(.horizontal)
            }
        }
        .padding(.bottom, 8)
    }

    private func caption(blips: Int) -> String {
        if model.location.fix == nil { return "Waiting for your GPS position. The radar needs it." }
        if blips == 0 { return "Nobody has shared a position yet." }
        let up = model.location.heading == nil ? "North is up (no compass)." : "Up is the way your phone points."
        return up + " Tap someone to buzz them."
    }
}

/// The radar picture itself: rings, north, you, and a dot per person with a position.
/// Also used, faded and without touch, behind the messages on the Talk screen.
struct RadarDisc: View {
    @EnvironmentObject var model: AppModel
    /// Dots can be tapped to buzz. Off when the disc is only a background.
    var interactive = true

    struct Blip: Identifiable {
        let id: UInt64
        let mate: Teammate
        let direction: Direction
    }

    var body: some View {
        let blips: [Blip] = model.link.sorted.filter { $0.online(now: model.now) }.compactMap { mate in
            model.direction(to: mate).map { Blip(id: mate.id, mate: mate, direction: $0) }
        }
        let scale = Geo.ringScale(for: blips.map { $0.direction.distance }.max() ?? 0)
        let heading = model.location.heading ?? 0
        return
GeometryReader { geo in
            let size = min(geo.size.width, geo.size.height)
            let radius = size / 2 - 28
            let centre = CGPoint(x: geo.size.width / 2, y: geo.size.height / 2)
            ZStack {
                ForEach(1...4, id: \.self) { ring in
                    Circle()
                        .stroke(Color.secondary.opacity(ring == 4 ? 0.6 : 0.25), lineWidth: 1)
                        .frame(width: radius * CGFloat(ring) / 2, height: radius * CGFloat(ring) / 2)
                        .position(centre)
                    Text(Geo.formatDistance(scale * Double(ring) / 4))
                        .font(.caption2.monospacedDigit())
                        .foregroundColor(.secondary)
                        .position(x: centre.x + 4, y: centre.y - radius * CGFloat(ring) / 4 + 8)
                }
                // where north is
                let north = Geo.radarPoint(distance: scale, bearing: 0, heading: heading, scale: scale)
                Text("N").font(.caption.weight(.bold)).foregroundColor(.red)
                    .position(x: centre.x + CGFloat(north.x) * (radius + 14), y: centre.y + CGFloat(north.y) * (radius + 14))
                Image(systemName: "location.north.fill")
                    .font(.title3)
                    .foregroundColor(.accentColor)
                    .position(centre)
                    .accessibilityLabel("You")
                ForEach(blips) { blip in
                    let p = Geo.radarPoint(distance: blip.direction.distance, bearing: blip.direction.bearing,
                                           heading: heading, scale: scale)
                    blipView(blip)
                        .position(x: centre.x + CGFloat(p.x) * radius, y: centre.y + CGFloat(p.y) * radius)
                }
            }
        }
    }

    private func blipView(_ blip: Blip) -> some View {
        let sos = model.link.isInDistress(blip.id)
        return Button(action: { model.buzz(blip.mate) }) {
            VStack(spacing: 1) {
                Circle()
                    .fill(sos ? Color.red : (blip.mate.talking ? Color.green : Color.accentColor))
                    .frame(width: 16, height: 16)
                    .overlay(Circle().stroke(Color.white, lineWidth: 2))
                Text(blip.mate.name).font(.caption2.weight(.semibold))
                Text(Geo.formatDistance(blip.direction.distance)).font(.caption2.monospacedDigit())
                    .foregroundColor(.secondary)
            }
        }
        .buttonStyle(.plain)
        .disabled(!interactive || !blip.mate.isPerson || !model.ble.isReady)
        .accessibilityLabel("\(blip.mate.name), \(Geo.formatDistance(blip.direction.distance)) \(Geo.compassPoint(blip.direction.bearing))")
        .accessibilityHint("Buzzes \(blip.mate.name)")
    }
}
