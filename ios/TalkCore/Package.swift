// swift-tools-version:5.9
// Everything in the app that is not UI, Bluetooth, audio hardware or GPS: the wire format shared
// with the firmware (lib/wt_core/src/phone_link.hpp), the voice codec, and the compass maths.
// Foundation only, so `swift test` runs on a Mac or on Linux without a phone.
import PackageDescription

let package = Package(
    name: "TalkCore",
    platforms: [.iOS(.v16), .macOS(.v13), .watchOS(.v9)],
    products: [.library(name: "TalkCore", targets: ["TalkCore"])],
    targets: [
        .target(name: "TalkCore"),
        .testTarget(name: "TalkCoreTests", dependencies: ["TalkCore"]),
    ]
)
