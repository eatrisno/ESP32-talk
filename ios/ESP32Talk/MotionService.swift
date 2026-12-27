// Feeds the accelerometer to the fall detector (TalkCore/FallDetector.swift).
import CoreMotion
import Foundation
import TalkCore

final class MotionService {
    /// Called on the main queue when a fall is suspected.
    var onFallSuspected: (() -> Void)?
    private(set) var running = false

    private let manager = CMMotionManager()
    private var detector = FallDetector()

    var available: Bool { manager.isAccelerometerAvailable }

    func start() {
        guard !running, manager.isAccelerometerAvailable else { return }
        running = true
        detector.reset()
        manager.accelerometerUpdateInterval = 1.0 / 50
        manager.startAccelerometerUpdates(to: .main) { [weak self] data, _ in
            guard let self = self, let a = data?.acceleration else { return }
            let g = (a.x * a.x + a.y * a.y + a.z * a.z).squareRoot()
            if self.detector.add(time: data?.timestamp ?? 0, magnitude: g) {
                self.onFallSuspected?()
            }
        }
    }

    func stop() {
        guard running else { return }
        running = false
        manager.stopAccelerometerUpdates()
    }
}
