import CoreAudio
import Foundation
import RouterCore

struct EngineStatus: Equatable {
    enum State: String { case stopped, waiting, starting, running, error }

    var state: State = .stopped
    var message = "Not started"
    var sampleRate: Double = 0
    var bufferFrames = 0
    var inputLatencyMs: Double = 0
    var outputLatencyMs: Double = 0
    /// The device whose clock is running the mix right now.
    var clockDeviceName = ""
    var devicesInUse: [String] = []
    /// Needs the user: a device missing, one that couldn't be set up.
    var warnings: [String] = []
    /// Worth knowing, needs nothing: e.g. a device resampled from its only rate.
    var notes: [String] = []
    /// Device name for each engine device number, for the diagnostic log.
    var engineDevices: [String] = []
}

private func khz(_ rate: Double) -> String {
    rate.truncatingRemainder(dividingBy: 1000) == 0 ? "\(Int(rate / 1000)) kHz" : String(format: "%.1f kHz", rate / 1000)
}

private let log = DiagnosticLog.shared

/// Remembers which devices have let the mix down (stalled while running it, or
/// vanished), so Auto stops trusting them with the clock. Old trouble fades:
/// every launch halves it.
private enum ClockHealth {
    static let key = "clockTrouble"

    static func load() -> [String: Double] {
        UserDefaults.standard.dictionary(forKey: key) as? [String: Double] ?? [:]
    }

    static func bump(_ uid: String, by amount: Double) {
        var h = load()
        h[uid, default: 0] += amount
        UserDefaults.standard.set(h, forKey: key)
    }

    static func age() {
        let h = load().mapValues { $0 / 2 }.filter { $0.value >= 0.25 }
        UserDefaults.standard.set(h, forKey: key)
    }
}

/// Runs the C engine on the devices in use: one IOProc per device, each on its
/// own clock, joined by resampling ports (see RouterCore.h).
///
/// Everything here runs on one serial queue (`hal`), so Core Audio calls never
/// race each other and never block the UI. Normal events never restart the whole
/// engine: a device that goes away, comes back, changes rate or goes quiet is
/// detached or re-attached on its own while the rest keep playing, and if the
/// device running the mix stalls, the engine itself hands the mix to another.
/// Only settings changes (different devices, channels, rate or buffer) rebuild.
///
/// Every decision is written to the diagnostic log with what triggered it.
final class EngineController {
    /// Versions up to 1.1 built a private aggregate device with UIDs under this
    /// prefix. None are made any more; the prefix keeps leftovers out of lists.
    static let aggregateUIDPrefix = "com.philipwarda.audioangel.engine"
    static let maxInputs = Int(AR_MAX_INPUTS)
    static let maxOutputs = Int(AR_MAX_OUTPUTS)
    static let maxDevices = Int(AR_MAX_DEVICES)
    /// A device silent this long while the rest play is restarted on its own.
    static let deviceSilentRestart: TimeInterval = 2

    let core: OpaquePointer

    /// All callbacks are delivered on the main queue.
    var onStatus: ((EngineStatus) -> Void)?
    /// Something audible went wrong: a device overload, a channel that ran dry,
    /// or the clock moving to another device.
    var onOverload: (() -> Void)?
    var onSystemDevicesChanged: (() -> Void)?

    private let hal = DispatchQueue(label: "com.philipwarda.audioangel.hal", qos: .userInteractive)

    private struct Topology: Equatable {
        struct End: Equatable { var uid: String?; var first: Int; var width: Int }
        var inputs: [End]
        var outputs: [End]
        var sampleRate: Double
        var bufferFrames: Int
        var clockUID: String?

        init(_ c: RouterConfig) {
            inputs = c.inputs.map { End(uid: $0.deviceUID, first: $0.firstChannel, width: $0.width) }
            outputs = c.outputs.map { End(uid: $0.deviceUID, first: $0.firstChannel, width: $0.width) }
            sampleRate = c.sampleRate
            bufferFrames = c.bufferFrames
            clockUID = c.clockDeviceUID
        }

        var logged: [String: Any] {
            func ends(_ list: [End]) -> [String] {
                list.map { "\($0.uid ?? "none") ch\($0.first + 1)x\($0.width)" }
            }
            return ["inputs": ends(inputs), "outputs": ends(outputs), "sample_rate": sampleRate,
                    "buffer_frames": bufferFrames, "clock_uid": clockUID ?? "auto"]
        }
    }

    /// What we check to decide whether a device-list change affects us.
    private struct DeviceSignature: Equatable {
        var uid: String
        var objectID: AudioObjectID
        var inputs: Int
        var outputs: Int

        var logged: [String: Any] {
            ["uid": uid, "id": Int(objectID), "in_ch": inputs, "out_ch": outputs, "present": objectID != 0]
        }
    }

    /// The engine as built: which device has which engine number, and which are running.
    private struct Graph {
        var order: [String]                   // engine device number -> UID (every configured device)
        var names: [String: String]
        var attached: [String: AudioObjectID] // running now
        var rates: [String: Double]           // the rate each was started at
        var blocks: [String: Int]
        var attachedAt: [String: Date]
        var mixRate: Double
        var otherWarnings: [String]
        var notes: [String]

        func index(_ uid: String) -> Int32? { order.firstIndex(of: uid).map { Int32($0) } }
    }

    private struct Listener {
        let object: AudioObjectID
        let address: AudioObjectPropertyAddress
        let block: AudioObjectPropertyListenerBlock
    }

    private var config: RouterConfig?
    private var graph: Graph?
    private var builtTopology: Topology?
    private var builtSignature: [DeviceSignature] = []
    private var virtualUIDs: Set<String> = []
    private var rebuildItem: DispatchWorkItem?
    private var pendingReason: String?
    private var deviceListeners: [String: [Listener]] = [:]
    private var systemListeners: [Listener] = []
    private var watchdog: DispatchSourceTimer?
    private var lastCallbacks: UInt64 = 0
    private var stalledTicks = 0
    private var failures = 0
    private var started = false
    /// Bumped on every teardown. Device notifications from an older build can
    /// arrive late; they carry their generation and are ignored if it's stale.
    private var generation = 0
    /// Mach time of the last mix before audio was stopped; 0 while audio flows.
    private var silentSince: UInt64 = 0
    private var silenceReason = ""
    /// uid → name, to tell what appeared or vanished in a device-list change.
    private var knownDevices: [String: String] = [:]
    /// Audible glitches already passed to onOverload (ports running dry or cut
    /// back, clock moves), so each is counted once.
    private var reportedGlitches: UInt64 = 0
    private var lastDeviceRestart: [String: Date] = [:]
    /// Failed attaches in a row, per device. A failure leaves the device stopped,
    /// and nothing else would try again until it was unplugged and replugged.
    private var attachFailures: [String: Int] = [:]
    static let attachRetries = 3

    private let statusLock = NSLock()
    private var statusSnapshot = EngineStatus()

    private var status = EngineStatus() {
        didSet {
            guard status != oldValue else { return }
            let snapshot = status
            statusLock.lock(); statusSnapshot = snapshot; statusLock.unlock()
            if snapshot.state != oldValue.state || snapshot.message != oldValue.message
                || snapshot.warnings != oldValue.warnings || snapshot.notes != oldValue.notes
                || snapshot.clockDeviceName != oldValue.clockDeviceName {
                log.event("status", ["state": snapshot.state.rawValue, "message": snapshot.message,
                                     "clock": snapshot.clockDeviceName,
                                     "warnings": snapshot.warnings, "notes": snapshot.notes])
            }
            DispatchQueue.main.async { self.onStatus?(snapshot) }
        }
    }

    /// The latest status, readable from any thread.
    var currentStatus: EngineStatus {
        statusLock.lock(); defer { statusLock.unlock() }
        return statusSnapshot
    }

    init() {
        guard let core = ar_engine_create() else { fatalError("Could not allocate the audio engine") }
        self.core = core
    }

    // MARK: - Public API (any thread)

    func start() {
        hal.async {
            guard !self.started else { return }
            self.started = true
            ClockHealth.age()
            self.knownDevices = Dictionary(AudioDeviceInfo.all().map { ($0.uid, $0.name) }, uniquingKeysWith: { a, _ in a })
            self.installSystemListeners()
            self.startWatchdog()
            self.scheduleRebuild(after: 0, reason: "app started")
        }
    }

    /// Call on every config change. Gain/mute/route edits apply instantly; changes
    /// to which devices, channels, rate, buffer or clock are used rebuild.
    func update(config newConfig: RouterConfig) {
        hal.async {
            self.config = newConfig
            guard self.started else { return }
            let topology = Topology(newConfig)
            if topology == self.builtTopology {
                self.pushParams()
                return
            }
            log.event("config_topology_changed", ["from": self.builtTopology?.logged ?? NSNull(), "to": topology.logged])
            self.silenceRoutes()
            self.scheduleRebuild(after: 0.25, reason: "settings changed which devices, channels, rate or buffer are used")
        }
    }

    func restart(after delay: TimeInterval = 0, reason: String) {
        hal.async {
            guard self.started else { return }
            self.scheduleRebuild(after: delay, reason: reason)
        }
    }

    /// Stops audio. Blocks until done.
    func shutdown() {
        hal.sync {
            log.event("engine_shutdown")
            self.started = false
            self.rebuildItem?.cancel()
            self.watchdog?.cancel()
            self.watchdog = nil
            self.systemListeners.forEach(self.remove)
            self.systemListeners = []
            self.teardown(reason: "app quitting")
            self.status = EngineStatus(state: .stopped, message: "Stopped")
        }
    }

    /// Each device's clock and port statistics since the last call, for the
    /// diagnostic log. Delivered on the engine's queue (stats must be read there).
    func takeDeviceStats(_ done: @escaping ([[String: Any]]) -> Void) {
        hal.async {
            guard let g = self.graph else { return done([]) }
            done(g.order.enumerated().map { i, uid in self.deviceReport(Int32(i), uid, g) })
        }
    }

    // MARK: - Parameters

    private func pushParams() {
        guard let cfg = config else { return }
        let isVirtual: (String) -> Bool = { self.virtualUIDs.contains($0) }
        for i in 0..<Self.maxInputs {
            if i < cfg.inputs.count {
                let s = cfg.inputs[i]
                ar_engine_set_input_gain(core, Int32(i), linearGain(s.gainDB))
                ar_engine_set_input_mute(core, Int32(i), s.muted)
                var fx: UInt32 = 0
                if s.limiter { fx |= AR_FX_LIMITER }
                if s.compressor { fx |= AR_FX_COMPRESSOR }
                if s.lowCut { fx |= AR_FX_LOWCUT }
                ar_engine_set_input_effects(core, Int32(i), fx)
            }
            for o in 0..<Self.maxOutputs {
                var gain: Float = 0
                if i < cfg.inputs.count, o < cfg.outputs.count {
                    let r = cfg.route(cfg.inputs[i].id, cfg.outputs[o].id)
                    let feedback = RouterConfig.isFeedback(cfg.inputs[i], cfg.outputs[o], isVirtual: isVirtual)
                    if r.on && !feedback { gain = linearGain(r.gainDB) }
                }
                ar_engine_set_route(core, Int32(i), Int32(o), gain)
            }
        }
        for o in 0..<min(cfg.outputs.count, Self.maxOutputs) {
            ar_engine_set_output_gain(core, Int32(o), linearGain(cfg.outputs[o].gainDB))
            ar_engine_set_output_mute(core, Int32(o), cfg.outputs[o].muted)
        }
    }

    /// Slot indices are about to change meaning; make sure nothing plays in the wrong place meanwhile.
    private func silenceRoutes() {
        for i in 0..<Self.maxInputs {
            for o in 0..<Self.maxOutputs { ar_engine_set_route(core, Int32(i), Int32(o), 0) }
        }
    }

    // MARK: - Building

    private func scheduleRebuild(after delay: TimeInterval, reason: String) {
        log.event("rebuild_scheduled", ["reason": reason, "delay_ms": Int(delay * 1000),
                                        "replaces_pending": pendingReason ?? NSNull()])
        rebuildItem?.cancel()
        pendingReason = reason
        let item = DispatchWorkItem { [weak self] in self?.rebuild(reason: reason) }
        rebuildItem = item
        hal.asyncAfter(deadline: .now() + delay, execute: item)
    }

    /// Devices in use, in slot order, that are present and have the channels asked for.
    private func usedDevices(_ cfg: RouterConfig, _ byUID: [String: AudioDeviceInfo]) -> [String] {
        var used: [String] = []
        func consider(_ slot: SlotConfig, _ channels: (AudioDeviceInfo) -> Int) {
            guard let uid = slot.deviceUID, let d = byUID[uid], slot.firstChannel + slot.width <= channels(d) else { return }
            if !used.contains(uid) { used.append(uid) }
        }
        cfg.inputs.prefix(Self.maxInputs).forEach { consider($0, \.inputChannels) }
        cfg.outputs.prefix(Self.maxOutputs).forEach { consider($0, \.outputChannels) }
        return used
    }

    /// Every device the settings mention, present or not, in slot order: each gets
    /// an engine number, so one plugged in later can join without a rebuild.
    private func configuredDevices(_ cfg: RouterConfig) -> [String] {
        var uids: [String] = []
        for slot in Array(cfg.inputs.prefix(Self.maxInputs)) + Array(cfg.outputs.prefix(Self.maxOutputs)) {
            if let uid = slot.deviceUID, !uids.contains(uid) { uids.append(uid) }
        }
        return Array(uids.prefix(Self.maxDevices))
    }

    private func configuredName(_ uid: String, _ cfg: RouterConfig) -> String {
        (cfg.inputs + cfg.outputs).first { $0.deviceUID == uid }?.deviceName ?? uid
    }

    private func signature(_ cfg: RouterConfig, _ byUID: [String: AudioDeviceInfo]) -> [DeviceSignature] {
        let uids = Set((cfg.inputs + cfg.outputs).compactMap(\.deviceUID)).sorted()
        return uids.map { uid in
            let d = byUID[uid]
            return DeviceSignature(uid: uid, objectID: d?.objectID ?? 0, inputs: d?.inputChannels ?? 0, outputs: d?.outputChannels ?? 0)
        }
    }

    /// Who should run the mix, best first (rank 0). The engine only ever hands the
    /// mix to a device running at the mix rate, and only when the current one
    /// stalls; ranks decide who that is.
    ///  * The device chosen in Settings, if any.
    ///  * Interfaces (USB, Thunderbolt…): a real, steady crystal, and the lowest
    ///    latency for the instruments and headphones plugged into them.
    ///  * Built-in audio, then other kinds; virtual devices (BlackHole) after
    ///    those: steady, but every real device would then be resampled.
    ///  * Bluetooth and AirPlay last: they drop out.
    ///  * Within each, a device that has recently stalled or vanished moves down.
    private func clockRanks(_ cfg: RouterConfig, _ order: [String], _ byUID: [String: AudioDeviceInfo]) -> [String: Int] {
        let trouble = ClockHealth.load()
        func score(_ uid: String) -> Double {
            if uid == cfg.clockDeviceUID { return -1000 }
            guard let d = byUID[uid] else { return 1000 }
            var s: Double
            switch d.transport {
            case kAudioDeviceTransportTypeUSB, kAudioDeviceTransportTypeFireWire,
                 kAudioDeviceTransportTypeThunderbolt, kAudioDeviceTransportTypePCI: s = 0
            case kAudioDeviceTransportTypeBuiltIn: s = 10
            case kAudioDeviceTransportTypeVirtual: s = 30
            case kAudioDeviceTransportTypeBluetooth, kAudioDeviceTransportTypeBluetoothLE,
                 kAudioDeviceTransportTypeAirPlay: s = 40
            default: s = 20
            }
            return s + 4 * min(trouble[uid] ?? 0, 6)
        }
        let sorted = order.enumerated().sorted { (score($0.element), $0.offset) < (score($1.element), $1.offset) }
        var ranks: [String: Int] = [:]
        for (rank, item) in sorted.enumerated() { ranks[item.element] = rank }
        return ranks
    }

    private func pushRanks() {
        guard let g = graph, let cfg = config else { return }
        let byUID = Dictionary(AudioDeviceInfo.all().map { ($0.uid, $0) }, uniquingKeysWith: { a, _ in a })
        let ranks = clockRanks(cfg, g.order, byUID)
        for (i, uid) in g.order.enumerated() { ar_engine_set_device_rank(core, Int32(i), Int32(ranks[uid] ?? i)) }
        log.event("clock_ranks", ["ranks": g.order.map { uid -> [String: Any] in ["device": g.names[uid] ?? uid, "rank": ranks[uid] ?? -1] }])
    }

    @discardableResult
    private func setBufferFrames(_ device: AudioObjectID, _ wanted: Int) -> Int {
        let range = CA.get(device, CA.addr(kAudioDevicePropertyBufferFrameSizeRange), AudioValueRange())
        var frames = Double(wanted)
        if let range { frames = min(max(frames, range.mMinimum), range.mMaximum) }
        CA.set(device, CA.addr(kAudioDevicePropertyBufferFrameSize), UInt32(frames))
        return Int(CA.get(device, CA.addr(kAudioDevicePropertyBufferFrameSize), UInt32(0)) ?? UInt32(frames))
    }

    private func connectionWarnings(_ cfg: RouterConfig, running: Set<String>) -> [String] {
        var warnings: [String] = []
        for slot in cfg.inputs + cfg.outputs {
            guard let uid = slot.deviceUID, !running.contains(uid) else { continue }
            warnings.append("\(slot.name): \(slot.deviceName ?? "device") is not connected")
        }
        return warnings
    }

    private func rebuild(reason: String) {
        rebuildItem = nil
        pendingReason = nil
        guard started, let cfg = config else { return }
        let began = mach_absolute_time()
        log.event("rebuild_begin", ["reason": reason, "devices": DiagnosticInfo.allDevices()])
        teardown(reason: reason)

        let devices = AudioDeviceInfo.all()
        let byUID = Dictionary(devices.map { ($0.uid, $0) }, uniquingKeysWith: { a, _ in a })
        virtualUIDs = Set(devices.filter(\.isVirtual).map(\.uid))
        builtTopology = Topology(cfg)
        builtSignature = signature(cfg, byUID)

        var warnings: [String] = []
        if cfg.inputs.count > Self.maxInputs || cfg.outputs.count > Self.maxOutputs {
            warnings.append("Only the first \(Self.maxInputs) inputs and \(Self.maxOutputs) outputs are used")
        }

        var used = usedDevices(cfg, byUID)
        guard !used.isEmpty else {
            log.event("rebuild_waiting", ["reason": "no assigned device is present"])
            status = EngineStatus(state: .waiting,
                                  message: cfg.inputs.isEmpty && cfg.outputs.isEmpty ? "Add an input and an output" : "Waiting for devices…",
                                  warnings: connectionWarnings(cfg, running: []) + warnings)
            return
        }
        status = EngineStatus(state: .starting, message: "Starting…",
                              warnings: connectionWarnings(cfg, running: Set(used)) + warnings)

        // Each device runs at the configured rate if it can; any that can't (or
        // that another app holds at a different rate) is resampled.
        var notes: [String] = []
        var rates: [String: Double] = [:]
        var blocks: [String: Int] = [:]
        for uid in used {
            guard let d = byUID[uid] else { continue }
            let before = CA.nominalRate(d.objectID)
            let ok = CA.setNominalRate(d.objectID, cfg.sampleRate)
            let supported = CA.supportsRate(d.objectID, cfg.sampleRate)
            let rate = CA.nominalRate(d.objectID) ?? d.sampleRate
            log.event("set_device_rate", ["device": d.name, "uid": uid, "before": before ?? NSNull(),
                                          "requested": cfg.sampleRate, "supported": supported, "ok": ok, "after": rate])
            if !ok {
                if supported {
                    warnings.append("\(d.name) couldn't switch to \(khz(cfg.sampleRate)). Another app may be holding it; Audio Angel resamples it meanwhile.")
                } else {
                    notes.append("\(d.name) only runs at \(khz(rate)), so Audio Angel resamples it to \(khz(cfg.sampleRate)). Nothing to fix.")
                }
            }
            rates[uid] = rate
            blocks[uid] = setBufferFrames(d.objectID, cfg.bufferFrames)
        }

        // A device with a sample format we can't read stays silent; the rest still play.
        let unreadable = used.filter { uid in byUID[uid].map { !streamsAreFloat32($0.objectID) } ?? true }
        for uid in unreadable {
            warnings.append("\(byUID[uid]?.name ?? uid) uses a sample format Audio Angel can't handle; its channels are silent")
        }
        used.removeAll { unreadable.contains($0) }
        guard !used.isEmpty else {
            return fail("No device in use can be opened", warnings, step: "check_formats")
        }

        // The mix runs at the configured rate when any device does; otherwise at
        // the rate the devices have.
        let mixRate = used.contains { abs((rates[$0] ?? 0) - cfg.sampleRate) < 0.5 } ? cfg.sampleRate : (rates[used[0]] ?? cfg.sampleRate)
        let order = configuredDevices(cfg)
        let ranks = clockRanks(cfg, order, byUID)

        ar_engine_clear_topology(core)
        ar_engine_set_sample_rate(core, mixRate)
        for (i, uid) in order.enumerated() {
            let rank = Int32(ranks[uid] ?? i)
            if used.contains(uid), let d = byUID[uid] {
                ar_engine_set_device(core, Int32(i), d.objectID, rates[uid] ?? 0, UInt32(blocks[uid] ?? cfg.bufferFrames), rank)
            } else {
                ar_engine_set_device(core, Int32(i), 0, 0, 0, rank) // known, not running: can join later
            }
        }
        var names: [String: String] = [:]
        for uid in order { names[uid] = byUID[uid]?.name ?? configuredName(uid, cfg) }
        var g = Graph(order: order, names: names, attached: [:], rates: rates, blocks: blocks, attachedAt: [:],
                      mixRate: mixRate, otherWarnings: [], notes: notes)
        applyMaps(cfg, g, byUID)
        pushParams()

        let startStatus = ar_engine_start(core)
        guard startStatus == noErr else {
            return fail("Couldn't start audio (error \(startStatus))", warnings, step: "start_devices")
        }
        let now = Date()
        for (i, uid) in order.enumerated() where used.contains(uid) {
            let s = ar_engine_device_start_status(core, Int32(i))
            if s == noErr, let d = byUID[uid] {
                g.attached[uid] = d.objectID
                g.attachedAt[uid] = now
            } else {
                warnings.append("\(names[uid] ?? uid) couldn't start (error \(s)); its channels are silent")
                log.event("device_start_failed", ["device": names[uid] ?? uid, "status": Int(s)])
            }
        }
        g.otherWarnings = warnings
        graph = g
        for (uid, _) in g.attached {
            if let d = byUID[uid] { installListeners(for: uid, d) }
        }
        failures = 0
        stalledTicks = 0
        reportedGlitches = 0
        lastCallbacks = ar_engine_callback_count(core)

        log.event("engine_started", [
            "reason": reason, "build_ms": DiagnosticLog.ms(mach_absolute_time() - began),
            "sample_rate": mixRate, "buffer_frames": cfg.bufferFrames,
            "clock": masterUID().flatMap { g.names[$0] } ?? NSNull(),
            "clock_ranks": order.map { uid -> [String: Any] in
                ["device": g.names[uid] ?? uid, "rank": ranks[uid] ?? -1, "running": g.attached[uid] != nil,
                 "can_be_clock": abs((rates[uid] ?? 0) - mixRate) < 0.5]
            },
            "devices": g.attached.values.map { DiagnosticInfo.device($0) },
        ])
        awaitFirstCallback(generation: generation, restart: "rebuild")
        status = EngineStatus(state: .running, message: "Running", sampleRate: mixRate, notes: notes)
        refreshStatus()
    }

    private func applyMaps(_ cfg: RouterConfig, _ g: Graph, _ byUID: [String: AudioDeviceInfo]) {
        // Channels are numbered across all of a device's streams, from 0.
        func map(_ slot: SlotConfig, input: Bool) -> (Int32, Int32, Int32, Int32, Int32)? {
            guard let uid = slot.deviceUID, let dev = g.index(uid), slot.firstChannel >= 0 else { return nil }
            if let d = byUID[uid], slot.firstChannel + slot.width > (input ? d.inputChannels : d.outputChannels) { return nil }
            let c = Int32(slot.firstChannel)
            return slot.stereo ? (2, dev, c, dev, c + 1) : (1, dev, c, -1, -1)
        }
        var mapped: [[String: Any]] = []
        for (i, slot) in cfg.inputs.prefix(Self.maxInputs).enumerated() {
            let m = map(slot, input: true)
            if let m { ar_engine_set_input_map(core, Int32(i), m.0, m.1, m.2, m.3, m.4) }
            mapped.append(["strip": slot.name, "kind": "input", "mapped": m != nil, "device": m.map { Int($0.1) } ?? -1])
        }
        for (o, slot) in cfg.outputs.prefix(Self.maxOutputs).enumerated() {
            let m = map(slot, input: false)
            if let m { ar_engine_set_output_map(core, Int32(o), m.0, m.1, m.2, m.3, m.4) }
            mapped.append(["strip": slot.name, "kind": "output", "mapped": m != nil, "device": m.map { Int($0.1) } ?? -1])
        }
        log.event("channel_map", ["strips": mapped, "devices": g.order.map { g.names[$0] ?? $0 }])
    }

    private func fail(_ message: String, _ warnings: [String], step: String) {
        teardown(reason: "build failed at \(step)")
        failures += 1
        let retry = min(pow(2, Double(failures)), 15)
        log.event("rebuild_failed", ["step": step, "message": message, "failures_in_a_row": failures, "retry_s": retry])
        status = EngineStatus(state: .error, message: "\(message). Retrying in \(Int(retry)) s", warnings: warnings)
        scheduleRebuild(after: retry, reason: "retry after failure at \(step)")
    }

    /// Remembers when the audio went quiet, the first time it does, until it resumes.
    private func markSilence(reason: String) {
        guard silentSince == 0 else { return }
        let last = ar_engine_last_callback_time(core)
        silentSince = last != 0 ? last : mach_absolute_time()
        silenceReason = reason
    }

    private func teardown(reason: String) {
        generation += 1
        attachFailures = [:]
        for list in deviceListeners.values { list.forEach(remove) }
        deviceListeners = [:]
        if ar_engine_is_running(core) {
            ar_engine_stop(core)
            markSilence(reason: reason)
            log.event("audio_stopped", ["reason": reason,
                                        "ms_since_last_callback": DiagnosticLog.ms(from: ar_engine_last_callback_time(core), to: mach_absolute_time()) ?? NSNull()])
        }
        graph = nil
    }

    /// Logs the moment sound is flowing again, and exactly how long it was silent.
    private func awaitFirstCallback(generation gen: Int, restart: String, polls: Int = 0) {
        guard gen == generation else { return }
        let first = ar_engine_first_callback_time(core)
        if first != 0 {
            if silentSince != 0 {
                log.event("audio_resumed", ["silence_ms": DiagnosticLog.ms(from: silentSince, to: first) ?? NSNull(),
                                            "stopped_because": silenceReason, "restart": restart])
            } else {
                log.event("audio_flowing", ["restart": restart])
            }
            silentSince = 0
            silenceReason = ""
        } else if polls < 1000 {
            hal.asyncAfter(deadline: .now() + 0.005) { [weak self] in
                self?.awaitFirstCallback(generation: gen, restart: restart, polls: polls + 1)
            }
        } else {
            log.event("audio_not_flowing", ["waited_s": 5, "restart": restart])
        }
    }

    private func streamsAreFloat32(_ device: AudioObjectID) -> Bool {
        for scope in [kAudioObjectPropertyScopeInput, kAudioObjectPropertyScopeOutput] {
            for stream in CA.getArray(device, CA.addr(kAudioDevicePropertyStreams, scope), AudioObjectID(0)) {
                guard let f = CA.get(stream, CA.addr(kAudioStreamPropertyVirtualFormat), AudioStreamBasicDescription()) else { continue }
                if f.mFormatID != kAudioFormatLinearPCM || f.mFormatFlags & kAudioFormatFlagIsFloat == 0 || f.mBitsPerChannel != 32 {
                    log.event("unsupported_stream_format", ["device": DiagnosticInfo.deviceName(device), "stream": Int(stream),
                                                            "format": DiagnosticInfo.fourCC(f.mFormatID),
                                                            "flags": Int(f.mFormatFlags), "bits": Int(f.mBitsPerChannel)])
                    return false
                }
            }
        }
        return true
    }

    private func latencyMs(_ device: AudioObjectID, _ scope: AudioObjectPropertyScope, frames: Int, rate: Double) -> Double {
        let device32 = CA.get(device, CA.addr(kAudioDevicePropertyLatency, scope), UInt32(0)) ?? 0
        let safety = CA.get(device, CA.addr(kAudioDevicePropertySafetyOffset, scope), UInt32(0)) ?? 0
        let streams = CA.getArray(device, CA.addr(kAudioDevicePropertyStreams, scope), AudioObjectID(0))
        let stream = streams.first.flatMap { CA.get($0, CA.addr(kAudioStreamPropertyLatency), UInt32(0)) } ?? 0
        let total = Double(device32) + Double(safety) + Double(stream) + Double(frames)
        return rate > 0 ? total / rate * 1000 : 0
    }

    // MARK: - One device at a time

    /// The device running the mix right now.
    private func masterUID() -> String? {
        guard let g = graph else { return nil }
        let m = Int(ar_engine_master(core))
        return m >= 0 && m < g.order.count ? g.order[m] : nil
    }

    /// Status after anything changed: which devices run, which clock leads, the latency through it.
    private func refreshStatus() {
        guard let g = graph, let cfg = config, status.state == .running else { return }
        var s = status
        let running = g.order.filter { g.attached[$0] != nil }
        s.devicesInUse = running.map { g.names[$0] ?? $0 }
        s.engineDevices = g.order.map { g.names[$0] ?? $0 }
        s.message = running.isEmpty ? "Waiting for devices…" : "Routing \(running.count) device\(running.count == 1 ? "" : "s")"
        s.warnings = connectionWarnings(cfg, running: Set(running)) + g.otherWarnings
        s.notes = g.notes
        s.sampleRate = g.mixRate
        if let uid = masterUID(), let id = g.attached[uid] {
            let frames = g.blocks[uid] ?? cfg.bufferFrames
            s.clockDeviceName = g.names[uid] ?? uid
            s.bufferFrames = frames
            s.inputLatencyMs = latencyMs(id, kAudioObjectPropertyScopeInput, frames: frames, rate: g.mixRate)
            s.outputLatencyMs = latencyMs(id, kAudioObjectPropertyScopeOutput, frames: frames, rate: g.mixRate)
        } else {
            s.clockDeviceName = "none"
        }
        status = s
    }

    /// Stops one device; its channels go silent, everything else plays on. If it
    /// was running the mix, the engine hands the mix to the next best device first.
    private func detach(_ uid: String, reason: String) {
        guard let g = graph, let i = g.index(uid), g.attached[uid] != nil else { return }
        let wasClock = masterUID() == uid
        removeListeners(uid)
        ar_engine_detach_device(core, i)
        graph?.attached[uid] = nil
        log.event("device_detached", ["device": g.names[uid] ?? uid, "reason": reason, "was_clock": wasClock,
                                      "clock_now": masterUID().flatMap { g.names[$0] } ?? "none"])
        if wasClock {
            ClockHealth.bump(uid, by: 2)
            pushRanks()
        }
        refreshStatus()
        if masterUID() == nil, !(graph?.attached.isEmpty ?? true) {
            // Nothing left can run the mix at this rate (say only a 44.1 kHz device
            // remains): rebuild around what's there.
            scheduleRebuild(after: 0.5, reason: "no running device can lead the mix at \(Int(g.mixRate)) Hz")
        }
    }

    /// (Re)starts one device without touching the others: after it was plugged
    /// in, changed rate, or went quiet.
    private func attach(_ uid: String, setRate: Bool, reason: String) {
        guard let g = graph, let cfg = config, let i = g.index(uid) else { return }
        guard let d = AudioDeviceInfo.all().first(where: { $0.uid == uid }) else {
            log.event("device_attach_skipped", ["device": g.names[uid] ?? uid, "reason": reason, "why": "not connected"])
            return
        }
        // Back with different channels: the slots would point at the wrong ones.
        if let old = builtSignature.first(where: { $0.uid == uid }), old.objectID != 0,
           old.inputs != d.inputChannels || old.outputs != d.outputChannels {
            scheduleRebuild(after: 0, reason: "\(d.name) came back with different channels")
            return
        }
        if setRate { CA.setNominalRate(d.objectID, cfg.sampleRate) }
        let rate = CA.nominalRate(d.objectID) ?? d.sampleRate
        let frames = setBufferFrames(d.objectID, cfg.bufferFrames)
        guard streamsAreFloat32(d.objectID) else {
            log.event("device_attach_skipped", ["device": d.name, "reason": reason, "why": "unsupported sample format"])
            return
        }
        removeListeners(uid)
        let s = ar_engine_attach_device(core, i, d.objectID, rate, UInt32(frames))
        log.event("device_attached", ["device": d.name, "reason": reason, "status": Int(s), "rate": rate,
                                      "buffer_frames": frames, "can_be_clock": abs(rate - g.mixRate) < 0.5,
                                      "clock": masterUID().flatMap { g.names[$0] } ?? "none"])
        guard s == noErr else {
            graph?.attached[uid] = nil
            refreshStatus()
            retryAttach(uid, setRate: setRate, reason: reason)
            return
        }
        attachFailures[uid] = nil
        graph?.attached[uid] = d.objectID
        graph?.rates[uid] = rate
        graph?.blocks[uid] = frames
        graph?.attachedAt[uid] = Date()
        graph?.names[uid] = d.name
        if let k = builtSignature.firstIndex(where: { $0.uid == uid }) {
            builtSignature[k] = DeviceSignature(uid: uid, objectID: d.objectID, inputs: d.inputChannels, outputs: d.outputChannels)
        }
        installListeners(for: uid, d)
        refreshStatus()
    }

    /// The engine refused to (re)start a device, e.g. its mix was busy for too long
    /// or Core Audio said no. Try again a few times, a second apart, unless the
    /// engine is rebuilt or the device comes back some other way meanwhile.
    private func retryAttach(_ uid: String, setRate: Bool, reason: String) {
        let tries = attachFailures[uid, default: 0] + 1
        attachFailures[uid] = tries
        let name = graph?.names[uid] ?? uid
        guard tries <= Self.attachRetries else {
            log.event("device_attach_gave_up", ["device": name, "tries": tries - 1, "reason": reason])
            attachFailures[uid] = nil
            return
        }
        log.event("device_attach_retry", ["device": name, "try": tries, "in_s": 1, "reason": reason])
        let gen = generation
        hal.asyncAfter(deadline: .now() + 1) { [weak self] in
            guard let self, gen == self.generation, self.graph?.attached[uid] == nil else { return }
            self.attach(uid, setRate: setRate, reason: "retry \(tries) of \(Self.attachRetries): \(reason)")
        }
    }

    private func sampleRateChanged(_ uid: String, _ object: AudioObjectID, _ name: String, _ gen: Int) {
        guard let g = graph else { return }
        let rate = CA.nominalRate(object)
        let before = g.rates[uid]
        let current = gen == generation && g.attached[uid] == object
        var changed = false
        if current, let rate, let before { changed = abs(rate - before) > 0.5 }
        var action = !current ? "ignored: from a previous engine" : "none (rate unchanged)"
        var rebuildAll = false
        if changed, let rate {
            let othersCanLead = g.attached.keys.contains { $0 != uid && abs((g.rates[$0] ?? 0) - g.mixRate) < 0.5 }
            rebuildAll = !(abs(rate - g.mixRate) < 0.5 || othersCanLead)
            action = rebuildAll ? "rebuild (no device left at the engine's \(Int(g.mixRate)) Hz)"
                                : "reattach this device only, resampled at its new rate"
        }
        log.event("sample_rate_changed", ["device": name, "rate": rate ?? NSNull(), "rate_at_attach": before ?? NSNull(),
                                          "engine_rate": g.mixRate, "action": action])
        guard changed, let rate else { return }
        if rebuildAll {
            status.message = "Sample rate changed elsewhere — resetting…"
            scheduleRebuild(after: 1.0, reason: "\(name) reported sample rate \(Int(rate)) Hz, and no device is left at the engine's \(Int(g.mixRate)) Hz")
        } else {
            attach(uid, setRate: false, reason: "\(name) changed to \(Int(rate)) Hz")
        }
    }

    // MARK: - Listening

    /// Core Audio delivers notifications with dispatch_sync onto the listener's
    /// queue, and some HAL calls wait for those notifications to be delivered. If
    /// listeners ran on `hal` while `hal` was inside such a call, both would wait
    /// on each other forever. So listeners get their own queue and only ever hand
    /// work to `hal` asynchronously.
    private let notifyQueue = DispatchQueue(label: "com.philipwarda.audioangel.notify")
    /// Raw property changes are read and logged here, off both of the queues above.
    private let observeQueue = DispatchQueue(label: "com.philipwarda.audioangel.observe", qos: .utility)
    private var observeWindows: [String: (start: UInt64, count: Int, suppressed: Int)] = [:] // observeQueue only

    private func listen(_ object: AudioObjectID, _ selector: AudioObjectPropertySelector,
                        _ handler: @escaping () -> Void) -> Listener? {
        var address = CA.addr(selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain)
        let block: AudioObjectPropertyListenerBlock = { [hal] _, _ in hal.async(execute: handler) }
        guard AudioObjectAddPropertyListenerBlock(object, &address, notifyQueue, block) == noErr else { return nil }
        return Listener(object: object, address: address, block: block)
    }

    /// Logs every property change on an object, whatever it is. Decides nothing:
    /// this is the raw record of what Core Audio said, to check the engine's
    /// decisions against.
    private func observeAll(_ object: AudioObjectID, label: String) -> Listener? {
        var address = AudioObjectPropertyAddress(mSelector: kAudioObjectPropertySelectorWildcard,
                                                 mScope: kAudioObjectPropertyScopeWildcard,
                                                 mElement: kAudioObjectPropertyElementWildcard)
        let block: AudioObjectPropertyListenerBlock = { [weak self] count, addresses in
            let when = Date(), ticks = mach_absolute_time()
            let changed = Array(UnsafeBufferPointer(start: addresses, count: Int(count)))
            self?.observeQueue.async { self?.logProperties(object, label, changed, when, ticks) }
        }
        guard AudioObjectAddPropertyListenerBlock(object, &address, notifyQueue, block) == noErr else { return nil }
        return Listener(object: object, address: address, block: block)
    }

    private func logProperties(_ object: AudioObjectID, _ label: String, _ changed: [AudioObjectPropertyAddress],
                               _ when: Date, _ ticks: UInt64) {
        for a in changed {
            // At most 20 of the same change per second; the rest are counted, not listed.
            let key = "\(object)/\(a.mSelector)/\(a.mScope)/\(a.mElement)"
            var w = observeWindows[key] ?? (start: ticks, count: 0, suppressed: 0)
            if DiagnosticLog.seconds(ticks &- w.start) >= 1 {
                if w.suppressed > 0 {
                    log.event("hal_property_suppressed", ["object": label, "property": DiagnosticInfo.propertyName(a.mSelector),
                                                          "count": w.suppressed])
                }
                w = (start: ticks, count: 0, suppressed: 0)
            }
            w.count += 1
            if w.count > 20 {
                w.suppressed += 1
                observeWindows[key] = w
                continue
            }
            observeWindows[key] = w
            log.event("hal_property", [
                "object": label,
                "property": DiagnosticInfo.propertyName(a.mSelector),
                "scope": DiagnosticInfo.fourCC(a.mScope),
                "element": Int(a.mElement),
                "value": DiagnosticInfo.value(of: a.mSelector, on: object) ?? NSNull(),
            ], at: when, ticks: ticks)
        }
    }

    private func remove(_ listener: Listener) {
        var address = listener.address
        AudioObjectRemovePropertyListenerBlock(listener.object, &address, notifyQueue, listener.block)
    }

    private func installSystemListeners() {
        systemListeners = [
            listen(CA.system, kAudioHardwarePropertyDevices) { [weak self] in self?.systemDevicesChanged() },
            listen(CA.system, kAudioHardwarePropertyDefaultOutputDevice) { [weak self] in
                DispatchQueue.main.async { self?.onSystemDevicesChanged?() }
            },
            observeAll(CA.system, label: "system"),
        ].compactMap { $0 }
    }

    /// Devices came or went. Ours are detached or attached one at a time; only a
    /// device that comes back with different channels needs a rebuild.
    private func systemDevicesChanged() {
        DispatchQueue.main.async { self.onSystemDevicesChanged?() }
        let devices = AudioDeviceInfo.all()
        let now = Dictionary(devices.map { ($0.uid, $0.name) }, uniquingKeysWith: { a, _ in a })
        let added = now.filter { knownDevices[$0.key] == nil }.map { ["name": $0.value, "uid": $0.key] }
        let removed = knownDevices.filter { now[$0.key] == nil }.map { ["name": $0.value, "uid": $0.key] }
        knownDevices = now
        guard started, let cfg = config else { return }
        let byUID = Dictionary(devices.map { ($0.uid, $0) }, uniquingKeysWith: { a, _ in a })
        let sig = signature(cfg, byUID)
        var fields: [String: Any] = ["added": added, "removed": removed]

        guard let g = graph else {
            // Not running (waiting for a device, or between retries): any change to ours means try again.
            let affects = sig != builtSignature
            fields["affects_engine"] = affects
            fields["action"] = affects ? "rebuild in 750 ms" : "none"
            log.event("devices_changed", fields)
            if affects {
                status.message = "Devices changed — reconnecting…"
                scheduleRebuild(after: 0.75, reason: "device list changed while not running")
            }
            return
        }

        let usable = Set(usedDevices(cfg, byUID))
        var actions: [String] = []
        var toDetach: [String] = []
        var toAttach: [String] = []
        var rebuildNeeded = false
        for s in sig {
            let name = g.names[s.uid] ?? s.uid
            let present = s.objectID != 0
            let running = g.attached[s.uid] != nil
            if let old = builtSignature.first(where: { $0.uid == s.uid }), old.objectID != 0, present,
               old.inputs != s.inputs || old.outputs != s.outputs {
                actions.append("\(name) has different channels now: rebuild")
                rebuildNeeded = true
            } else if running && !present {
                actions.append("detach \(name)")
                toDetach.append(s.uid)
            } else if running, present, g.attached[s.uid] != s.objectID {
                actions.append("restart \(name) (it came back as a new device)")
                toAttach.append(s.uid)
            } else if !running, present, usable.contains(s.uid) {
                actions.append("attach \(name) in 750 ms")
                toAttach.append(s.uid)
            }
        }
        fields["affects_engine"] = !actions.isEmpty
        fields["action"] = actions.isEmpty ? "none" : actions.joined(separator: "; ")
        if !actions.isEmpty {
            fields["before"] = builtSignature.map(\.logged)
            fields["after"] = sig.map(\.logged)
        }
        log.event("devices_changed", fields)

        if rebuildNeeded {
            status.message = "Devices changed — reconnecting…"
            scheduleRebuild(after: 0.75, reason: "a device in use changed its channels")
            return
        }
        for uid in toDetach { detach(uid, reason: "\(g.names[uid] ?? uid) was unplugged") }
        // USB devices often appear before they're ready; give them a moment.
        let gen = generation
        for uid in toAttach {
            hal.asyncAfter(deadline: .now() + 0.75) { [weak self] in
                guard let self, gen == self.generation else { return }
                self.attach(uid, setRate: true, reason: "\(g.names[uid] ?? uid) was plugged in")
            }
        }
    }

    private func installListeners(for uid: String, _ d: AudioDeviceInfo) {
        let gen = generation
        let object = d.objectID, name = d.name
        var list: [Listener?] = []
        list.append(listen(object, kAudioDeviceProcessorOverload) { [weak self] in
            // Devices settling in the first moments after a start can trip this;
            // that isn't a dropout during playing, so it isn't counted.
            guard let self, gen == self.generation else { return }
            let sinceStart = Date().timeIntervalSince(self.graph?.attachedAt[uid] ?? .distantPast)
            let counted = sinceStart > 2
            log.event("overload", ["device": name, "is_clock": self.masterUID() == uid,
                                   "seconds_since_start": (sinceStart * 1000).rounded() / 1000, "counted": counted])
            guard counted else { return }
            DispatchQueue.main.async { self.onOverload?() }
        })
        list.append(listen(object, kAudioDevicePropertyDeviceIsAlive) { [weak self] in
            guard let self else { return }
            let alive = CA.isAlive(object)
            let current = gen == self.generation && self.graph?.attached[uid] == object
            log.event("device_alive_changed", ["device": name, "alive": alive,
                                               "action": !current ? "ignored: not running" : alive ? "none" : "detach this device only"])
            guard current, !alive else { return }
            self.detach(uid, reason: "\(name) reported it is no longer alive")
        })
        list.append(listen(object, kAudioDevicePropertyNominalSampleRate) { [weak self] in
            self?.sampleRateChanged(uid, object, name, gen)
        })
        list.append(observeAll(object, label: name))
        deviceListeners[uid] = list.compactMap { $0 }
    }

    private func removeListeners(_ uid: String) {
        deviceListeners[uid]?.forEach(remove)
        deviceListeners[uid] = nil
    }

    // MARK: - Watching

    private func startWatchdog() {
        let timer = DispatchSource.makeTimerSource(queue: hal)
        timer.schedule(deadline: .now() + 1, repeating: 0.5)
        timer.setEventHandler { [weak self] in self?.watchdogTick() }
        timer.resume()
        watchdog = timer
    }

    private var ticks = 0

    private func watchdogTick() {
        drainEvents()
        guard status.state == .running, ar_engine_is_running(core), let g = graph else {
            stalledTicks = 0
            return
        }
        countGlitches(g)
        ticks += 1
        guard ticks % 2 == 0 else { return } // the rest once a second

        // One device gone quiet while the rest play: restart just that one.
        for (uid, _) in g.attached {
            guard let i = g.index(uid) else { continue }
            let ms = ar_engine_device_ms_since_callback(core, i)
            let running = Date().timeIntervalSince(g.attachedAt[uid] ?? .distantPast)
            guard running > 3, ms < 0 || ms > Self.deviceSilentRestart * 1000 else { continue }
            if let last = lastDeviceRestart[uid], Date().timeIntervalSince(last) < 5 { continue }
            lastDeviceRestart[uid] = Date()
            log.event("device_silent", ["device": g.names[uid] ?? uid, "ms_since_callback": ms < 0 ? -1 : ms.rounded(),
                                        "action": "restart this device only"])
            ClockHealth.bump(uid, by: 1)
            attach(uid, setRate: false, reason: "no callbacks for \(Int(Self.deviceSilentRestart)) s")
        }

        // No mix at all for 5 s (no device left that can run it): rebuild.
        let count = ar_engine_callback_count(core)
        if count == lastCallbacks {
            stalledTicks += 1
            log.event("watchdog_no_callbacks", [
                "seconds": stalledTicks, "callbacks": Int(count),
                "clock": masterUID().flatMap { g.names[$0] } ?? "none",
                "action": stalledTicks >= 5 ? "rebuild now" : "keep watching",
            ])
            if stalledTicks >= 5 {
                stalledTicks = 0
                status.message = "Audio stalled — restarting…"
                scheduleRebuild(after: 0, reason: "watchdog: no mix for 5 s")
            }
        } else {
            stalledTicks = 0
        }
        lastCallbacks = count
    }

    /// Engine events (clock moves, device stalls), queued lock-free by the audio threads.
    private func drainEvents() {
        guard let g = graph else {
            var ev = ar_event()
            while ar_engine_pop_event(core, &ev) {} // nothing to attribute them to
            return
        }
        func name(_ i: Int32) -> String {
            i >= 0 && Int(i) < g.order.count ? (g.names[g.order[Int(i)]] ?? g.order[Int(i)]) : "none"
        }
        var ev = ar_event()
        var clockMoved = false
        while ar_engine_pop_event(core, &ev) {
            if ev.kind == UInt32(AR_EVENT_MASTER_CHANGED) {
                log.event("clock_moved", ["from": name(ev.from), "to": name(ev.to),
                                          "old_clock_silent_ms": ev.value_ms >= 0 ? ev.value_ms.rounded() : -1,
                                          "why": "the device running the mix stopped calling back"])
                if ev.from >= 0, Int(ev.from) < g.order.count { ClockHealth.bump(g.order[Int(ev.from)], by: 2) }
                clockMoved = true
            } else if ev.kind == UInt32(AR_EVENT_DEVICE_STALLED) {
                log.event("device_stalled", ["device": name(ev.from), "gap_ms": (ev.value_ms * 10).rounded() / 10])
                if ev.from >= 0, Int(ev.from) < g.order.count { ClockHealth.bump(g.order[Int(ev.from)], by: 0.5) }
            }
        }
        if clockMoved {
            pushRanks()
            refreshStatus()
        }
    }

    /// Ports that ran dry or were cut back, and clock moves, are audible: count them as dropouts.
    private func countGlitches(_ g: Graph) {
        var total = ar_engine_master_switches(core)
        for i in 0..<g.order.count {
            var st = ar_device_stats()
            ar_engine_peek_device_stats(core, Int32(i), &st)
            total += st.input.underruns + st.input.resyncs + st.output.underruns + st.output.resyncs
        }
        if total > reportedGlitches {
            let n = Int(total - reportedGlitches)
            DispatchQueue.main.async { for _ in 0..<n { self.onOverload?() } }
        }
        reportedGlitches = total // also when a re-attached device restarted its counters
    }

    private func deviceReport(_ i: Int32, _ uid: String, _ g: Graph) -> [String: Any] {
        var st = ar_device_stats()
        ar_engine_take_device_stats(core, i, &st)
        func r(_ x: Double, _ places: Double = 100) -> Double { (x * places).rounded() / places }
        func port(_ p: ar_port_stats) -> [String: Any] {
            [
                "running": p.state == Int32(AR_PORT_RUNNING),
                "fill_ms": r(p.fill_ms), "target_ms": r(p.target_ms),
                "least_headroom_ms": p.min_headroom_ms >= 0 ? r(p.min_headroom_ms) : -1,
                "ratio": p.ratio, "correction_ppm": r(p.correction_ppm, 10),
                "underruns": Int(p.underruns), "overruns": Int(p.overruns),
                "resyncs": Int(p.resyncs), "starts": Int(p.primes),
            ]
        }
        var d: [String: Any] = [
            "name": g.names[uid] ?? uid,
            "running": st.present,
            "clock": st.is_master,
            "can_be_clock": st.can_be_master,
            "callbacks": Int(st.callbacks),
            "stalls": Int(st.stalls),
            "max_gap_ms": r(st.max_gap_ms),
            "ms_since_callback": st.ms_since_callback < 0 ? -1 : r(st.ms_since_callback, 1),
        ]
        // While a device runs the mix its ports are idle; their numbers would only confuse.
        if st.has_input && !st.is_master { d["in"] = port(st.input) }
        if st.has_output && !st.is_master { d["out"] = port(st.output) }
        return d
    }
}
