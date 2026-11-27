// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
import CQSCtl
import Foundation
import Observation

/// Owns the qsctl connection. All C calls run on one serial queue.
final class ControlLink: @unchecked Sendable {
    private let queue = DispatchQueue(label: "quadsilicon.panel.control", qos: .userInitiated)
    private var ctl: OpaquePointer?
    var onMessage: (@Sendable ([UInt8]) -> Void)?

    init() {
        let ud = Unmanaged.passUnretained(self).toOpaque()
        ctl = qsctl_create({ ud, msg, len in
            guard let ud, let msg else { return }
            let link = Unmanaged<ControlLink>.fromOpaque(ud).takeUnretainedValue()
            link.onMessage?(Array(UnsafeBufferPointer(start: msg, count: len)))
        }, ud)
    }

    deinit { qsctl_destroy(ctl) }

    struct Status: Sendable { var mode: Int32; var error: String; var rate: UInt32? }

    func connect(_ done: @escaping @Sendable (Status) -> Void) {
        queue.async { [self] in
            let mode = qsctl_connect(ctl)
            done(status(mode))
        }
    }

    /// Refresh mode and rate; reconnect if needed.
    func poll(_ done: @escaping @Sendable (Status) -> Void) {
        queue.async { [self] in
            var mode = qsctl_mode(ctl)
            if mode == Int32(QSCTL_NONE.rawValue) { mode = qsctl_connect(ctl) }
            done(status(mode))
        }
    }

    private func status(_ mode: Int32) -> Status {
        var hz: UInt32 = 0
        let rate: UInt32? = mode != Int32(QSCTL_NONE.rawValue) && qsctl_get_rate(ctl, &hz) == 0 ? hz : nil
        return Status(mode: qsctl_mode(ctl), error: String(cString: qsctl_error(ctl)), rate: rate)
    }

    func send(_ writes: [DeviceWrite], done: @escaping @Sendable (_ sent: [[UInt8]], _ error: String?) -> Void) {
        queue.async { [self] in
            var sent: [[UInt8]] = []
            for w in writes {
                let r = w.data.withUnsafeBufferPointer {
                    qsctl_dt1(ctl, w.address[0], w.address[1], w.address[2], w.address[3], $0.baseAddress, $0.count)
                }
                if r != 0 { done(sent, String(cString: qsctl_error(ctl))); return }
                sent.append(Self.dt1Bytes(w))
            }
            done(sent, nil)
        }
    }

    func setRate(_ hz: UInt32, done: @escaping @Sendable (String?) -> Void) {
        queue.async { [self] in
            let r = qsctl_set_rate(ctl, hz)
            done(r == 0 ? nil : String(cString: qsctl_error(ctl)))
        }
    }

    /// Send a complete SysEx message without waiting for a reply.
    func sendRaw(_ msg: [UInt8], done: @escaping @Sendable (String?) -> Void) {
        queue.async { [self] in
            let r = qsctl_sysex(ctl, msg, msg.count)
            done(r == 0 ? nil : String(cString: qsctl_error(ctl)))
        }
    }

    /// Blocking send, for app termination.
    func sendNow(_ w: DeviceWrite) {
        queue.sync {
            _ = w.data.withUnsafeBufferPointer {
                qsctl_dt1(ctl, w.address[0], w.address[1], w.address[2], w.address[3], $0.baseAddress, $0.count)
            }
        }
    }

    /// The DT1 message libquad builds for a write (for the log).
    static func dt1Bytes(_ w: DeviceWrite) -> [UInt8] { Incoming.dt1(w.address, w.data) }
}

struct LogLine: Identifiable {
    let id = UUID()
    let date = Date()
    let outgoing: Bool
    let text: String
}


@MainActor @Observable
final class DeviceModel {
    enum Connection: Equatable { case searching, daemon, direct, demo, unavailable(String) }
    /// Whether the panel shows the device's own settings.
    enum Sync: Equatable { case unknown, reading, synced, unreadable }

    var connection: Connection = .searching
    var rate: UInt32?
    var changingRate = false
    var lastError: String?
    var log: [LogLine] = []
    var sync: Sync = .unknown
    var info = DeviceInfo()
    var autoSens: AutoSensStatus = .off
    var meters = Meters()
    var showMeters: Bool {
        didSet {
            UserDefaults.standard.set(showMeters, forKey: "showMeters")
            if !showMeters { meters = Meters() }
            send([Param.meters(showMeters)])
        }
    }

    var state: PanelState { didSet { if connection != .demo { save() } } }

    @ObservationIgnored private let link = ControlLink()
    @ObservationIgnored private var pending: [[UInt8]: DeviceWrite] = [:]   // keyed by address
    @ObservationIgnored private var pendingOrder: [[UInt8]] = []
    @ObservationIgnored private var flushScheduled = false
    @ObservationIgnored private var recentWrites: [[UInt8]: Date] = [:]
    @ObservationIgnored private var lastMeterAt: Date?
    @ObservationIgnored private var readTask: Task<Void, Never>?
    @ObservationIgnored private var timers: [Timer] = []

    static let rates: [UInt32] = [44100, 48000, 96000, 192000]
    static let readRequest = Incoming.readRequest

    init() {
        if let data = UserDefaults.standard.data(forKey: "panelState"),
           let s = try? JSONDecoder().decode(PanelState.self, from: data) {
            state = s
        } else {
            state = PanelState()
        }
        showMeters = UserDefaults.standard.object(forKey: "showMeters") as? Bool ?? true
        if ProcessInfo.processInfo.environment["QS_DEMO"] != nil { startDemo(); return }

        link.onMessage = { [weak self] msg in
            Task { @MainActor in self?.receive(msg) }
        }
        link.connect { [weak self] st in Task { @MainActor in self?.apply(st) } }
        timers.append(Timer.scheduledTimer(withTimeInterval: 2, repeats: true) { [weak self] _ in
            Task { @MainActor in self?.poll() }
        })
        timers.append(Timer.scheduledTimer(withTimeInterval: 0.5, repeats: true) { [weak self] _ in
            Task { @MainActor in self?.meterWatchdog() }
        })
        NotificationCenter.default.addObserver(forName: NSNotification.Name("NSApplicationWillTerminateNotification"),
                                               object: nil, queue: .main) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self, self.isConnected, self.showMeters else { return }
                self.link.sendNow(Param.meters(false))
            }
        }
    }

    var isConnected: Bool { [.daemon, .direct, .demo].contains(connection) }

    private func poll() {
        guard !changingRate, connection != .demo else { return }
        link.poll { [weak self] st in Task { @MainActor in self?.apply(st) } }
    }

    private func apply(_ st: ControlLink.Status) {
        let was = isConnected
        switch st.mode {
        case Int32(QSCTL_DAEMON.rawValue): connection = .daemon
        case Int32(QSCTL_DIRECT.rawValue): connection = .direct
        default: connection = .unavailable(st.error.isEmpty ? "QUAD-CAPTURE not connected" : st.error)
        }
        rate = st.rate
        if isConnected && !was {
            lastMeterAt = nil
            readDevice()
        } else if !isConnected && was {
            readTask?.cancel()
            sync = .unknown
            autoSens = .off
            meters = Meters()
        }
    }

    private func save() {
        if let data = try? JSONEncoder().encode(state) { UserDefaults.standard.set(data, forKey: "panelState") }
    }

    func addLog(_ outgoing: Bool, _ text: String) {
        log.append(LogLine(outgoing: outgoing, text: text))
        if log.count > 400 { log.removeFirst(log.count - 400) }
    }

    // MARK: device -> panel

    /// Every SysEx message the device sends (replies, meters, front-panel changes).
    func receive(_ msg: [UInt8]) {
        guard let m = Incoming.parse(msg) else {
            addLog(false, Hex.string(msg) + "  (not a QUAD-CAPTURE DT1)")
            return
        }
        switch m {
        case .meters(let v):
            // Not logged: they arrive many times a second.
            if showMeters { meters = v }
            lastMeterAt = Date()
        case .block(let b):
            addLog(false, Hex.string(msg))
            state = b.state
            info = b.info
            autoSens = b.autoSens
            sync = .synced
            readTask?.cancel()
        case .parameter(let address, let data):
            addLog(false, Hex.string(msg))
            // A knob being dragged wins over the device's report of an older value.
            if pending[address] != nil { return }
            if let t = recentWrites[address], Date().timeIntervalSince(t) < 0.5 { return }
            var s = state, i = info, a = autoSens
            guard Incoming.apply(address: address, data: data, to: &s, info: &i, autoSens: &a) else { return }
            if s != state { state = s }
            if i != info { info = i }
            if a != autoSens { autoSens = a }
        }
    }

    /// Ask for the full parameter block; retry once a second, 3 times.
    func readDevice() {
        guard isConnected else { return }
        readTask?.cancel()
        sync = .reading
        readTask = Task { [weak self] in
            for _ in 0..<3 {
                guard let self, !Task.isCancelled else { return }
                self.sendRaw(Self.readRequest)
                try? await Task.sleep(for: .seconds(1))
                if Task.isCancelled || self.sync != .reading { return }
            }
            self?.sync = .unreadable
        }
    }

    private func sendRaw(_ msg: [UInt8]) {
        addLog(true, Hex.string(msg))
        if connection == .demo { demoReply(msg); return }
        link.sendRaw(msg) { [weak self] err in
            guard let err else { return }
            Task { @MainActor in self?.lastError = err; self?.poll() }
        }
    }

    /// Re-enable metering when no meter message came for 500 ms.
    private func meterWatchdog() {
        guard isConnected, showMeters, connection != .demo else { return }
        if let t = lastMeterAt, Date().timeIntervalSince(t) < 0.6 { return }
        if lastMeterAt != nil { meters = Meters() }   // stale
        let w = Param.meters(true)
        if lastMeterAt == nil && !log.contains(where: { $0.text == Hex.string(ControlLink.dt1Bytes(w)) }) {
            addLog(true, Hex.string(ControlLink.dt1Bytes(w)))   // log only the first attempt
        }
        link.send([w]) { _, _ in }
    }

    // MARK: panel -> device

    /// Queue writes; knob drags are coalesced so only the latest value per address is sent.
    func send(_ writes: [DeviceWrite]) {
        guard isConnected else { return }
        for w in writes {
            if pending[w.address] == nil { pendingOrder.append(w.address) }
            pending[w.address] = w
        }
        guard !flushScheduled else { return }
        flushScheduled = true
        Task { @MainActor in
            try? await Task.sleep(for: .milliseconds(25))
            flush()
        }
    }

    private func flush() {
        let batch = pendingOrder.compactMap { pending[$0] }
        pending.removeAll()
        pendingOrder.removeAll()
        flushScheduled = false
        guard !batch.isEmpty else { return }
        let now = Date()
        for w in batch { recentWrites[w.address] = now }
        if connection == .demo {
            for w in batch { addLog(true, Hex.string(ControlLink.dt1Bytes(w))) }
            return
        }
        link.send(batch) { [weak self] sent, err in
            Task { @MainActor in
                guard let self else { return }
                for m in sent { self.addLog(true, Hex.string(m)) }
                if let err { self.lastError = err; self.poll() }
            }
        }
    }

    func applyAll() {
        if info.main != 0 {
            // One block write: single writes cannot set Input 1 and 2 apart (blockWrite).
            var i = info
            if let r = rate, let k = Self.rates.firstIndex(of: r) { i.status1 = UInt8(k) }   // rate index
            send([state.blockWrite(info: i, autoSens: autoSens)])
        } else {
            send(state.allWrites)   // block never read: no version fields to send back
        }
        readTask?.cancel()
        sync = .synced
    }

    // MARK: edits

    func setChannel(_ ch: Int, _ param: Param, _ value: Int, update: (inout ChannelState) -> Void) {
        let targets = state.link ? [0, 1] : [ch]
        for c in targets { update(&state.channels[c]) }
        send(targets.map { param.write(channel: $0, value: value) })
    }

    func setLink(_ on: Bool) {
        state.link = on
        var writes = [Param.link(on)]
        if on {
            // Linked channels follow channel 1.
            state.channels[1] = state.channels[0]
            writes += state.channels[1].writes(channel: 1)
        }
        send(writes)
    }

    func setMix(_ idx: Int, db: Double) {
        state.mixDb[idx] = db
        send([Param.mix(idx, db: db)])
    }

    func setDigitalIn(_ auto: Bool) { state.digitalIn = auto; send([Param.digitalIn(auto)]) }
    func setDigitalOut(_ v: Int) { state.digitalOut = v; send([Param.digitalOut(v)]) }
    func setAutoSensMode(_ auto: Bool) { state.autoSensAuto = auto; send([Param.autoSensMode(auto)]) }
    func setAutoSensMargin(_ v: Int) { state.autoSensMargin = v; send([Param.autoSensMargin(v)]) }

    /// Same as the AUTO-SENS button on the device. Progress comes back as autoSens.
    func pressAutoSens() {
        send([Param.autoSensButton])
        if connection == .demo { autoSens = autoSens == .off ? .blinking : .off }
    }

    /// Factory reset, then read the resulting settings back.
    func initializeDevice() {
        send([Param.initialize])
        Task { @MainActor [weak self] in
            try? await Task.sleep(for: .milliseconds(1500))
            self?.readDevice()
        }
    }

    func setRate(_ hz: UInt32) {
        guard hz != rate, isConnected, connection != .demo else { return }
        changingRate = true
        lastError = nil
        addLog(true, "sample rate \(rate.map(String.init) ?? "?") → \(hz) Hz (vendor request)")
        link.setRate(hz) { [weak self] err in
            Task { @MainActor in
                guard let self else { return }
                self.changingRate = false
                if let err { self.lastError = "Sample rate: \(err)" }
                self.poll()
            }
        }
    }

    // MARK: demo (QS_DEMO=1): no device; synthetic replies and meters through the real parser

    private func startDemo() {
        connection = .demo
        rate = 48000
        readDevice()
        let start = Date()
        timers.append(Timer.scheduledTimer(withTimeInterval: 0.05, repeats: true) { [weak self] _ in
            let t = Date().timeIntervalSince(start)
            func raw(_ db: Double) -> Int { Int(16383 * pow(10, db / 20)) }
            let a = -18 + 9 * sin(t * 2.1), b = -24 + 10 * sin(t * 1.3 + 1)
            let v = [raw(a), raw(b), raw(a + 3), raw(b + 2), raw(max(a, b) + 4), raw(max(a, b) + 3),
                     raw(-4 - 3 * sin(t * 2.1)), raw(-1.5 - sin(t * 1.3))]
            let msg = Incoming.encodeMeters(v)
            Task { @MainActor in self?.receive(msg) }
        })
    }

    private func demoReply(_ msg: [UInt8]) {
        guard msg == Self.readRequest else { return }
        var s = state
        s.channels[0].sens = 62; s.channels[0].compOn = true; s.channels[0].threshold = 32
        s.channels[1].sens = 40; s.channels[1].loCut = true
        s.mixDb = [0, -6, -.infinity]
        let reply = Incoming.encodeBlock(s, info: DeviceInfo(bios: 0x0100_0003, main: 0x0102_0010))
        Task { @MainActor [weak self] in
            try? await Task.sleep(for: .milliseconds(300))
            self?.receive(reply)
        }
    }
}
