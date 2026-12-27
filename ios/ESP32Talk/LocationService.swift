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
    /// "Precise Location" is switched off for this app: iOS then only gives a position that is
    /// wrong by one to several kilometres, which is useless for finding anyone.
    @Published private(set) var approximateOnly = false
    /// Error radius of the latest position in metres, as iOS reports it.
    @Published private(set) var accuracy: Double?
    /// Positions worse than this are not shared: others then see the radio-signal range
    /// instead of a dot in the wrong place.
    static let worstSharedAccuracy = 150.0

    private let manager = CLLocationManager()
    private var location: CLLocation?
    private var started = false
    private var running = false

    /// Standing still for a while (see StillnessDetector). Position reports slow down then.
    @Published private(set) var still = false
    private var stillness = StillnessDetector()

    /// Battery saver: coarser GPS while standing still, no compass while the app is not on
    /// screen, no GPS at all while there is neither a node nor a screen to show it on.
    var saver = true { didSet { apply() } }
    /// The app is on screen.
    var foreground = true { didSet { apply() } }
    /// A node is linked, so positions are going somewhere.
    var linked = false { didSet { apply() } }
    /// An SOS is on (ours or anyone's): everything at full accuracy.
    var urgent = false { didSet { apply() } }

    private func apply() {
        guard running else { return }
        let wanted = !saver || foreground || linked || urgent
        if wanted {
            let coarse = saver && still && !urgent
            manager.desiredAccuracy = coarse ? kCLLocationAccuracyNearestTenMeters : kCLLocationAccuracyBest
            manager.distanceFilter = coarse ? 10 : 2
            manager.startUpdatingLocation()
        } else {
            manager.stopUpdatingLocation()
            stillness.reset()
            still = false
        }
        guard CLLocationManager.headingAvailable() else { return }
        if foreground || !saver {
            manager.startUpdatingHeading()
        } else {
            manager.stopUpdatingHeading()   // nobody is looking at the arrow
        }
    }

    override init() {
        super.init()
        manager.delegate = self
        manager.desiredAccuracy = kCLLocationAccuracyBest
        manager.distanceFilter = 2
        manager.headingFilter = 3
        #if os(iOS)
        manager.pausesLocationUpdatesAutomatically = false
        #endif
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
        #if os(iOS)
        manager.allowsBackgroundLocationUpdates = true
        manager.showsBackgroundLocationIndicator = true
        #endif
        running = true
        approximateOnly = manager.accuracyAuthorization == .reducedAccuracy
        apply()
    }

    private func publish() {
        guard let l = location else {
            fix = nil
            accuracy = nil
            return
        }
        accuracy = l.horizontalAccuracy
        // A position from cell towers or with Precise Location off can be a kilometre out.
        guard l.horizontalAccuracy <= Self.worstSharedAccuracy || urgent else {
            fix = nil
            return
        }
        fix = Fix(latitude: l.coordinate.latitude, longitude: l.coordinate.longitude, altitude: l.altitude,
                  accuracy: l.horizontalAccuracy, heading: heading)
    }

    func locationManagerDidChangeAuthorization(_ manager: CLLocationManager) {
        approximateOnly = manager.accuracyAuthorization == .reducedAccuracy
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
        if let f = Fix(latitude: l.coordinate.latitude, longitude: l.coordinate.longitude) {
            let nowStill = stillness.update(f, speed: l.speed >= 0 ? l.speed : nil, now: Date())
            if nowStill != still {
                still = nowStill
                apply()
            }
        }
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

    #if os(iOS)
    func locationManagerShouldDisplayHeadingCalibration(_ manager: CLLocationManager) -> Bool { true }
    #endif
}
