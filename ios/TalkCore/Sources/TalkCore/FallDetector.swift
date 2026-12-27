// Fall detection from the phone's accelerometer.
//
// A fall looks like this in the length of the acceleration vector (1 g at rest):
//   1. a moment of near weightlessness while falling        (below `freeFallG`)
//   2. a hard hit within a second of it                     (above `impactG`)
//   3. then lying still                                     (close to 1 g for `stillSeconds`)
// Running and jumping produce 1 and 2 again and again but never 3; sitting down hard produces 2
// without 1. A phone dropped on a table and left there looks exactly like a fall: this detector
// only *suspects* one, and the app must give the user time to say "I'm OK" before it calls
// for help. It will also miss falls: a slow slide down a wall has no free fall and no impact.
import Foundation

public struct FallDetector {
    public struct Config {
        public var freeFallG = 0.6
        public var impactG = 2.5
        /// The hit must come this soon after the weightless moment.
        public var freeFallWindow: TimeInterval = 1.0
        /// Bouncing and rolling right after the hit are not judged.
        public var settleSeconds: TimeInterval = 2.0
        public var stillSeconds: TimeInterval = 8.0
        /// "Still" = within this of 1 g.
        public var stillTolerance = 0.25
        /// This much movement in total during the still phase means the person is up again.
        public var movementAllowed: TimeInterval = 1.0
        /// Samples further apart than this mean the sensor paused: start over.
        public var maxGap: TimeInterval = 0.5
        public init() {}
    }

    public enum Phase: Equatable {
        case watching
        case settling
        case checkingStillness
    }

    public var config: Config
    public private(set) var phase: Phase = .watching
    private var lastTime: TimeInterval?
    private var lastLow: TimeInterval?
    private var impactTime: TimeInterval = 0
    private var moving: TimeInterval = 0

    public init(config: Config = Config()) {
        self.config = config
    }

    public mutating func reset() {
        phase = .watching
        lastTime = nil
        lastLow = nil
        moving = 0
    }

    /// Feed every accelerometer sample: `time` in seconds (any monotonic clock), `magnitude` the
    /// length of the acceleration vector in g. Returns true once, when a fall is suspected.
    public mutating func add(time: TimeInterval, magnitude: Double) -> Bool {
        guard magnitude.isFinite else { return false }
        let dt: TimeInterval
        if let last = lastTime {
            dt = time - last
            if dt < 0 || dt > config.maxGap {
                reset()
                lastTime = time
                return false
            }
        } else {
            dt = 0
        }
        lastTime = time

        switch phase {
        case .watching:
            if magnitude < config.freeFallG { lastLow = time }
            if magnitude >= config.impactG, let low = lastLow, time - low <= config.freeFallWindow {
                phase = .settling
                impactTime = time
                moving = 0
            }
        case .settling:
            if time - impactTime >= config.settleSeconds { phase = .checkingStillness }
        case .checkingStillness:
            if abs(magnitude - 1) > config.stillTolerance { moving += dt }
            if moving > config.movementAllowed {
                phase = .watching      // up and moving: not lying there
                lastLow = nil
            } else if time - impactTime >= config.settleSeconds + config.stillSeconds {
                phase = .watching
                lastLow = nil
                return true
            }
        }
        return false
    }
}
