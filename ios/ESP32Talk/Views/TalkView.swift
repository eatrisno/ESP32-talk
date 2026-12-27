import SwiftUI
import TalkCore

/// The main screen: messages on top, a line to type, and the three controls under it:
/// speaker, talk (hold, tap to latch, or slide up to lock), emergency (3 taps or hold).
struct TalkView: View {
    @EnvironmentObject var model: AppModel
    @State private var draft = ""
    @State private var sosHolding = false
    @State private var sosTimer: Timer?
    @State private var sosTaps: [Date] = []
    @State private var sosFired = false
    @State private var talkPressing = false
    @State private var talkPressStart = Date()
    @State private var talkLatched = false
    @State private var talkLocking = false
    @State private var talkStopOnRelease = false
    @FocusState private var typing: Bool

    var body: some View {
        VStack(spacing: 0) {
            LinkBanner()
            TeamStrip()
            thread
            statusLine
            quickTexts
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
                    if model.link.messages.isEmpty && !model.radarBehindChat {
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
            .background(
                Group {
                    if model.radarBehindChat {
                        RadarDisc(interactive: false)
                            .opacity(model.link.messages.isEmpty ? 0.9 : 0.5)
                            .allowsHitTesting(false)
                            .accessibilityHidden(true)
                    }
                }
            )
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

    /// Ready-made messages: one tap sends. Edited in Settings.
    private var quickTexts: some View {
        ScrollView(.horizontal, showsIndicators: false) {
            HStack(spacing: 8) {
                ForEach(Array(model.quickTexts.enumerated()), id: \.offset) { _, text in
                    Button(text) {
                        if model.sendText(text) { UIImpactFeedbackGenerator(style: .light).impactOccurred() }
                    }
                    .font(.subheadline)
                    .padding(.horizontal, 12)
                    .padding(.vertical, 6)
                    .background(Capsule().fill(Color(.secondarySystemBackground)))
                    .foregroundColor(.primary)
                }
            }
            .padding(.horizontal)
        }
        .padding(.top, 6)
        .disabled(!model.ble.isReady)
        .opacity(model.quickTexts.isEmpty ? 0 : 1)
        .frame(height: model.quickTexts.isEmpty ? 0 : nil)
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
            Button(action: { model.radarBehindChat.toggle() }) {
                Image(systemName: "scope")
                    .font(.body)
                    .padding(6)
                    .background(Circle().fill(model.radarBehindChat ? Color.accentColor.opacity(0.2) : Color(.secondarySystemBackground)))
            }
            .foregroundColor(model.radarBehindChat ? .accentColor : .secondary)
            .accessibilityLabel(model.radarBehindChat ? "Hide radar" : "Show radar")
        }
        .padding(.horizontal)
        .padding(.top, 4)
    }

    private var status: String {
        guard model.ble.isReady else { return "Not connected. Choose your node on the Settings tab." }
        if let problem = model.sosProblem { return problem }
        if let pending = model.sosPending { return pending ? "Sending SOS…" : "Cancelling SOS…" }
        if let note = model.buzzNote { return note }
        if model.sosActive { return "Your SOS is on: everyone gets your position and hears your microphone. Tap OK three times or hold it to cancel." }
        if model.nodeSOSByOthers { return "SOS is on at your node. If everyone here is fine, tap OK three times or hold it to cancel." }
        if model.micDenied { return "Microphone access is off (Settings). You can listen and send text." }
        if model.pttHeld {
            return talkLatched ? "Hands-free: the microphone stays on, also with the screen locked. Only what you say is sent."
                               : "You are on air"
        }
        let talkers = model.link.talking.map { $0.name }
        if !talkers.isEmpty { return talkers.joined(separator: ", ") + (talkers.count == 1 ? " is talking" : " are talking") }
        if model.micBusy { return "Someone on your node is talking. Wait for them to finish." }
        if model.node?.flags.contains(.receiving) == true { return "Receiving" }
        let online = model.link.sorted.filter { $0.online(now: model.now) }.map { $0.name }
        let range = online.isEmpty ? "Nobody else is in range" : "In range: " + online.joined(separator: ", ")
        return model.headsetOnNode ? range + ". The node also has a USB headset." : range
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
        model.ble.isReady && !model.sosActive && !model.nodeSOSByOthers && !model.micBusy && !model.micDenied
    }

    // Three ways to talk, as in a meeting app:
    //   hold            talk while the finger is down
    //   tap             microphone stays on until the next tap
    //   hold + slide up lock it on without keeping the finger down
    private static let tapSeconds = 0.35
    private static let lockSlide: CGFloat = -60

    private var talkButton: some View {
        ZStack {
            Circle()
                .fill(model.pttHeld ? Color.red : (canTalk ? Color.accentColor : Color.gray))
                .frame(width: 132, height: 132)
                .shadow(radius: model.pttHeld ? 1 : 6)
            VStack(spacing: 4) {
                Image(systemName: model.pttHeld ? (talkLatched || talkLocking ? "lock.fill" : "mic.fill") : "mic")
                    .font(.system(size: 38))
                Text(talkLabel)
                    .font(.subheadline.weight(.semibold))
                    .multilineTextAlignment(.center)
            }
            .foregroundColor(.white)
            .padding(.horizontal, 6)
        }
        .scaleEffect(talkPressing ? 0.95 : 1)
        .animation(.easeOut(duration: 0.1), value: talkPressing)
        // A drag of zero distance is "finger down"; it ends when the finger lifts anywhere.
        .gesture(DragGesture(minimumDistance: 0)
            .onChanged { value in
                if !talkPressing {
                    talkPressing = true
                    talkPressStart = Date()
                    typing = false
                    talkStopOnRelease = talkLatched      // a tap while latched switches it off
                    if !talkLatched { model.ptt(true) }
                }
                if !talkStopOnRelease && value.translation.height < Self.lockSlide { talkLocking = true }
            }
            .onEnded { _ in
                let quickTap = Date().timeIntervalSince(talkPressStart) < Self.tapSeconds
                if talkStopOnRelease {
                    talkLatched = false
                    model.ptt(false)
                } else if (quickTap || talkLocking) && model.pttHeld {
                    talkLatched = true               // keep talking until the next tap
                } else {
                    model.ptt(false)
                }
                talkPressing = false
                talkLocking = false
            })
        // The node can close the microphone itself (60 s limit, someone's SOS, link lost).
        .onChange(of: model.pttHeld) { held in
            if !held { talkLatched = false }
        }
        .accessibilityLabel(model.pttHeld ? "Stop talking" : "Talk")
        .accessibilityHint("Tap to keep the microphone on, or hold to talk while holding")
        .accessibilityAddTraits(.isButton)
    }

    private var talkLabel: String {
        if talkLatched { return "Hands-free\ntap to stop" }
        if talkLocking { return "Locked" }
        if model.pttHeld { return "Talking\nslide up to lock" }
        return "Hold or tap\nto talk"
    }

    // Emergency: tap three times quickly, or hold for 3 seconds. The same gesture cancels.
    // One or two stray touches do nothing.
    private static let sosHoldSeconds = 3.0
    private static let sosTapGap = 1.2        // at most this long between one tap and the next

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
            .contentShape(Circle().inset(by: -10))
            .gesture(DragGesture(minimumDistance: 0)
                .onChanged { _ in sosDown() }
                .onEnded { _ in sosUp() })
            Text(sosCaption(on: on))
                .font(.caption)
                .foregroundColor(alarm ? .red : .primary)
                .multilineTextAlignment(.center)
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(on ? "Cancel SOS" : "Send SOS")
        .accessibilityHint("Tap three times, or hold for three seconds")
        .accessibilityAddTraits(.isButton)
    }

    private func sosCaption(on: Bool) -> String {
        if model.sosPending != nil { return "Sending…" }
        let recent = (sosTaps.last.map { model.now.timeIntervalSince($0) < Self.sosTapGap + 1 } ?? false) ? sosTaps.count : 0
        if recent > 0 && recent < 3 { return "\(3 - recent) more tap\(recent == 2 ? "" : "s")" }
        if model.sosActive { return "SOS on\n3 taps or hold: cancel" }
        if model.nodeSOSByOthers { return "Node SOS\n3 taps or hold: cancel" }
        return model.link.inDistress.isEmpty ? "3 taps or hold" : "Help needed"
    }

    private func sosFire() {
        sosTimer?.invalidate()
        sosTimer = nil
        sosHolding = false
        sosTaps = []
        sosFired = true
        model.setSOS(!(model.sosActive || model.nodeSOSByOthers))
    }

    private func sosDown() {
        guard !sosHolding, !sosFired else { return }
        typing = false
        sosHolding = true
        sosTimer = Timer.scheduledTimer(withTimeInterval: Self.sosHoldSeconds, repeats: false) { _ in sosFire() }
    }

    private func sosUp() {
        if sosFired {            // the hold already did it; this is just the finger leaving
            sosFired = false
            return
        }
        guard sosHolding else { return }
        sosTimer?.invalidate()
        sosTimer = nil
        sosHolding = false
        // a short touch counts as one tap
        let now = Date()
        if let last = sosTaps.last, now.timeIntervalSince(last) > Self.sosTapGap { sosTaps = [] }
        sosTaps.append(now)
        UIImpactFeedbackGenerator(style: .heavy).impactOccurred()   // each tap is felt
        if sosTaps.count >= 3 {
            sosFire()
            sosFired = false
        }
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

/// Along the top of the Talk screen: everyone, nearest first, with how far away they are and an
/// arrow towards them. Tap a person to buzz them.
struct TeamStrip: View {
    @EnvironmentObject var model: AppModel

    var body: some View {
        // People out of range stay, greyed, while their last known position is remembered.
        let mates = model.link.sorted.filter { $0.online(now: model.now) || ($0.isPerson && $0.fix != nil) }
            .sorted { (model.direction(to: $0)?.distance ?? .infinity) < (model.direction(to: $1)?.distance ?? .infinity) }
        if !mates.isEmpty {
            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 8) {
                    ForEach(mates) { mate in chip(mate) }
                }
                .padding(.horizontal)
                .padding(.vertical, 6)
            }
            .background(Color(.secondarySystemBackground).opacity(0.5))
        }
    }

    private func chip(_ mate: Teammate) -> some View {
        let direction = model.direction(to: mate)
        let sos = model.link.isInDistress(mate.id)
        let online = mate.online(now: model.now)
        return Button(action: { model.buzz(mate) }) {
            HStack(spacing: 6) {
                if direction != nil {
                    DirectionArrow(direction: direction, size: 18)
                } else {
                    Image(systemName: mate.isPerson ? "person.fill" : "antenna.radiowaves.left.and.right").font(.caption)
                }
                VStack(alignment: .leading, spacing: 0) {
                    Text(mate.name).font(.caption.weight(.semibold)).lineLimit(1)
                    Text(TeamStrip.distanceText(mate, direction: direction)
                         + (online ? "" : " · lost \(Geo.formatAge(mate.silence(now: model.now)))"))
                        .font(.caption2.monospacedDigit())
                        .foregroundColor(sos ? .white : .secondary)
                }
                if mate.talking { Image(systemName: "waveform").font(.caption2) }
            }
            .padding(.horizontal, 10)
            .padding(.vertical, 5)
            .background(Capsule().fill(sos ? Color.red : Color(.systemBackground)))
            .foregroundColor(sos ? .white : .primary)
        }
        .disabled(!mate.isPerson || !model.ble.isReady || !online)
        .opacity(online ? 1 : 0.6)
        .accessibilityLabel("\(mate.name), \(TeamStrip.distanceText(mate, direction: direction))\(online ? "" : ", out of range")")
        .accessibilityHint(mate.isPerson ? "Buzzes \(mate.name)" : "")
    }

    /// Measured (GPS) when both sides have a position; otherwise a range guessed from the radio
    /// signal, marked with "~".
    static func distanceText(_ mate: Teammate, direction: Direction?) -> String {
        if mate.isLocal { return "with you" }      // same node: within Bluetooth reach, whatever GPS says
        if let d = direction { return d.label(rssi: mate.rssi) }
        if let rssi = mate.rssi, let band = Signal.formatDistanceBand(rssi: rssi) {
            return band.hasPrefix("under") ? band : "~" + band
        }
        return "no position"
    }
}
