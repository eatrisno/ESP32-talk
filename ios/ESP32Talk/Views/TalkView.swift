import SwiftUI
import TalkCore

struct TalkView: View {
    @EnvironmentObject var model: AppModel

    var body: some View {
        VStack(spacing: 0) {
            LinkBanner()
            Spacer()
            Text(headline)
                .font(.title2.weight(.semibold))
                .multilineTextAlignment(.center)
                .padding(.horizontal)
            Text(detail)
                .font(.subheadline)
                .foregroundColor(.secondary)
                .multilineTextAlignment(.center)
                .padding(.horizontal)
                .padding(.top, 4)
            Spacer()
            talkButton
            Text(hint)
                .font(.footnote)
                .foregroundColor(.secondary)
                .multilineTextAlignment(.center)
                .padding()
            Spacer()
        }
    }

    private var canTalk: Bool {
        model.ble.isReady && !model.sosActive && !model.headsetOnNode && !model.micDenied
    }

    private var talkButton: some View {
        ZStack {
            Circle()
                .fill(model.pttHeld ? Color.red : (canTalk ? Color.accentColor : Color.gray))
                .frame(width: 220, height: 220)
                .shadow(radius: model.pttHeld ? 2 : 8)
            VStack(spacing: 6) {
                Image(systemName: model.pttHeld ? "mic.fill" : "mic")
                    .font(.system(size: 56))
                Text(model.pttHeld ? "Talking" : "Hold to talk")
                    .font(.headline)
            }
            .foregroundColor(.white)
        }
        .scaleEffect(model.pttHeld ? 0.96 : 1)
        .animation(.easeOut(duration: 0.1), value: model.pttHeld)
        // A drag of zero distance is "finger down"; it ends when the finger lifts anywhere.
        .gesture(DragGesture(minimumDistance: 0)
            .onChanged { _ in model.ptt(true) }
            .onEnded { _ in model.ptt(false) })
        .accessibilityLabel("Push to talk")
        .accessibilityAddTraits(.isButton)
    }

    private var headline: String {
        let talkers = model.link.talking.map { $0.info.displayName }
        if model.sosActive { return "Your SOS is on" }
        if model.pttHeld { return "You are on air" }
        if !talkers.isEmpty { return talkers.joined(separator: ", ") + (talkers.count == 1 ? " is talking" : " are talking") }
        if model.node?.flags.contains(.receiving) == true { return "Receiving" }
        return model.ble.isReady ? "Channel is quiet" : "Not connected"
    }

    private var detail: String {
        guard model.ble.isReady else { return "Connect to your node on the Node tab." }
        if model.sosActive { return "Your microphone is open to everyone until you cancel on the SOS tab." }
        let online = model.link.sorted.filter { $0.online(now: model.now) }
        if online.isEmpty { return "Nobody else is in range." }
        return online.map { $0.info.displayName }.joined(separator: ", ")
    }

    private var hint: String {
        if model.headsetOnNode { return "A USB headset is plugged into the node: talk and listen there." }
        if model.micDenied { return "Microphone access is off for this app. You can listen; turn it on in Settings to talk." }
        if model.node?.flags.contains(.sending) == true { return "Voice is going out." }
        return "The node stops a transmission after 60 seconds without a pause."
    }
}
