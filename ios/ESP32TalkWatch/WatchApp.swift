import SwiftUI

/// The Apple Watch app. It links to a node over Bluetooth by itself, exactly like a phone does:
/// the watch is its own person in the group, with its own microphone, speaker and GPS. The
/// iPhone is not needed while it runs.
@main
struct ESP32TalkWatchApp: App {
    @StateObject private var model = WatchModel()

    var body: some Scene {
        WindowGroup {
            WatchRootView()
                .environmentObject(model)
                .onAppear { model.start() }
        }
    }
}
