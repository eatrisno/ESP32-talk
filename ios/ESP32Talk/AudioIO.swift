// Microphone and speaker. Voice on the Bluetooth link is 8 kHz mono in 40 ms ADPCM frames; this
// class converts between that and whatever the phone's audio hardware runs at.
//
// The engine runs for as long as a node is linked (iOS shows the microphone indicator), so
// push-to-talk starts without the ~0.3 s an engine start costs. Microphone audio leaves this
// class only while `capturing` is true.
import AVFoundation
import Foundation
import TalkCore

final class AudioIO {
    /// Encoded mic frames, delivered on the main queue.
    var onMicFrame: ((Data) -> Void)?
    private(set) var running = false

    /// True while microphone audio should go to the node (PTT held, or SOS).
    var capturing = false {
        didSet {
            if capturing && !oldValue { framer.reset() }
        }
    }

    /// Loudspeaker (true) or the earpiece held to the ear (false). A connected headset wins
    /// over both.
    var loudspeaker = true {
        didSet { applyRoute() }
    }

    private func applyRoute() {
        guard running else { return }
        #if os(iOS)
        try? AVAudioSession.sharedInstance().overrideOutputAudioPort(loudspeaker ? .speaker : .none)
        #endif
    }

    private let engine = AVAudioEngine()
    private let player = AVAudioPlayerNode()
    private let playFormat = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: Double(Wire.sampleRate),
                                           channels: 1, interleaved: false)!
    private let micFormat = AVAudioFormat(commonFormat: .pcmFormatInt16, sampleRate: Double(Wire.sampleRate),
                                          channels: 1, interleaved: true)!
    private var converter: AVAudioConverter?
    private var framer = MicFramer()
    private var queued = 0          // speaker buffers scheduled and not yet played (main queue)
    private var attached = false
    private var observers: [NSObjectProtocol] = []

    /// Lets a Bluetooth headset on the phone carry the call. Apple renamed the option in the
    /// iOS 26 SDK (Xcode 26, Swift 6.2); older Xcode only knows the old name.
    #if os(watchOS)
    private static let bluetoothHeadsets: AVAudioSession.CategoryOptions = []
    #elseif compiler(>=6.2)
    private static let bluetoothHeadsets: AVAudioSession.CategoryOptions = .allowBluetoothHFP
    #else
    private static let bluetoothHeadsets: AVAudioSession.CategoryOptions = .allowBluetooth
    #endif

    private static let cushionFrames = AVAudioFrameCount(480)   // 60 ms of silence before a burst
    private static let maxQueued = 8                            // 320 ms: beyond this, drop

    /// Asks for the microphone if needed, then starts. `done(false)` when the user said no:
    /// listening still works, talking does not.
    func start(done: @escaping (Bool) -> Void) {
        AVAudioSession.sharedInstance().requestRecordPermission { granted in
            DispatchQueue.main.async {
                self.startEngine(withMic: granted)
                done(granted)
            }
        }
    }

    func stop() {
        wanted = false
        resumeCapture = false
        guard running else { return }
        running = false
        capturing = false
        for o in observers { NotificationCenter.default.removeObserver(o) }
        observers = []
        engine.inputNode.removeTap(onBus: 0)
        player.stop()
        engine.stop()
        queued = 0
        sessionQueue.async {
            try? AVAudioSession.sharedInstance().setActive(false, options: .notifyOthersOnDeactivation)
        }
    }

    /// Plays one frame from the node.
    func play(_ frame: AudioFrame) {
        guard running else { return }
        if queued >= Self.maxQueued { return }
        let samples = frame.samples()
        guard let buffer = AVAudioPCMBuffer(pcmFormat: playFormat, frameCapacity: AVAudioFrameCount(samples.count)),
              let channel = buffer.floatChannelData?[0] else { return }
        buffer.frameLength = AVAudioFrameCount(samples.count)
        for (i, s) in samples.enumerated() { channel[i] = Float(s) / 32768 }
        if queued == 0 {
            // Start of a burst: a short cushion so the jitter of the radio link does not make gaps.
            if let silence = AVAudioPCMBuffer(pcmFormat: playFormat, frameCapacity: Self.cushionFrames) {
                silence.frameLength = Self.cushionFrames
                schedule(silence)
            }
        }
        schedule(buffer)
        if !player.isPlaying { player.play() }
    }

    private func schedule(_ buffer: AVAudioPCMBuffer) {
        queued += 1
        player.scheduleBuffer(buffer) { [weak self] in
            DispatchQueue.main.async {
                guard let self = self else { return }
                self.queued = max(0, self.queued - 1)
            }
        }
    }

    /// Switching the audio session on or off can block for a moment (other apps' audio, a
    /// Bluetooth headset waking up), so it happens on this queue, never on the main thread.
    private let sessionQueue = DispatchQueue(label: "esp32talk.audio-session")
    private var wanted = false          // start() was called and stop() has not been since
    private var starting = false
    private var resumeCapture = false   // the microphone was open when the engine had to restart

    private func startEngine(withMic: Bool) {
        guard !running, !starting else { return }
        wanted = true
        starting = true
        sessionQueue.async {
            let session = AVAudioSession.sharedInstance()
            var ok = true
            do {
                // voiceChat: echo cancellation and noise suppression, so the speaker does not feed
                // the microphone. allowBluetooth: a Bluetooth headset on the phone works too.
                try session.setCategory(withMic ? .playAndRecord : .playback, mode: withMic ? .voiceChat : .default,
                                        options: withMic ? [Self.bluetoothHeadsets] : [])
                try session.setActive(true)
            } catch {
                ok = false
            }
            DispatchQueue.main.async {
                self.starting = false
                guard ok, self.wanted, !self.running else { return }
                self.finishStart(withMic: withMic)
            }
        }
    }

    private func finishStart(withMic: Bool) {
        let session = AVAudioSession.sharedInstance()
        if !attached {
            engine.attach(player)
            engine.connect(player, to: engine.mainMixerNode, format: playFormat)
            attached = true
        }
        if withMic {
            // Echo cancellation and noise suppression: the speaker must not feed the microphone
            // when two people talk at once. Not fatal if the hardware refuses.
            #if os(iOS)
            try? engine.inputNode.setVoiceProcessingEnabled(true)
            #endif
            installTap()
        }
        engine.prepare()
        do {
            try engine.start()
        } catch {
            engine.inputNode.removeTap(onBus: 0)
            return
        }
        player.play()
        running = true
        queued = 0
        applyRoute()
        if resumeCapture {
            resumeCapture = false
            capturing = true
        }

        let nc = NotificationCenter.default
        // Headphones plugged in, a phone call ended, ...: the hardware format may have changed.
        observers.append(nc.addObserver(forName: .AVAudioEngineConfigurationChange, object: engine, queue: .main) { [weak self] _ in
            self?.restart(withMic: withMic)
        })
        observers.append(nc.addObserver(forName: AVAudioSession.interruptionNotification, object: session, queue: .main) { [weak self] note in
            guard let raw = note.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt,
                  AVAudioSession.InterruptionType(rawValue: raw) == .ended else { return }
            self?.restart(withMic: withMic)
        })
    }

    private func restart(withMic: Bool) {
        let wasCapturing = capturing
        stop()
        resumeCapture = wasCapturing
        startEngine(withMic: withMic)
    }

    private func installTap() {
        let input = engine.inputNode
        let format = input.outputFormat(forBus: 0)
        // No microphone available (permission just revoked, or the simulator without one).
        guard format.sampleRate > 0, format.channelCount > 0,
              let conv = AVAudioConverter(from: format, to: micFormat) else { return }
        converter = conv
        let ratio = micFormat.sampleRate / format.sampleRate
        input.installTap(onBus: 0, bufferSize: 1024, format: format) { [weak self] buffer, _ in
            guard let self = self, self.capturing else { return }
            let capacity = AVAudioFrameCount(Double(buffer.frameLength) * ratio) + 16
            guard let out = AVAudioPCMBuffer(pcmFormat: self.micFormat, frameCapacity: capacity) else { return }
            var fed = false
            var error: NSError?
            let status = conv.convert(to: out, error: &error) { _, inputStatus in
                if fed {
                    inputStatus.pointee = .noDataNow
                    return nil
                }
                fed = true
                inputStatus.pointee = .haveData
                return buffer
            }
            guard status != .error, out.frameLength > 0, let data = out.int16ChannelData else { return }
            let samples = Array(UnsafeBufferPointer(start: data[0], count: Int(out.frameLength)))
            DispatchQueue.main.async {
                guard self.capturing else { return }
                for message in self.framer.append(samples) { self.onMicFrame?(message) }
            }
        }
    }
}
