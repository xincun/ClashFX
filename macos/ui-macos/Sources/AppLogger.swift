import Darwin
import Foundation

final class AppLogger {
    static let shared = AppLogger()

    private let lock = NSLock()
    private let maxBytes: Int64 = 10 * 1024 * 1024 // 10 MiB
    private let maxBackups: Int = 5
    private let maxLineChars: Int = 2048

    private var logFilePath: String = ""
    private var fd: Int32 = -1
    private var currentSize: Int64 = 0
    private var throttled: [String: (lastLogged: Date, suppressed: Int)] = [:]

    private let dateFormatter: DateFormatter = {
        let df = DateFormatter()
        df.locale = Locale(identifier: "en_US_POSIX")
        df.dateFormat = "yyyy-MM-dd'T'HH:mm:ss.SSSXXX"
        return df
    }()

    private static let secretQueryRegex = try? NSRegularExpression(
        pattern: #"([?&#]secret=)[^&#\s"'<>]+"#,
        options: [.caseInsensitive]
    )
    private static let bearerRegex = try? NSRegularExpression(
        pattern: #"\bbearer\s+\S+"#,
        options: [.caseInsensitive]
    )

    private init() {}

    deinit {
        closeLocked()
    }

    static func defaultLogsDir(dataDir: String) -> String {
        let trimmed = dataDir.trimmingCharacters(in: .whitespacesAndNewlines)
        let baseDir: String
        if !trimmed.isEmpty {
            baseDir = trimmed
        } else {
            baseDir = (NSHomeDirectory() as NSString).appendingPathComponent(".config/clashfx")
        }
        return (baseDir as NSString).appendingPathComponent("logs")
    }

    static func processMemoryMB() -> Double {
        var info = mach_task_basic_info()
        var count = mach_msg_type_number_t(MemoryLayout<mach_task_basic_info>.size) / 4
        let kr: kern_return_t = withUnsafeMutablePointer(to: &info) { ptr in
            ptr.withMemoryRebound(to: integer_t.self, capacity: Int(count)) { intPtr in
                task_info(mach_task_self_, task_flavor_t(MACH_TASK_BASIC_INFO), intPtr, &count)
            }
        }
        guard kr == KERN_SUCCESS else { return -1.0 }
        return Double(info.resident_size) / (1024.0 * 1024.0)
    }

    func configure(dataDir: String) {
        reconfigure(logsDir: AppLogger.defaultLogsDir(dataDir: dataDir))
    }

    func reconfigure(logsDir: String) {
        let cleanedDir = logsDir.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !cleanedDir.isEmpty else { return }
        let targetPath = (cleanedDir as NSString).appendingPathComponent("clashfx-app.log")

        lock.lock()
        defer { lock.unlock() }
        if targetPath == logFilePath && fd >= 0 {
            return
        }
        try? FileManager.default.createDirectory(
            atPath: cleanedDir,
            withIntermediateDirectories: true,
            attributes: nil
        )
        closeLocked()
        logFilePath = targetPath
        openLocked()
    }

    var path: String {
        lock.lock()
        defer { lock.unlock() }
        return logFilePath
    }

    func log(_ component: String, _ level: String, _ message: String) {
        lock.lock()
        defer { lock.unlock() }
        writeLineLocked(component: component, level: level, message: message)
    }

    func info(_ component: String, _ message: String) {
        log(component, "INFO", message)
    }

    func warn(_ component: String, _ message: String) {
        log(component, "WARN", message)
    }

    func error(_ component: String, _ message: String) {
        log(component, "ERROR", message)
    }

    func logThrottled(key: String, interval: TimeInterval, component: String, level: String, _ message: String) {
        lock.lock()
        defer { lock.unlock() }
        let now = Date()
        if let prev = throttled[key], now.timeIntervalSince(prev.lastLogged) < interval {
            throttled[key] = (prev.lastLogged, prev.suppressed + 1)
            return
        }
        let suppressed = throttled[key]?.suppressed ?? 0
        throttled[key] = (now, 0)
        if throttled.count > 256 {
            throttled = throttled.filter { now.timeIntervalSince($0.value.lastLogged) < 300 }
        }
        let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
        writeLineLocked(component: component, level: level, message: message + suffix)
    }

    static func sanitize(_ raw: String) -> String {
        var s = raw
            .replacingOccurrences(of: "\r\n", with: " ")
            .replacingOccurrences(of: "\n", with: " ")
            .replacingOccurrences(of: "\r", with: " ")
        if let regex = secretQueryRegex {
            let range = NSRange(s.startIndex..<s.endIndex, in: s)
            s = regex.stringByReplacingMatches(in: s, options: [], range: range, withTemplate: "$1[REDACTED]")
        }
        if let regex = bearerRegex {
            let range = NSRange(s.startIndex..<s.endIndex, in: s)
            s = regex.stringByReplacingMatches(in: s, options: [], range: range, withTemplate: "Bearer [REDACTED]")
        }
        return s
    }

    static func sanitizeURL(_ url: URL?) -> String {
        guard let url else { return "<nil>" }
        return sanitize(url.absoluteString)
    }

    // MARK: - File I/O (lock held)

    private func openLocked() {
        guard !logFilePath.isEmpty else { return }
        let newFd = Darwin.open(logFilePath, O_CREAT | O_WRONLY | O_APPEND, 0o644)
        guard newFd >= 0 else { return }
        _ = Darwin.fcntl(newFd, F_SETFD, FD_CLOEXEC)
        var st = stat()
        if Darwin.fstat(newFd, &st) == 0 {
            currentSize = Int64(st.st_size)
        } else {
            currentSize = 0
        }
        fd = newFd
    }

    private func closeLocked() {
        if fd >= 0 {
            Darwin.close(fd)
            fd = -1
        }
        currentSize = 0
    }

    private func rotateLocked() {
        closeLocked()
        guard !logFilePath.isEmpty else { return }
        let fm = FileManager.default
        if maxBackups <= 0 {
            try? fm.removeItem(atPath: logFilePath)
            openLocked()
            return
        }
        let oldest = "\(logFilePath).\(maxBackups)"
        try? fm.removeItem(atPath: oldest)
        if maxBackups > 1 {
            for i in stride(from: maxBackups - 1, through: 1, by: -1) {
                let src = "\(logFilePath).\(i)"
                let dst = "\(logFilePath).\(i + 1)"
                if fm.fileExists(atPath: src) {
                    try? fm.removeItem(atPath: dst)
                    try? fm.moveItem(atPath: src, toPath: dst)
                }
            }
        }
        let firstBackup = "\(logFilePath).1"
        try? fm.removeItem(atPath: firstBackup)
        if (try? fm.moveItem(atPath: logFilePath, toPath: firstBackup)) == nil {
            let truncFd = Darwin.open(logFilePath, O_CREAT | O_WRONLY | O_TRUNC, 0o644)
            if truncFd >= 0 {
                _ = Darwin.fcntl(truncFd, F_SETFD, FD_CLOEXEC)
                fd = truncFd
                currentSize = 0
                return
            }
        }
        openLocked()
    }

    private func writeLineLocked(component: String, level: String, message: String) {
        if logFilePath.isEmpty {
            let fallbackDir = AppLogger.defaultLogsDir(dataDir: "")
            try? FileManager.default.createDirectory(atPath: fallbackDir, withIntermediateDirectories: true)
            logFilePath = (fallbackDir as NSString).appendingPathComponent("clashfx-app.log")
        }
        if fd < 0 {
            openLocked()
        }
        guard fd >= 0 else { return }

        var clean = AppLogger.sanitize(message)
        if clean.count > maxLineChars {
            clean = String(clean.prefix(maxLineChars)) + "...[truncated]"
        }
        let ts = dateFormatter.string(from: Date())
        let lvl = level.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        let comp = component.isEmpty ? "app" : component
        let line = "\(ts) [\(comp)] [\(lvl)] \(clean)\n"
        guard let data = line.data(using: .utf8) else { return }

        if maxBytes > 0 && currentSize > 0 && currentSize + Int64(data.count) > maxBytes {
            rotateLocked()
        }
        guard fd >= 0 else { return }

        data.withUnsafeBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return }
            var written = 0
            while written < data.count {
                let n = Darwin.write(fd, base.advanced(by: written), data.count - written)
                if n <= 0 {
                    if errno == EINTR { continue }
                    break
                }
                written += n
            }
            currentSize += Int64(written)
        }
    }
}
