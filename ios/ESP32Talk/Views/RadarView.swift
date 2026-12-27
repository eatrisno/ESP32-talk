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
        if model.location.fix == nil { return "Waiting for your GPS position. Until then only signal-based guesses (dashed squares) can be shown." }
        if blips == 0 { return "Nobody has shared a position yet. Dashed squares: distance guessed from the radio signal, direction unknown." }
        let up = model.location.heading == nil ? "North is up (no compass)." : "Up is the way your phone points."
        return up + " Tap someone to buzz them. Faded dots: GPS is too rough to place them (indoors, or right next to you). Dashed squares: no GPS at all."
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

    struct Guess: Identifiable {
        let id: UInt64
        let mate: Teammate
        let distance: Double
        let angle: Double
    }

    private func guessView(_ g: Guess) -> some View {
        VStack(spacing: 1) {
            RoundedRectangle(cornerRadius: 3)
                .stroke(style: StrokeStyle(lineWidth: 2, dash: [3, 2]))
                .frame(width: 14, height: 14)
            Text(g.mate.name).font(.caption2.weight(.semibold))
            Text(TeamStrip.distanceText(g.mate, direction: nil)).font(.caption2.monospacedDigit())
        }
        .foregroundColor(model.link.isInDistress(g.id) ? .red : .secondary)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("\(g.mate.name), about \(TeamStrip.distanceText(g.mate, direction: nil)), direction unknown")
    }

    var body: some View {
        let blips: [Blip] = model.link.sorted.compactMap { mate in   // also people out of range: last known place
            model.direction(to: mate).map { Blip(id: mate.id, mate: mate, direction: $0) }
        }
        // Nodes (and people) without a position: only the radio signal says roughly how far.
        // Drawn as hollow squares at that distance; the direction is NOT known, so each keeps a
        // fixed place on the circle that means nothing.
        let guesses: [Guess] = model.link.sorted.filter { $0.online(now: model.now) }.compactMap { mate in
            guard model.direction(to: mate) == nil, let rssi = mate.rssi,
                  let band = Signal.distanceBand(rssi: rssi) else { return nil }
            return Guess(id: mate.id, mate: mate, distance: (band.near * band.far).squareRoot(),
                         angle: Double((mate.id &* 2654435761) % 360))
        }
        let scale = Geo.ringScale(for: (blips.map { $0.direction.distance } + guesses.map { $0.distance }).max() ?? 0)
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
                ForEach(guesses) { g in
                    let p = Geo.radarPoint(distance: g.distance, bearing: g.angle, heading: 0, scale: scale)
                    guessView(g)
                        .position(x: centre.x + CGFloat(p.x) * radius, y: centre.y + CGFloat(p.y) * radius)
                }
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
        let online = blip.mate.online(now: model.now)
        return Button(action: { model.buzz(blip.mate) }) {
            VStack(spacing: 1) {
                Circle()
                    .fill(sos ? Color.red : (!online ? Color.gray : (blip.mate.talking ? Color.green : Color.accentColor)))
                    .frame(width: 16, height: 16)
                    .overlay(Circle().stroke(Color.white, lineWidth: 2))
                Text(blip.mate.name).font(.caption2.weight(.semibold))
                Text(blip.direction.label(rssi: blip.mate.rssi)
                     + (online ? "" : " · \(Geo.formatAge(blip.mate.silence(now: model.now))) ago"))
                    .font(.caption2.monospacedDigit())
                    .foregroundColor(.secondary)
            }
        }
        .buttonStyle(.plain)
        .opacity(blip.direction.reliable ? 1 : 0.55)   // GPS cannot place them: the dot is only a rough guess
        .disabled(!interactive || !blip.mate.isPerson || !model.ble.isReady || !online)
        .accessibilityLabel("\(blip.mate.name), \(Geo.formatDistance(blip.direction.distance)) \(Geo.compassPoint(blip.direction.bearing))")
        .accessibilityHint("Buzzes \(blip.mate.name)")
    }
}
