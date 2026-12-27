// GPS position and compass heading of this phone.
import Combine
import CoreLocation
import Foundation
import TalkCore

final class LocationService: NSObject, ObservableObject, CLLocationManagerDelegate {
    /// Latest usable fix, with the compass heading in it when there is one.
    @Published private(set) var fix: Fix?
    /// Direction the top of the phone points, degrees from true north.
    @Published private(set) var heading: Double?
    @Published private(set) var denied = false

    private let manager = CLLocationManager()
    private var location: CLLocation?
    private var started = false

    override init() {
        super.init()
        manager.delegate = self
        manager.desiredAccuracy = kCLLocationAccuracyBest
        manager.distanceFilter = 2
        manager.headingFilter = 3
        manager.pausesLocationUpdatesAutomatically = false
        manager.activityType = .fitness
    }

    func start() {
        started = true
        switch manager.authorizationStatus {
        case .notDetermined:
            manager.requestWhenInUseAuthorization()
        case .authorizedAlways, .authorizedWhenInUse:
            run()
        default:
            denied = true
        }
    }

    private func run() {
        denied = false
        // Keeps positions flowing with the screen locked (needs the "location" background mode
        // in Info.plist, which this app declares).
        manager.allowsBackgroundLocationUpdates = true
        manager.showsBackgroundLocationIndicator = true
        manager.startUpdatingLocation()
        if CLLocationManager.headingAvailable() { manager.startUpdatingHeading() }
    }

    private func publish() {
        guard let l = location else {
            fix = nil
            return
        }
        fix = Fix(latitude: l.coordinate.latitude, longitude: l.coordinate.longitude, altitude: l.altitude,
                  accuracy: l.horizontalAccuracy, heading: heading)
    }

    func locationManagerDidChangeAuthorization(_ manager: CLLocationManager) {
        guard started else { return }
        switch manager.authorizationStatus {
        case .authorizedAlways, .authorizedWhenInUse: run()
        case .denied, .restricted: denied = true
        default: break
        }
    }

    func locationManager(_ manager: CLLocationManager, didUpdateLocations locations: [CLLocation]) {
        // A negative accuracy means "invalid"; a cached fix from minutes ago is not where we are.
        guard let l = locations.last, l.horizontalAccuracy >= 0, l.timestamp.timeIntervalSinceNow > -15 else { return }
        location = l
        publish()
    }

    func locationManager(_ manager: CLLocationManager, didUpdateHeading h: CLHeading) {
        guard h.headingAccuracy >= 0 else {
            heading = nil
            return
        }
        heading = h.trueHeading >= 0 ? h.trueHeading : h.magneticHeading
        publish()
    }

    func locationManager(_ manager: CLLocationManager, didFailWithError error: Error) {
        if (error as? CLError)?.code == .denied { denied = true }
    }

    func locationManagerShouldDisplayHeadingCalibration(_ manager: CLLocationManager) -> Bool { true }
}
