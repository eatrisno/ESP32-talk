// Compass maths: where a teammate is from here, and how to say it.
import Foundation

public enum Geo {
    static let earthRadius = 6_371_008.8  // mean radius, metres

    /// Great-circle distance in metres.
    public static func distance(from a: Fix, to b: Fix) -> Double {
        let p1 = a.latitude * .pi / 180, p2 = b.latitude * .pi / 180
        let dp = p2 - p1
        let dl = (b.longitude - a.longitude) * .pi / 180
        let h = sin(dp / 2) * sin(dp / 2) + cos(p1) * cos(p2) * sin(dl / 2) * sin(dl / 2)
        return 2 * earthRadius * asin(min(1, sqrt(h)))
    }

    /// Initial bearing from `a` to `b`, degrees clockwise from true north, 0..<360.
    public static func bearing(from a: Fix, to b: Fix) -> Double {
        let p1 = a.latitude * .pi / 180, p2 = b.latitude * .pi / 180
        let dl = (b.longitude - a.longitude) * .pi / 180
        let y = sin(dl) * cos(p2)
        let x = cos(p1) * sin(p2) - sin(p1) * cos(p2) * cos(dl)
        let deg = atan2(y, x) * 180 / .pi
        return normalize(deg)
    }

    /// How far to turn from `heading` to face `bearing`: -180 (left) ..< 180 (right), 0 = straight ahead.
    public static func turn(bearing: Double, heading: Double) -> Double {
        let d = normalize(bearing - heading)
        return d >= 180 ? d - 360 : d
    }

    /// A round distance for the outer ring of a radar that must show something `metres` away:
    /// 25, 50, 100, 250, 500, 1000, 2500 ...
    public static func ringScale(for metres: Double) -> Double {
        var scale = 25.0
        let steps = [2.0, 2.0, 2.5]
        var i = 0
        while scale < metres && scale < 1e7 {
            scale *= steps[i % 3]
            i += 1
        }
        return scale
    }

    /// Where to draw someone on a radar seen from above: `distance` metres away at `bearing`,
    /// on a disc of radius 1 whose outer ring is `scale` metres. `heading` is the direction
    /// the top of the screen faces (the phone's compass heading; 0 = north up).
    /// x grows to the right, y grows DOWN (screen coordinates). Beyond the ring: on its edge.
    public static func radarPoint(distance: Double, bearing: Double, heading: Double, scale: Double) -> (x: Double, y: Double) {
        let r = scale > 0 ? min(1, distance / scale) : 0
        let a = (bearing - heading) * .pi / 180
        return (x: r * sin(a), y: -r * cos(a))
    }

    public static func normalize(_ degrees: Double) -> Double {
        let d = degrees.truncatingRemainder(dividingBy: 360)
        return d < 0 ? d + 360 : d
    }

    /// "N", "NE", ... for a bearing.
    public static func compassPoint(_ degrees: Double) -> String {
        let names = ["N", "NE", "E", "SE", "S", "SW", "W", "NW"]
        return names[Int((normalize(degrees) + 22.5) / 45) % 8]
    }

    /// "85 m", "1.2 km", "12 km".
    public static func formatDistance(_ metres: Double) -> String {
        if metres < 995 { return "\(Int((metres / 5).rounded()) * 5) m" }
        if metres < 9950 { return String(format: "%.1f km", metres / 1000) }
        return "\(Int((metres / 1000).rounded())) km"
    }

    /// "now", "12 s", "3 min", "2 h".
    public static func formatAge(_ seconds: Double) -> String {
        if seconds < 5 { return "now" }
        if seconds < 90 { return "\(Int(seconds)) s" }
        if seconds < 5400 { return "\(Int((seconds / 60).rounded())) min" }
        return "\(Int((seconds / 3600).rounded())) h"
    }
}

/// Link quality from the node's RSSI, on the firmware's own scale (range_test.hpp: -65 dBm and
/// better is 100 %, the LR sensitivity limit of -108 dBm is 0 %).
public enum Signal {
    public static func percent(rssi: Int8) -> Int {
        if rssi == 0 || rssi <= -108 { return 0 }
        if rssi >= -65 { return 100 }
        return (Int(rssi) + 108) * 100 / 43
    }

    /// Distance guessed from signal strength alone, as a band in metres: `near` if the path is
    /// obstructed (signal falls with distance cubed), `far` if it is open air (squared), taking
    /// about -40 dBm at 1 m for these radios at full power. The truth can lie outside the band:
    /// a wall, a body or a hill costs 10-20 dB, which reads as several times further away. Where
    /// both ends have GPS, use that instead. nil when there is no direct signal reading.
    public static func distanceBand(rssi: Int8) -> (near: Double, far: Double)? {
        guard rssi != 0, rssi < -40 else { return rssi == 0 ? nil : (near: 1, far: 1) }
        let loss = Double(-40 - Int(rssi))
        return (near: pow(10, loss / 30), far: pow(10, loss / 20))
    }

    /// "20-110 m", "150 m-1.8 km"; "under 5 m" when very close.
    public static func formatDistanceBand(rssi: Int8) -> String? {
        guard let band = distanceBand(rssi: rssi) else { return nil }
        if band.far < 5 { return "under 5 m" }
        return "\(Geo.formatDistance(max(5, band.near)))-\(Geo.formatDistance(band.far))"
    }

    /// 0...4 bars.
    public static func bars(rssi: Int8) -> Int {
        let p = percent(rssi: rssi)
        return p == 0 ? 0 : min(4, p / 25 + 1)
    }
}

/// Where a teammate is relative to this phone.
public struct Direction: Equatable {
    public var distance: Double      // metres
    public var bearing: Double       // degrees from true north
    public var turn: Double?         // degrees to turn (nil without a compass heading)
    /// Position error of both fixes together; when it is not well below the distance the arrow
    /// cannot be trusted.
    public var uncertainty: Double

    public var reliable: Bool { distance > 2 * uncertainty }

    /// How to show the distance, honestly.
    /// - GPS good enough (the distance is clearly larger than the error of both fixes): the
    ///   measured distance, with "±" when the error is not small.
    /// - GPS not good enough (indoors, or standing next to each other): the two positions
    ///   cannot tell 5 m from 150 m. Then the radio signal decides when there is one ("~" in
    ///   front), otherwise the answer is "near" with the size of the error.
    public func label(rssi: Int8?) -> String {
        if reliable {
            let d = Geo.formatDistance(distance)
            return uncertainty > 25 ? "\(d) ±\(Int((uncertainty / 5).rounded()) * 5) m" : d
        }
        if let rssi = rssi, let band = Signal.formatDistanceBand(rssi: rssi) {
            return band.hasPrefix("under") ? band : "~" + band
        }
        return "near (GPS ±\(Int((uncertainty / 5).rounded()) * 5) m)"
    }

    public init?(from own: Fix?, heading: Double?, to other: Fix?) {
        guard let own = own, let other = other else { return nil }
        distance = Geo.distance(from: own, to: other)
        bearing = Geo.bearing(from: own, to: other)
        turn = heading.map { Geo.turn(bearing: Geo.bearing(from: own, to: other), heading: $0) }
        uncertainty = (own.accuracy ?? 30) + (other.accuracy ?? 30)
    }
}
