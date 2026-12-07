import CryptoKit
import Darwin
import Foundation

struct DaemonConfig {
    var pipePath: String
    var dataDir: String
    var binDir: String
    var resourceDir: String
    var dashboardDir: String

    static func resolveDefault() -> DaemonConfig {
        let bundleURL = Bundle.main.bundleURL
        let macOSDir = bundleURL.appendingPathComponent("Contents/MacOS").path
        let resDir = Bundle.main.resourceURL?.path
            ?? bundleURL.appendingPathComponent("Contents/Resources").path
        let dashDir = (resDir as NSString).appendingPathComponent("dashboard")
        let defaultSock = "/tmp/clashfx-\(getuid())/daemon.sock"
        return DaemonConfig(
            pipePath: defaultSock,
            dataDir: "",
            binDir: macOSDir,
            resourceDir: resDir,
            dashboardDir: dashDir
        )
    }
}

final class DaemonClient {
    let config: DaemonConfig

    var onConnectionChanged: ((Bool) -> Void)?
    var onStateChanged: (([String: Any]) -> Void)?

    private let stateLock = NSLock()
    private let rpcQueue = DispatchQueue(label: "com.clashfx.daemon.rpc", attributes: .concurrent)
    private let subQueue = DispatchQueue(label: "com.clashfx.daemon.subscribe")

    private var running = false
    private var shouldReconnect = true
    private var connected = false
    private var latestSnapshot: [String: Any] = [:]
    private var nextReqID: Int64 = 10
    private var subscribeFd: Int32 = -1
    private var lastSpawnAttempt = Date.distantPast

    init(config: DaemonConfig) {
        self.config = config
    }

    var isConnected: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return connected
    }

    var snapshot: [String: Any] {
        stateLock.lock()
        defer { stateLock.unlock() }
        return latestSnapshot
    }

    func start() {
        stateLock.lock()
        if running {
            stateLock.unlock()
            return
        }
        running = true
        shouldReconnect = true
        stateLock.unlock()

        subQueue.async { [weak self] in
            self?.subscribeLoop()
        }
    }

    func stopReconnect() {
        stateLock.lock()
        shouldReconnect = false
        running = false
        let fd = subscribeFd
        if fd >= 0 {
            Darwin.shutdown(fd, SHUT_RDWR)
        }
        stateLock.unlock()
    }

    static func ensurePrivateRuntimeDir() -> String? {
        let runtimeDir = "/tmp/clashfx-\(getuid())"
        var st = stat()
        if Darwin.lstat(runtimeDir, &st) == 0 {
            let isDir = (st.st_mode & S_IFMT) == S_IFDIR
            guard isDir, st.st_uid == getuid() else {
                return nil
            }
            _ = Darwin.chmod(runtimeDir, 0o700)
            return runtimeDir
        }
        if Darwin.mkdir(runtimeDir, 0o700) != 0 && errno != EEXIST {
            return nil
        }
        if Darwin.lstat(runtimeDir, &st) == 0 {
            let isDir = (st.st_mode & S_IFMT) == S_IFDIR
            guard isDir, st.st_uid == getuid() else {
                return nil
            }
            _ = Darwin.chmod(runtimeDir, 0o700)
            return runtimeDir
        }
        return nil
    }

    func call(
        method: String,
        params: [String: Any] = [:],
        timeoutSeconds: Int = 30,
        completion: ((Bool, Any?, String, String) -> Void)? = nil
    ) {
        rpcQueue.async { [weak self] in
            guard let self else { return }
            let result = self.performBlockingRPC(method: method, params: params, timeoutSeconds: timeoutSeconds)
            if let completion {
                DispatchQueue.main.async {
                    completion(result.ok, result.data, result.error, result.errorCode)
                }
            }
        }
    }

    func callSync(
        method: String,
        params: [String: Any] = [:],
        timeoutSeconds: Int = 5
    ) -> Bool {
        performBlockingRPC(method: method, params: params, timeoutSeconds: timeoutSeconds).ok
    }

    @discardableResult
    func sendQuitDaemonSync(
        forceRestoreProxy: Bool = false,
        killAiClients: Bool = false,
        killAiIfLocked: Bool = false,
        timeoutSeconds: Int = 2
    ) -> Bool {
        stopReconnect()
        var params: [String: Any] = [:]
        if forceRestoreProxy {
            params["force_restore_proxy"] = true
        }
        if killAiClients {
            params["kill_ai_clients"] = true
        }
        if killAiIfLocked {
            params["kill_ai_if_locked"] = true
        }
        let res = performBlockingRPC(method: "quit_daemon", params: params, timeoutSeconds: timeoutSeconds)
        return res.ok
    }

    // MARK: - Private Networking

    private func resolvedSocketPath() -> String {
        let raw = config.pipePath.trimmingCharacters(in: .whitespacesAndNewlines)
        let candidate = raw.isEmpty ? "/tmp/clashfx-\(getuid())/daemon.sock" : raw
        if candidate.utf8.count <= 96 {
            return candidate
        }
        let digest = SHA256.hash(data: Data(candidate.utf8))
        let hex = digest.prefix(6).map { String(format: "%02x", $0) }.joined()
        return "/tmp/clashfx-\(getuid())/ep-\(hex).sock"
    }

    private func allocateRequestID() -> Int64 {
        stateLock.lock()
        defer {
            stateLock.unlock()
        }
        let id = nextReqID
        nextReqID += 1
        return id
    }

    private func dialSocket(receiveTimeoutSec: Int) -> Int32 {
        let sockPath = resolvedSocketPath()
        let utf8 = Array(sockPath.utf8)
        guard !utf8.isEmpty && utf8.count < MemoryLayout.size(ofValue: sockaddr_un().sun_path) else {
            return -1
        }

        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { return -1 }

        var noSigPipe: Int32 = 1
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, socklen_t(MemoryLayout<Int32>.size))

        var sndTv = timeval(tv_sec: 5, tv_usec: 0)
        _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sndTv, socklen_t(MemoryLayout<timeval>.size))

        if receiveTimeoutSec > 0 {
            var rcvTv = timeval(tv_sec: receiveTimeoutSec, tv_usec: 0)
            _ = Darwin.setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcvTv, socklen_t(MemoryLayout<timeval>.size))
        }

        var addr = sockaddr_un()
        addr.sun_len = UInt8(MemoryLayout<sockaddr_un>.size)
        addr.sun_family = sa_family_t(AF_UNIX)
        withUnsafeMutableBytes(of: &addr.sun_path) { rawBuf in
            rawBuf.initializeMemory(as: UInt8.self, repeating: 0)
            for (idx, byte) in utf8.enumerated() where idx + 1 < rawBuf.count {
                rawBuf[idx] = byte
            }
        }

        let res = withUnsafePointer(to: &addr) { ptr -> Int32 in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sockPtr in
                Darwin.connect(fd, sockPtr, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if res != 0 {
            Darwin.close(fd)
            return -1
        }
        return fd
    }

    private func spawnDaemonIfNeeded() {
        stateLock.lock()
        let now = Date()
        if now.timeIntervalSince(lastSpawnAttempt) < 4.0 {
            stateLock.unlock()
            return
        }
        lastSpawnAttempt = now
        stateLock.unlock()

        var candidates: [String] = []
        if !config.binDir.isEmpty {
            candidates.append((config.binDir as NSString).appendingPathComponent("clashfx-daemon"))
        }
        if let execURL = Bundle.main.executableURL {
            candidates.append(execURL.deletingLastPathComponent().appendingPathComponent("clashfx-daemon").path)
        }
        guard let daemonPath = candidates.first(where: { FileManager.default.isExecutableFile(atPath: $0) }) else {
            AppLogger.shared.logThrottled(
                key: "daemon-missing",
                interval: 30,
                component: "daemon-client",
                level: "ERROR",
                "clashfx-daemon binary not found in candidates: \(candidates.joined(separator: ", "))"
            )
            return
        }

        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: daemonPath)
        var args: [String] = []
        if !config.pipePath.isEmpty {
            args.append(contentsOf: ["-pipe", config.pipePath])
        }
        if !config.dataDir.isEmpty {
            args.append(contentsOf: ["-data-dir", config.dataDir])
        }
        if !config.binDir.isEmpty {
            args.append(contentsOf: ["-bin-dir", config.binDir])
        }
        if !config.resourceDir.isEmpty {
            args.append(contentsOf: ["-resource-dir", config.resourceDir])
        }
        if !config.dashboardDir.isEmpty {
            args.append(contentsOf: ["-dashboard-dir", config.dashboardDir])
        }
        proc.arguments = args
        proc.standardInput = FileHandle.nullDevice

        if let runtimeDir = DaemonClient.ensurePrivateRuntimeDir() {
            let logPath = (runtimeDir as NSString).appendingPathComponent("daemon.log")
            var lst = stat()
            let logSafe = (Darwin.lstat(logPath, &lst) != 0)
                || ((lst.st_mode & S_IFMT) == S_IFREG && lst.st_uid == getuid())
            if logSafe {
                if let attrs = try? FileManager.default.attributesOfItem(atPath: logPath),
                   let size = attrs[.size] as? NSNumber,
                   size.int64Value > 2 * 1024 * 1024 {
                    try? Data().write(to: URL(fileURLWithPath: logPath), options: .atomic)
                } else if !FileManager.default.fileExists(atPath: logPath) {
                    FileManager.default.createFile(
                        atPath: logPath,
                        contents: nil,
                        attributes: [.posixPermissions: 0o600]
                    )
                }
                let logHandle = FileHandle(forWritingAtPath: logPath)
                _ = try? logHandle?.seekToEnd()
                proc.standardOutput = logHandle ?? FileHandle.nullDevice
                proc.standardError = logHandle ?? FileHandle.nullDevice
                do {
                    try proc.run()
                    AppLogger.shared.info("daemon-client", "spawned clashfx-daemon pid=\(proc.processIdentifier) path=\(daemonPath)")
                } catch {
                    AppLogger.shared.error("daemon-client", "failed to spawn clashfx-daemon (\(daemonPath)): \(error.localizedDescription)")
                }
                try? logHandle?.close()
                return
            }
        }
        proc.standardOutput = FileHandle.nullDevice
        proc.standardError = FileHandle.nullDevice
        do {
            try proc.run()
            AppLogger.shared.info("daemon-client", "spawned clashfx-daemon (no stdio log) pid=\(proc.processIdentifier) path=\(daemonPath)")
        } catch {
            AppLogger.shared.error("daemon-client", "failed to spawn clashfx-daemon (\(daemonPath)): \(error.localizedDescription)")
        }
    }

    private func writeAll(fd: Int32, data: Data) -> Bool {
        data.withUnsafeBytes { rawBuf -> Bool in
            guard let base = rawBuf.baseAddress else { return true }
            var written = 0
            while written < data.count {
                let n = Darwin.write(fd, base.advanced(by: written), data.count - written)
                if n <= 0 {
                    if errno == EINTR { continue }
                    return false
                }
                written += n
            }
            return true
        }
    }

    private func performBlockingRPC(
        method: String,
        params: [String: Any],
        timeoutSeconds: Int
    ) -> (ok: Bool, data: Any?, error: String, errorCode: String) {
        var fd = dialSocket(receiveTimeoutSec: timeoutSeconds)
        if fd < 0 {
            stateLock.lock()
            let allowSpawn = shouldReconnect && method != "quit_daemon"
            stateLock.unlock()
            if allowSpawn {
                spawnDaemonIfNeeded()
                for _ in 0..<8 {
                    Thread.sleep(forTimeInterval: 0.15)
                    fd = dialSocket(receiveTimeoutSec: timeoutSeconds)
                    if fd >= 0 { break }
                }
            }
        }
        guard fd >= 0 else {
            AppLogger.shared.logThrottled(
                key: "rpc-dial-\(method)",
                interval: 15,
                component: "daemon-client",
                level: "WARN",
                "RPC \(method) failed: not connected to clashfx-daemon (sock=\(resolvedSocketPath()))"
            )
            return (false, nil, "Not connected to clashfx-daemon", "")
        }
        defer { Darwin.close(fd) }

        let reqObj: [String: Any] = [
            "id": allocateRequestID(),
            "method": method,
            "params": params,
        ]
        guard JSONSerialization.isValidJSONObject(reqObj),
              var payload = try? JSONSerialization.data(withJSONObject: reqObj, options: []) else {
            AppLogger.shared.error("daemon-client", "RPC \(method) failed to serialize request")
            return (false, nil, "Failed to serialize RPC request", "")
        }
        payload.append(0x0A)
        guard writeAll(fd: fd, data: payload) else {
            AppLogger.shared.warn("daemon-client", "RPC \(method) write failed: \(String(cString: strerror(errno)))")
            return (false, nil, "Failed to send RPC request to clashfx-daemon", "")
        }

        var lineBuf = Data()
        var chunk = [UInt8](repeating: 0, count: 16384)
        var scanOffset = 0
        while true {
            let n = Darwin.read(fd, &chunk, chunk.count)
            if n < 0 {
                if errno == EINTR { continue }
                let errMsg = String(cString: strerror(errno))
                AppLogger.shared.warn("daemon-client", "RPC \(method) read error (timeout=\(timeoutSeconds)s): \(errMsg)")
                return (false, nil, "RPC read error: \(errMsg)", "")
            }
            if n == 0 {
                break
            }
            lineBuf.append(contentsOf: chunk[0..<n])
            let searchStart = lineBuf.index(lineBuf.startIndex, offsetBy: scanOffset)
            if let nlIndex = lineBuf[searchStart..<lineBuf.endIndex].firstIndex(of: 0x0A) {
                lineBuf = lineBuf.subdata(in: lineBuf.startIndex..<nlIndex)
                break
            }
            scanOffset = lineBuf.count
        }

        guard !lineBuf.isEmpty,
              let jsonObj = try? JSONSerialization.jsonObject(with: lineBuf, options: []) as? [String: Any]
        else {
            AppLogger.shared.warn("daemon-client", "RPC \(method) invalid/empty response (bytes=\(lineBuf.count))")
            return (false, nil, "Invalid or empty response from clashfx-daemon", "")
        }

        let ok = (jsonObj["ok"] as? Bool) ?? false
        let data = jsonObj["data"]
        let error = (jsonObj["error"] as? String) ?? ""
        let errorCode = (jsonObj["error_code"] as? String) ?? ""
        if !ok && errorCode != "SERVICE_INSTALL_REQUIRED" {
            AppLogger.shared.warn("daemon-client", "RPC \(method) returned error (code=\(errorCode)): \(error)")
        }
        return (ok, data, error, errorCode)
    }

    private func setConnected(_ value: Bool) {
        stateLock.lock()
        let changed = (connected != value)
        connected = value
        stateLock.unlock()

        if changed {
            AppLogger.shared.info("daemon-client", "connection state changed -> connected=\(value) sock=\(resolvedSocketPath())")
            DispatchQueue.main.async { [weak self] in
                self?.onConnectionChanged?(value)
            }
        }
    }

    private func subscribeLoop() {
        while true {
            stateLock.lock()
            let keepGoing = shouldReconnect
            stateLock.unlock()
            if !keepGoing { return }

            let fd = dialSocket(receiveTimeoutSec: 0)
            if fd < 0 {
                setConnected(false)
                AppLogger.shared.logThrottled(
                    key: "sub-dial-fail",
                    interval: 30,
                    component: "daemon-client",
                    level: "WARN",
                    "subscribe dial failed (sock=\(resolvedSocketPath()), errno=\(errno): \(String(cString: strerror(errno))))"
                )
                spawnDaemonIfNeeded()
                Thread.sleep(forTimeInterval: 0.75)
                continue
            }

            stateLock.lock()
            if !shouldReconnect {
                stateLock.unlock()
                Darwin.close(fd)
                return
            }
            subscribeFd = fd
            stateLock.unlock()

            let subReq = "{\"id\":1,\"method\":\"subscribe\"}\n"
            if let data = subReq.data(using: .utf8), writeAll(fd: fd, data: data) {
                setConnected(true)
                let endReason = readSubscribeStream(fd: fd)
                AppLogger.shared.warn("daemon-client", "subscribe stream ended (\(endReason))")
            } else {
                AppLogger.shared.warn("daemon-client", "subscribe request write failed (errno=\(errno): \(String(cString: strerror(errno))))")
            }

            stateLock.lock()
            if subscribeFd == fd {
                subscribeFd = -1
            }
            let stillActive = shouldReconnect
            stateLock.unlock()
            Darwin.close(fd)
            setConnected(false)

            if !stillActive { return }
            Thread.sleep(forTimeInterval: 0.8)
        }
    }

    private func readSubscribeStream(fd: Int32) -> String {
        var buffer = Data()
        var chunk = [UInt8](repeating: 0, count: 32768)
        var scanOffset = 0
        while true {
            let n = Darwin.read(fd, &chunk, chunk.count)
            if n < 0 {
                if errno == EINTR { continue }
                return "read error errno=\(errno) (\(String(cString: strerror(errno))))"
            }
            if n == 0 {
                return "EOF"
            }
            buffer.append(contentsOf: chunk[0..<n])
            var lineStart = buffer.startIndex
            var searchFrom = buffer.index(buffer.startIndex, offsetBy: scanOffset)
            while searchFrom < buffer.endIndex,
                  let nlIndex = buffer[searchFrom..<buffer.endIndex].firstIndex(of: 0x0A) {
                let lineData = buffer.subdata(in: lineStart..<nlIndex)
                if !lineData.isEmpty,
                   let obj = try? JSONSerialization.jsonObject(with: lineData, options: []) as? [String: Any] {
                    handleStreamObject(obj)
                }
                lineStart = buffer.index(after: nlIndex)
                searchFrom = lineStart
            }
            if lineStart > buffer.startIndex {
                if lineStart == buffer.endIndex {
                    buffer.removeAll(keepingCapacity: true)
                } else {
                    buffer = Data(buffer[lineStart..<buffer.endIndex])
                }
            }
            scanOffset = buffer.count
        }
    }

    private func handleStreamObject(_ obj: [String: Any]) {
        var nextState: [String: Any]?
        if let event = obj["event"] as? String, event == "state_changed",
           let st = obj["state"] as? [String: Any] {
            nextState = st
        } else if (obj["ok"] as? Bool) == true, let st = obj["data"] as? [String: Any],
                  st["settings"] != nil {
            nextState = st
        }

        guard let snapshotDict = nextState else { return }
        if let logsDir = snapshotDict["logs_dir"] as? String, !logsDir.isEmpty {
            AppLogger.shared.reconfigure(logsDir: logsDir)
        }
        stateLock.lock()
        latestSnapshot = snapshotDict
        stateLock.unlock()

        DispatchQueue.main.async { [weak self] in
            self?.onStateChanged?(snapshotDict)
        }
    }
}
