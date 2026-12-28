import Foundation
import Darwin

struct TsBridgeStatus {
    var enabled: Bool = false
    var binaryPresent: Bool = false
    var mode: String = "off" // "off", "os_tailscale", "embedded", "missing_binary"
    var backendState: String = "Stopped"
    var tailscaleIp: String = ""
    var authUrl: String = ""
    var hostname: String = ""
    var error: String = ""

    func toJson() -> String {
        "{\"ok\":true" +
        ",\"enabled\":\(enabled ? "true" : "false")" +
        ",\"binary_present\":\(binaryPresent ? "true" : "false")" +
        ",\"mode\":\"\(jsonEscape(mode))\"" +
        ",\"backend_state\":\"\(jsonEscape(backendState))\"" +
        ",\"tailscale_ip\":\"\(jsonEscape(tailscaleIp))\"" +
        ",\"auth_url\":\"\(jsonEscape(authUrl))\"" +
        ",\"hostname\":\"\(jsonEscape(hostname))\"" +
        ",\"error\":\"\(jsonEscape(error))\"" +
        "}"
    }
}

final class TsBridgeSupervisor: @unchecked Sendable {
    static let shared = TsBridgeSupervisor()

    private let secret: String
    private let lock = NSLock()
    private var stopRequested = false
    private var enabledFlag = false
    private var workerThread: Thread?
    private var childProcess: Process?
    private var childPipe: Pipe?
    private var ctrlPort: UInt16 = 0
    private var tcpPort: UInt16 = DESK2XR_DEFAULT_TCP_PORT
    private var udpPort: UInt16 = DESK2XR_DEFAULT_UDP_PORT
    private var hostname: String = "desk2xr-mac"
    private var dataDirUrl: URL
    private var binaryPath: String?
    private var status = TsBridgeStatus()

    private init() {
        secret = ConfigStore.randomHex(bytes: 32)
        dataDirUrl = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/Desk2XRHost", isDirectory: true)
        try? FileManager.default.createDirectory(at: dataDirUrl, withIntermediateDirectories: true)
    }

    static func sanitizeHostname(_ raw: String) -> String {
        var out = ""
        var lastDash = false
        for byte in raw.utf8 {
            if (byte >= 97 && byte <= 122) || (byte >= 48 && byte <= 57) {
                out.append(Character(UnicodeScalar(byte)))
                lastDash = false
            } else if byte >= 65 && byte <= 90 {
                out.append(Character(UnicodeScalar(byte + 32)))
                lastDash = false
            } else if !lastDash && !out.isEmpty {
                out.append("-")
                lastDash = true
            }
            if out.count >= 38 { break }
        }
        while out.hasSuffix("-") { out.removeLast() }
        if out.isEmpty { out = "mac" }
        return "desk2xr-" + out
    }

    static func verifyBridgeHeadersStatic(expectedSecret: String, secretHdr: String, peerHdr: String) -> String? {
        guard expectedSecret.count >= 16, !secretHdr.isEmpty, !peerHdr.isEmpty else { return nil }
        guard constantTimeEquals(expectedSecret, secretHdr) else { return nil }
        guard isTailscaleCgnatIp(peerHdr) else { return nil }
        return peerHdr
    }

    func verifyBridgeHeaders(secretHdr: String, peerHdr: String) -> String? {
        Self.verifyBridgeHeadersStatic(expectedSecret: secret, secretHdr: secretHdr, peerHdr: peerHdr)
    }

    static func locateBinary(dataDirUrl: URL? = nil) -> String? {
        let fm = FileManager.default
        var candidates: [String] = []
        if let resUrl = Bundle.main.resourceURL {
            candidates.append(resUrl.appendingPathComponent("tsbridge/desk2xr-tsbridge").path)
        }
        let exeUrl = URL(fileURLWithPath: CommandLine.arguments.first ?? "")
        let exeDir = exeUrl.deletingLastPathComponent()
        candidates.append(exeDir.appendingPathComponent("../Resources/tsbridge/desk2xr-tsbridge").standardizedFileURL.path)
        candidates.append(exeDir.appendingPathComponent("tsbridge/desk2xr-tsbridge").path)
        if let d = dataDirUrl {
            candidates.append(d.appendingPathComponent("tsbridge/desk2xr-tsbridge").path)
        }
        for path in candidates {
            if fm.isExecutableFile(atPath: path) {
                return path
            }
        }
        return nil
    }

    func start(serverName: String, tcpPort: UInt16, udpPort: UInt16, enabled: Bool) {
        stop()
        let bin = Self.locateBinary(dataDirUrl: dataDirUrl)
        let hn = Self.sanitizeHostname(serverName)
        let osIps = getOsTailscaleIPv4Addresses()

        lock.lock()
        self.tcpPort = tcpPort
        self.udpPort = udpPort
        self.hostname = hn
        self.binaryPath = bin
        self.enabledFlag = enabled
        self.stopRequested = false
        var initial = TsBridgeStatus()
        initial.enabled = enabled
        initial.binaryPresent = (bin != nil)
        initial.hostname = hn
        if let firstOs = osIps.first {
            initial.mode = "os_tailscale"
            initial.backendState = "Running"
            initial.tailscaleIp = firstOs
        } else if !enabled {
            initial.mode = "off"
            initial.backendState = "Stopped"
        } else if bin == nil {
            initial.mode = "missing_binary"
            initial.backendState = "Stopped"
        }
        self.status = initial
        lock.unlock()

        let th = Thread { [weak self] in
            self?.supervisorLoop()
        }
        th.name = "desk2xr-tsbridge-sup"
        lock.lock()
        workerThread = th
        lock.unlock()
        th.start()
    }

    func stop() {
        lock.lock()
        stopRequested = true
        let th = workerThread
        workerThread = nil
        lock.unlock()

        stopChildProcess()
        if let th = th, th != Thread.current {
            var waited = 0
            while !th.isFinished && waited < 40 {
                Thread.sleep(forTimeInterval: 0.05)
                waited += 1
            }
        }
    }

    func setEnabled(_ enabled: Bool) {
        lock.lock()
        enabledFlag = enabled
        status.enabled = enabled
        if !enabled && status.mode != "os_tailscale" {
            status.mode = "off"
            status.backendState = "Stopped"
            status.tailscaleIp = ""
            status.authUrl = ""
            status.error = ""
        }
        lock.unlock()
    }

    func isEnabled() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return enabledFlag
    }

    func snapshot() -> TsBridgeStatus {
        lock.lock()
        defer { lock.unlock() }
        return status
    }

    func activeTailscaleIp() -> String {
        lock.lock()
        defer { lock.unlock() }
        if status.backendState == "Running" && isTailscaleCgnatIp(status.tailscaleIp) {
            return status.tailscaleIp
        }
        return ""
    }

    func statusJson() -> String {
        snapshot().toJson()
    }

    func triggerLogin() -> (ok: Bool, authUrl: String, error: String) {
        setEnabled(true)
        var port: UInt16 = 0
        for _ in 0..<40 {
            lock.lock()
            let mode = status.mode
            let stopping = stopRequested
            port = ctrlPort
            lock.unlock()
            if mode == "os_tailscale" {
                return (true, "", "")
            }
            if mode == "missing_binary" {
                return (false, "", "tsbridge_binary_missing")
            }
            if port > 0 { break }
            if stopping { return (false, "", "stopping") }
            Thread.sleep(forTimeInterval: 0.15)
        }
        guard port > 0 else { return (false, "", "tsbridge_start_timeout") }

        let (code, body) = controlHttpRequest(port: port, method: "POST", path: "/login", timeoutSec: 13)
        guard code == 200 else {
            let err = extractJsonString(body, key: "error")
            return (false, "", err.isEmpty ? "login_http_\(code)" : err)
        }
        applySidecarStatusJson(body)
        return (true, extractJsonString(body, key: "auth_url"), "")
    }

    func triggerLogout() -> (ok: Bool, error: String) {
        lock.lock()
        let mode = status.mode
        let port = ctrlPort
        lock.unlock()
        if mode == "os_tailscale" {
            return (false, "managed_by_os_tailscale")
        }
        guard port > 0 else { return (true, "") }
        let (code, body) = controlHttpRequest(port: port, method: "POST", path: "/logout", timeoutSec: 9)
        guard code == 200 else {
            return (false, "logout_http_\(code)")
        }
        applySidecarStatusJson(body)
        return (true, "")
    }

    private func extractJsonString(_ body: String, key: String) -> String {
        guard let data = body.data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
            return ""
        }
        return (obj[key] as? String) ?? ""
    }

    private func applySidecarStatusJson(_ body: String) {
        guard let data = body.data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
            return
        }
        let bs = (obj["backend_state"] as? String) ?? ""
        let ip = (obj["tailscale_ip"] as? String) ?? ""
        let authUrl = (obj["auth_url"] as? String) ?? ""
        let hn = (obj["hostname"] as? String) ?? ""
        let err = (obj["error"] as? String) ?? ""

        lock.lock()
        if !bs.isEmpty { status.backendState = bs }
        status.tailscaleIp = ip
        status.authUrl = authUrl
        if !hn.isEmpty { status.hostname = hn }
        status.error = err
        lock.unlock()
    }

    private func controlHttpRequest(port: UInt16, method: String, path: String, timeoutSec: Int = 3) -> (Int, String) {
        let fd = Darwin.socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)
        guard fd >= 0 else { return (-1, "") }
        defer { Darwin.close(fd) }

        var tv = timeval(tv_sec: timeoutSec, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = port.bigEndian
        addr.sin_addr.s_addr = inet_addr("127.0.0.1")

        let connRc = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard connRc == 0 else { return (-1, "") }

        let req = "\(method) \(path) HTTP/1.1\r\n" +
                  "Host: 127.0.0.1:\(port)\r\n" +
                  "X-Desk2XR-TsBridge-Secret: \(secret)\r\n" +
                  "Content-Length: 0\r\n" +
                  "Connection: close\r\n\r\n"
        if let reqData = req.data(using: .utf8) {
            let sent = reqData.withUnsafeBytes { ptr in
                Darwin.send(fd, ptr.baseAddress, ptr.count, 0)
            }
            if sent <= 0 { return (-1, "") }
        }

        var rawData = Data()
        var buf = [UInt8](repeating: 0, count: 2048)
        while rawData.count < 65536 {
            let n = Darwin.recv(fd, &buf, buf.count, 0)
            if n <= 0 { break }
            rawData.append(buf, count: n)
        }
        guard let rawStr = String(data: rawData, encoding: .utf8),
              let hdrRange = rawStr.range(of: "\r\n\r\n") else {
            return (-1, "")
        }
        let firstLine = rawStr[..<hdrRange.lowerBound].split(separator: "\r\n", maxSplits: 1).first ?? ""
        let parts = firstLine.split(separator: " ")
        guard parts.count >= 2, let code = Int(parts[1]) else { return (-1, "") }
        let body = String(rawStr[hdrRange.upperBound...])
        return (code, body)
    }

    private func startChildProcess() -> Bool {
        stopChildProcess()
        lock.lock()
        let bin = binaryPath
        let hn = hostname
        let tp = tcpPort
        let up = udpPort
        let dd = dataDirUrl
        let sec = secret
        lock.unlock()
        guard let binPath = bin else { return false }

        let stateDir = dd.appendingPathComponent("tsnet-state", isDirectory: true)
        try? FileManager.default.createDirectory(at: stateDir, withIntermediateDirectories: true)

        let pipe = Pipe()
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: binPath)
        proc.arguments = [
            "--state-dir", stateDir.path,
            "--hostname", hn,
            "--target-tcp", String(tp),
            "--target-udp", String(up),
            "--parent-pid", String(getpid()),
        ]
        var env = ProcessInfo.processInfo.environment
        env["DESK2XR_TSBRIDGE_SECRET"] = sec
        proc.environment = env
        proc.standardOutput = pipe
        proc.standardError = pipe
        proc.standardInput = FileHandle.nullDevice

        do {
            try proc.run()
        } catch {
            HostLogger.shared.warn("[tsbridge] Process.run failed: \(error.localizedDescription)")
            lock.lock()
            status.error = "spawn_failed"
            lock.unlock()
            return false
        }

        let readFd = pipe.fileHandleForReading.fileDescriptor
        let deadline = Date().addingTimeInterval(8.0)
        var lineBuf = ""
        var parsedPort: UInt16 = 0
        var tmp = [UInt8](repeating: 0, count: 256)

        while Date() < deadline {
            lock.lock()
            let stopping = stopRequested
            lock.unlock()
            if stopping { break }

            var pfd = pollfd(fd: readFd, events: Int16(POLLIN), revents: 0)
            let pr = poll(&pfd, 1, 100)
            if pr > 0 && (pfd.revents & Int16(POLLIN)) != 0 {
                let n = Darwin.read(readFd, &tmp, tmp.count)
                if n > 0 {
                    lineBuf += String(decoding: tmp[0..<n], as: UTF8.self)
                    if let r = lineBuf.range(of: "DESK2XR_TSBRIDGE_CTRL_PORT=") {
                        let tail = lineBuf[r.upperBound...]
                        let digits = tail.prefix { $0.isNumber }
                        if let p = UInt16(digits), p > 0 {
                            parsedPort = p
                            break
                        }
                    }
                } else {
                    break
                }
            } else if !proc.isRunning {
                break
            }
        }

        // Drain pipe asynchronously so child never blocks writing logs to stdout/stderr.
        pipe.fileHandleForReading.readabilityHandler = { fh in
            if fh.availableData.isEmpty {
                fh.readabilityHandler = nil
            }
        }

        if parsedPort == 0 {
            if proc.isRunning { proc.terminate() }
            pipe.fileHandleForReading.readabilityHandler = nil
            HostLogger.shared.warn("[tsbridge] sidecar did not report control port; output=\(lineBuf.prefix(200))")
            lock.lock()
            status.error = "ctrl_port_timeout"
            lock.unlock()
            return false
        }

        lock.lock()
        childProcess = proc
        childPipe = pipe
        ctrlPort = parsedPort
        status.mode = "embedded"
        status.backendState = "Starting"
        status.error = ""
        lock.unlock()
        HostLogger.shared.info("[tsbridge] Started sidecar (pid=\(proc.processIdentifier) ctrl_port=\(parsedPort))")
        return true
    }

    private func stopChildProcess() {
        lock.lock()
        let proc = childProcess
        let p = childPipe
        let port = ctrlPort
        childProcess = nil
        childPipe = nil
        ctrlPort = 0
        lock.unlock()

        p?.fileHandleForReading.readabilityHandler = nil

        if port > 0 {
            _ = controlHttpRequest(port: port, method: "POST", path: "/shutdown", timeoutSec: 1)
        }
        if let proc = proc {
            var waited = 0
            while proc.isRunning && waited < 12 {
                Thread.sleep(forTimeInterval: 0.1)
                waited += 1
            }
            if proc.isRunning {
                proc.terminate()
                Thread.sleep(forTimeInterval: 0.3)
            }
            HostLogger.shared.info("[tsbridge] Sidecar stopped")
        }
    }

    private func supervisorLoop() {
        var backoffSec = 1
        var nextRetry = Date.distantPast

        while true {
            lock.lock()
            let stopping = stopRequested
            lock.unlock()
            if stopping { break }

            let osIps = getOsTailscaleIPv4Addresses()
            if let osIp = osIps.first {
                stopChildProcess()
                lock.lock()
                status.mode = "os_tailscale"
                status.backendState = "Running"
                status.tailscaleIp = osIp
                status.authUrl = ""
                status.error = ""
                lock.unlock()
                backoffSec = 1
                Thread.sleep(forTimeInterval: 2.0)
                continue
            }

            lock.lock()
            let en = enabledFlag
            lock.unlock()
            if !en {
                stopChildProcess()
                lock.lock()
                status.mode = "off"
                status.backendState = "Stopped"
                status.tailscaleIp = ""
                status.authUrl = ""
                status.error = ""
                lock.unlock()
                backoffSec = 1
                Thread.sleep(forTimeInterval: 1.0)
                continue
            }

            lock.lock()
            var bin = binaryPath
            let dd = dataDirUrl
            lock.unlock()
            if bin == nil {
                bin = Self.locateBinary(dataDirUrl: dd)
                lock.lock()
                binaryPath = bin
                status.binaryPresent = (bin != nil)
                if bin == nil {
                    status.mode = "missing_binary"
                    status.backendState = "Stopped"
                    status.error = "tsbridge_binary_missing"
                }
                lock.unlock()
                if bin == nil {
                    Thread.sleep(forTimeInterval: 3.0)
                    continue
                }
            }

            lock.lock()
            let proc = childProcess
            let port = ctrlPort
            lock.unlock()

            let alive = (proc?.isRunning == true)
            if !alive {
                if proc != nil {
                    stopChildProcess()
                }
                if Date() >= nextRetry {
                    if startChildProcess() {
                        backoffSec = 1
                    } else {
                        nextRetry = Date().addingTimeInterval(TimeInterval(backoffSec))
                        backoffSec = min(backoffSec * 2, 15)
                    }
                }
                Thread.sleep(forTimeInterval: 1.0)
                continue
            }

            if port > 0 {
                let (code, body) = controlHttpRequest(port: port, method: "GET", path: "/status", timeoutSec: 2)
                if code == 200 {
                    applySidecarStatusJson(body)
                }
            }
            Thread.sleep(forTimeInterval: 1.5)
        }
    }
}
