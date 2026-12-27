import SwiftUI
import TalkCore

/// The main screen: messages on top, a line to type, and the three controls under it:
/// speaker, push-to-talk, emergency (hold 3 seconds).
struct TalkView: View {
    @EnvironmentObject var model: AppModel
    @State private var draft = ""
    @State private var sosHolding = false
    @State private var sosTimer: Timer?
    @FocusState private var typing: Bool

    var body: some View {
        VStack(spacing: 0) {
            LinkBanner()
            thread
            statusLine
            composer
            Divider()
            controls
        }
    }

    // MARK: messages

    private var thread: some View {
        ScrollViewReader { proxy in
            ScrollView {
                LazyVStack(spacing: 8) {
                    if model.link.messages.isEmpty {
                        Text("No messages yet. Text goes to everyone in range, like your voice.")
                            .font(.footnote)
                            .foregroundColor(.secondary)
                            .multilineTextAlignment(.center)
                            .padding(.top, 40)
                            .padding(.horizontal)
                    }
                    ForEach(model.link.messages) { message in
                        MessageBubble(message: message).id(message.id)
                    }
                }
                .padding(.horizontal)
                .padding(.vertical, 8)
            }
            .scrollDismissesKeyboard(.interactively)
            .onChange(of: model.link.messages.count) { _ in
                if let last = model.link.messages.last {
                    withAnimation { proxy.scrollTo(last.id, anchor: .bottom) }
                }
            }
        }
    }

    private var composer: some View {
        let bytes = Wire.textBytes(draft.trimmingCharacters(in: .whitespacesAndNewlines))
        let tooLong = bytes > Wire.maxTextBytes
        return HStack(alignment: .bottom, spacing: 8) {
            TextField("Message", text: $draft, axis: .vertical)
                .lineLimit(1...4)
                .focused($typing)
                .padding(.horizontal, 12)
                .padding(.vertical, 8)
                .background(Color(.secondarySystemBackground))
                .cornerRadius(18)
            if bytes > Wire.maxTextBytes - 30 {
                Text("\(Wire.maxTextBytes - bytes)")
                    .font(.caption.monospacedDigit())
                    .foregroundColor(tooLong ? .red : .secondary)
                    .padding(.bottom, 10)
            }
            Button(action: send) {
                Image(systemName: "arrow.up.circle.fill").font(.system(size: 32))
            }
            .disabled(bytes == 0 || tooLong || !model.ble.isReady)
            .accessibilityLabel("Send message")
        }
        .padding(.horizontal)
        .padding(.vertical, 8)
    }

    private func send() {
        if model.sendText(draft) { draft = "" }
    }

    // MARK: who is on air

    private var statusLine: some View {
        HStack(spacing: 6) {
            if model.pttHeld || model.node?.flags.contains(.sending) == true {
                Image(systemName: "dot.radiowaves.left.and.right").foregroundColor(.red)
            } else if model.node?.flags.contains(.receiving) == true {
                Image(systemName: "waveform").foregroundColor(.green)
            }
            Text(status).font(.footnote).foregroundColor(.secondary).lineLimit(2)
            Spacer()
        }
        .padding(.horizontal)
        .padding(.top, 4)
    }

    private var status: String {
        guard model.ble.isReady else { return "Not connected. Choose your node on the Settings tab." }
        if model.sosActive { return "Your SOS is on: everyone gets your position and hears your microphone. Hold OK 3 seconds to cancel." }
        if model.nodeSOSByOthers { return "SOS is on at your node. If everyone here is fine, hold the OK button 3 seconds to cancel it." }
        if model.headsetOnNode { return "A USB headset is plugged into the node: talk and listen there." }
        if model.micDenied { return "Microphone access is off (Settings). You can listen and send text." }
        if model.pttHeld { return "You are on air" }
        let talkers = model.link.talking.map { $0.name }
        if !talkers.isEmpty { return talkers.joined(separator: ", ") + (talkers.count == 1 ? " is talking" : " are talking") }
        if model.micBusy { return "Someone on your node is talking. Wait for them to finish." }
        if model.node?.flags.contains(.receiving) == true { return "Receiving" }
        let online = model.link.sorted.filter { $0.online(now: model.now) }.map { $0.name }
        return online.isEmpty ? "Nobody else is in range" : "In range: " + online.joined(separator: ", ")
    }

    // MARK: speaker, talk, emergency

    private var controls: some View {
        HStack(alignment: .center) {
            speakerButton.frame(maxWidth: .infinity)
            talkButton
            sosButton.frame(maxWidth: .infinity)
        }
        .padding(.horizontal)
        .padding(.vertical, 14)
        .background(Color(.systemBackground))
    }

    private var speakerButton: some View {
        let receiving = model.node?.flags.contains(.receiving) == true
        return Button(action: { model.speakerOn.toggle() }) {
            VStack(spacing: 4) {
                Image(systemName: model.speakerOn ? "speaker.wave.3.fill" : "ear")
                    .font(.system(size: 26))
                    .frame(width: 64, height: 64)
                    .background(Circle().fill(receiving ? Color.green.opacity(0.25) : Color(.secondarySystemBackground)))
                Text(model.speakerOn ? "Speaker" : "Earpiece").font(.caption)
            }
        }
        .foregroundColor(receiving ? .green : .primary)
        .accessibilityLabel(model.speakerOn ? "Sound on loudspeaker" : "Sound on earpiece")
        .accessibilityHint("Switches between loudspeaker and earpiece")
    }

    private var canTalk: Bool {
        model.ble.isReady && !model.sosActive && !model.nodeSOSByOthers && !model.micBusy && !model.headsetOnNode
            && !model.micDenied
    }

    private var talkButton: some View {
        ZStack {
            Circle()
                .fill(model.pttHeld ? Color.red : (canTalk ? Color.accentColor : Color.gray))
                .frame(width: 132, height: 132)
                .shadow(radius: model.pttHeld ? 1 : 6)
            VStack(spacing: 4) {
                Image(systemName: model.pttHeld ? "mic.fill" : "mic").font(.system(size: 40))
                Text(model.pttHeld ? "Talking" : "Hold to talk").font(.subheadline.weight(.semibold))
            }
            .foregroundColor(.white)
        }
        .scaleEffect(model.pttHeld ? 0.95 : 1)
        .animation(.easeOut(duration: 0.1), value: model.pttHeld)
        // A drag of zero distance is "finger down"; it ends when the finger lifts anywhere.
        .gesture(DragGesture(minimumDistance: 0)
            .onChanged { _ in
                typing = false
                model.ptt(true)
            }
            .onEnded { _ in model.ptt(false) })
        .accessibilityLabel("Push to talk")
        .accessibilityAddTraits(.isButton)
    }

    // Hold for 3 seconds to send the SOS, and again to cancel it. No tap does anything, so a
    // touch next to the talk button cannot set it off.
    private static let sosHoldSeconds = 3.0

    private var sosButton: some View {
        let on = model.sosActive || model.nodeSOSByOthers
        let alarm = on || !model.link.inDistress.isEmpty
        return VStack(spacing: 4) {
            ZStack {
                Circle()
                    .fill(model.ble.isReady ? Color.red : Color.gray)
                    .frame(width: 64, height: 64)
                Circle()
                    .stroke(Color.red.opacity(alarm ? 0.45 : 0), lineWidth: 5)
                    .frame(width: 76, height: 76)
                // fills while the finger is down
                Circle()
                    .trim(from: 0, to: sosHolding ? 1 : 0)
                    .stroke(Color.white, style: StrokeStyle(lineWidth: 5, lineCap: .round))
                    .rotationEffect(.degrees(-90))
                    .frame(width: 54, height: 54)
                    .animation(sosHolding ? .linear(duration: Self.sosHoldSeconds) : .easeOut(duration: 0.15),
                               value: sosHolding)
                Text(on ? "OK" : "SOS")
                    .font(.system(size: 18, weight: .heavy, design: .rounded))
                    .foregroundColor(.white)
            }
            .gesture(DragGesture(minimumDistance: 0)
                .onChanged { _ in startSOSHold() }
                .onEnded { _ in cancelSOSHold() })
            Text(sosCaption(on: on))
                .font(.caption)
                .foregroundColor(alarm ? .red : .primary)
                .multilineTextAlignment(.center)
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(on ? "Cancel SOS" : "Send SOS")
        .accessibilityHint("Hold for three seconds")
        .accessibilityAddTraits(.isButton)
    }

    private func sosCaption(on: Bool) -> String {
        if sosHolding { return on ? "Keep holding to cancel" : "Keep holding…" }
        if model.sosActive { return "SOS on · hold 3 s to cancel" }
        if model.nodeSOSByOthers { return "Node SOS · hold 3 s to cancel" }
        return model.link.inDistress.isEmpty ? "Hold 3 s" : "Help needed"
    }

    private func startSOSHold() {
        guard !sosHolding, model.ble.isReady else { return }
        typing = false
        sosHolding = true
        let turnOn = !(model.sosActive || model.nodeSOSByOthers)
        sosTimer = Timer.scheduledTimer(withTimeInterval: Self.sosHoldSeconds, repeats: false) { _ in
            sosHolding = false
            sosTimer = nil
            model.setSOS(turnOn)
        }
    }

    private func cancelSOSHold() {
        sosTimer?.invalidate()
        sosTimer = nil
        sosHolding = false
    }
}

struct MessageBubble: View {
    let message: ChatMessage

    var body: some View {
        HStack {
            if message.mine { Spacer(minLength: 40) }
            VStack(alignment: message.mine ? .trailing : .leading, spacing: 2) {
                if !message.mine {
                    Text(message.name).font(.caption.weight(.semibold)).foregroundColor(.secondary)
                }
                Text(message.text)
                    .padding(.horizontal, 12)
                    .padding(.vertical, 8)
                    .background(message.mine ? Color.accentColor : Color(.secondarySystemBackground))
                    .foregroundColor(message.mine ? .white : .primary)
                    .cornerRadius(16)
                Text(message.date, style: .time).font(.caption2).foregroundColor(.secondary)
            }
            if !message.mine { Spacer(minLength: 40) }
        }
    }
}
