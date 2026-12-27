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

    public init?(from own: Fix?, heading: Double?, to other: Fix?) {
        guard let own = own, let other = other else { return nil }
        distance = Geo.distance(from: own, to: other)
        bearing = Geo.bearing(from: own, to: other)
        turn = heading.map { Geo.turn(bearing: Geo.bearing(from: own, to: other), heading: $0) }
        uncertainty = (own.accuracy ?? 30) + (other.accuracy ?? 30)
    }
}
