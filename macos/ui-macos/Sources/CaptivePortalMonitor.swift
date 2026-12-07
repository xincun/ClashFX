import Foundation
import SystemConfiguration

/// Watches macOS SCDynamicStore `State:/Network/Interface/[^/]+/CaptiveNetwork`
/// keys and notifies clashfx-daemon immediately on a serialized queue so OS
/// system proxy on the captive interface is paused before Captive Network
/// Assistant reads proxy configuration (~199ms window).
final class CaptivePortalMonitor {
    struct State: Equatable {
        var active: Bool = false
        var iface: String = ""
        var stage: String = ""
        var waitingOnUI: Bool = false
    }

    private static let keyPattern = "State:/Network/Interface/[^/]+/CaptiveNetwork"
    private static let activeStages: Set<String> = [
        "maintain",
        "detecting",
        "probe",
        "redirect",
        "authenticating",
        "captive",
        "uirequired",
        "websheet",
        "presentingui",
        "thirdpartyapp",
    ]

    private let onChange: (State) -> Void
    private let storeQueue = DispatchQueue(label: "com.clashfx.captive.store", qos: .userInitiated)
    private let sendQueue = DispatchQueue(label: "com.clashfx.captive.send", qos: .userInitiated)
    private let stateLock = NSLock()

    private var store: SCDynamicStore?
    private var started = false
    private var stopped = false
    private var hasReported = false
    private var lastReported = State()
    private var pendingState: State?
    private var sendScheduled = false

    init(onChange: @escaping (State) -> Void) {
        self.onChange = onChange
    }

    deinit {
        stop()
    }

    func start() {
        stateLock.lock()
        if started || stopped {
            stateLock.unlock()
            return
        }
        started = true
        stateLock.unlock()

        var context = SCDynamicStoreContext(
            version: 0,
            info: Unmanaged.passUnretained(self).toOpaque(),
            retain: nil,
            release: nil,
            copyDescription: nil
        )
        let callback: SCDynamicStoreCallBack = { _, _, info in
            guard let info else { return }
            let monitor = Unmanaged<CaptivePortalMonitor>.fromOpaque(info).takeUnretainedValue()
            monitor.evaluateOnStoreQueue(forceEmit: false)
        }

        guard let dynStore = SCDynamicStoreCreate(nil, "com.clashfx.captive" as CFString, callback, &context) else {
            return
        }
        let patterns = [Self.keyPattern] as CFArray
        guard SCDynamicStoreSetNotificationKeys(dynStore, nil, patterns),
              SCDynamicStoreSetDispatchQueue(dynStore, storeQueue) else {
            return
        }

        stateLock.lock()
        self.store = dynStore
        stateLock.unlock()

        storeQueue.async { [weak self] in
            self?.evaluateOnStoreQueue(forceEmit: false)
        }
    }

    func stop() {
        stateLock.lock()
        if stopped {
            stateLock.unlock()
            return
        }
        stopped = true
        let dynStore = store
        store = nil
        pendingState = nil
        stateLock.unlock()

        if let dynStore {
            SCDynamicStoreSetDispatchQueue(dynStore, nil)
            // Drain any in-flight callback on storeQueue before releasing self.
            storeQueue.sync {}
        }
    }

    private static func isVirtualInterface(_ name: String) -> Bool {
        let low = name.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return low.isEmpty
            || low == "lo0"
            || low.hasPrefix("utun")
            || low.hasPrefix("awdl")
            || low.hasPrefix("llw")
            || low.hasPrefix("bridge")
            || low.hasPrefix("ipsec")
            || low.hasPrefix("ppp")
    }

    private static func parseBool(_ raw: Any?) -> Bool {
        if let b = raw as? Bool { return b }
        if let n = raw as? NSNumber { return n.boolValue }
        if let s = raw as? String {
            let low = s.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            return low == "true" || low == "yes" || low == "1"
        }
        return false
    }

    private static func isActiveCaptive(stage: String, waitingOnUI: Bool) -> Bool {
        if waitingOnUI {
            return true
        }
        return activeStages.contains(stage.trimmingCharacters(in: .whitespacesAndNewlines).lowercased())
    }

    private func evaluateOnStoreQueue(forceEmit: Bool) {
        stateLock.lock()
        let dynStore = store
        let isStopped = stopped
        stateLock.unlock()
        guard !isStopped, let dynStore else { return }

        let next = readCurrentState(from: dynStore)

        stateLock.lock()
        let shouldEmit: Bool
        if forceEmit {
            shouldEmit = true
        } else if !hasReported {
            // Avoid an unnecessary RPC on startup when already idle/online;
            // always report immediately if startup happens inside a captive portal.
            shouldEmit = next.active
        } else {
            shouldEmit = (next != lastReported)
        }
        if shouldEmit {
            hasReported = true
            lastReported = next
            pendingState = next
            let needsSchedule = !sendScheduled
            sendScheduled = true
            stateLock.unlock()
            if needsSchedule {
                sendQueue.async { [weak self] in
                    self?.drainPendingOnSendQueue()
                }
            }
        } else {
            hasReported = true
            lastReported = next
            stateLock.unlock()
        }
    }

    private func drainPendingOnSendQueue() {
        while true {
            stateLock.lock()
            if stopped {
                pendingState = nil
                sendScheduled = false
                stateLock.unlock()
                return
            }
            guard let st = pendingState else {
                sendScheduled = false
                stateLock.unlock()
                return
            }
            pendingState = nil
            stateLock.unlock()

            AppLogger.shared.info(
                "captive",
                "state changed active=\(st.active) iface=\(st.iface) stage=\(st.stage) waitingOnUI=\(st.waitingOnUI)"
            )
            onChange(st)
        }
    }

    private func readCurrentState(from dynStore: SCDynamicStore) -> State {
        guard let keys = SCDynamicStoreCopyKeyList(dynStore, Self.keyPattern as CFString) as? [String] else {
            return State()
        }
        let prefix = "State:/Network/Interface/"
        let suffix = "/CaptiveNetwork"
        for key in keys.sorted() {
            guard key.hasPrefix(prefix), key.hasSuffix(suffix) else { continue }
            let start = key.index(key.startIndex, offsetBy: prefix.count)
            let end = key.index(key.endIndex, offsetBy: -suffix.count)
            guard start < end else { continue }
            let iface = String(key[start..<end])
            if iface.contains("/") || Self.isVirtualInterface(iface) {
                continue
            }
            guard let dict = SCDynamicStoreCopyValue(dynStore, key as CFString) as? [String: Any] else {
                continue
            }
            let stage = (dict["Stage"] as? String)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            let waitingOnUI = Self.parseBool(dict["WaitingOnUI"])
            if Self.isActiveCaptive(stage: stage, waitingOnUI: waitingOnUI) {
                return State(active: true, iface: iface, stage: stage, waitingOnUI: waitingOnUI)
            }
        }
        return State()
    }
}
