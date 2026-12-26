import CryptoKit
import Darwin
import Foundation

let DESK2XR_RELEASES_API_URL =
    "https://api.github.com/repos/Torch-Katsuragi/desk2xr/releases/latest"
let DESK2XR_RELEASES_HTML_URL =
    "https://github.com/Torch-Katsuragi/desk2xr/releases/latest"
let DESK2XR_TRUSTED_DL_PREFIX =
    "https://github.com/Torch-Katsuragi/desk2xr/releases/download/"

struct HostUpdateSnapshot {
    var currentVersion: String = DESK2XR_HOST_VERSION
    var latestVersion: String = DESK2XR_HOST_VERSION
    var updateAvailable: Bool = false
    var manualUpdateRequired: Bool = false
    var state: String = "idle"
    var progress: Int = 0
    var error: String = ""
    var releaseUrl: String = DESK2XR_RELEASES_HTML_URL
    var hostArch: String = HostUpdater.currentArch()
    var assetName: String = ""
    var downloadUrl: String = ""
    var expectedSha256: String = ""
    var expectedSize: UInt64 = 0

    func toJsonFields() -> String {
        return "\"version\":\"\(jsonEscape(currentVersion))\"," +
               "\"update_available\":\(updateAvailable ? "true" : "false")," +
               "\"manual_update_required\":\(manualUpdateRequired ? "true" : "false")," +
               "\"latest_version\":\"\(jsonEscape(latestVersion))\"," +
               "\"state\":\"\(jsonEscape(state))\"," +
               "\"progress\":\(progress)," +
               "\"error\":\"\(jsonEscape(error))\"," +
               "\"update_state\":\"\(jsonEscape(state))\"," +
               "\"update_progress\":\(progress)," +
               "\"update_error\":\"\(jsonEscape(error))\"," +
               "\"host_arch\":\"\(jsonEscape(hostArch))\""
    }
}

private struct ProcessResult {
    let exitCode: Int32
    let stdout: Data
    let stderr: Data

    var stdoutString: String { String(decoding: stdout, as: UTF8.self) }
    var stderrString: String { String(decoding: stderr, as: UTF8.self) }
}

private final class DataBox: @unchecked Sendable {
    var data = Data()
}

private func runSubprocess(_ exePath: String, _ args: [String], timeoutSec: Double = 60.0) -> ProcessResult {
    let proc = Process()
    proc.executableURL = URL(fileURLWithPath: exePath)
    proc.arguments = args
    let outPipe = Pipe()
    let errPipe = Pipe()
    proc.standardOutput = outPipe
    proc.standardError = errPipe
    proc.standardInput = FileHandle.nullDevice

    do {
        try proc.run()
    } catch {
        return ProcessResult(exitCode: -1, stdout: Data(), stderr: Data(error.localizedDescription.utf8))
    }

    let outBox = DataBox()
    let errBox = DataBox()
    let grp = DispatchGroup()
    grp.enter()
    DispatchQueue.global(qos: .utility).async {
        outBox.data = outPipe.fileHandleForReading.readDataToEndOfFile()
        grp.leave()
    }
    grp.enter()
    DispatchQueue.global(qos: .utility).async {
        errBox.data = errPipe.fileHandleForReading.readDataToEndOfFile()
        grp.leave()
    }

    let exited = DispatchSemaphore(value: 0)
    proc.terminationHandler = { _ in exited.signal() }
    if exited.wait(timeout: .now() + timeoutSec) == .timedOut {
        proc.terminate()
        _ = exited.wait(timeout: .now() + 2.0)
        if proc.isRunning {
            kill(proc.processIdentifier, SIGKILL)
        }
        _ = grp.wait(timeout: .now() + 1.0)
        return ProcessResult(exitCode: -2, stdout: outBox.data, stderr: Data("timeout".utf8))
    }
    _ = grp.wait(timeout: .now() + 5.0)
    return ProcessResult(exitCode: proc.terminationStatus, stdout: outBox.data, stderr: errBox.data)
}

private final class HttpsOnlyDataDelegate: NSObject, URLSessionTaskDelegate, @unchecked Sendable {
    func urlSession(
        _ session: URLSession,
        task: URLSessionTask,
        willPerformHTTPRedirection response: HTTPURLResponse,
        newRequest request: URLRequest,
        completionHandler: @escaping (URLRequest?) -> Void
    ) {
        if request.url?.scheme?.lowercased() == "https" {
            completionHandler(request)
        } else {
            completionHandler(nil)
        }
    }
}

private final class HttpsOnlyDownloadDelegate: NSObject, URLSessionDownloadDelegate, @unchecked Sendable {
    private let destUrl: URL
    private let expectedSizeHint: UInt64
    private let onProgress: (Int) -> Void
    private let doneSem = DispatchSemaphore(value: 0)
    private let lock = NSLock()
    private var lastPct: Int = -1
    private var finishedError: String?
    private var httpStatus: Int = 0
    private var movedOk = false

    init(destUrl: URL, expectedSizeHint: UInt64, onProgress: @escaping (Int) -> Void) {
        self.destUrl = destUrl
        self.expectedSizeHint = expectedSizeHint
        self.onProgress = onProgress
    }

    func wait(timeoutSec: Double) -> (ok: Bool, error: String) {
        let res = doneSem.wait(timeout: .now() + timeoutSec)
        lock.lock()
        defer { lock.unlock() }
        if res == .timedOut {
            return (false, "download_timeout")
        }
        if let err = finishedError {
            return (false, err)
        }
        if httpStatus < 200 || httpStatus >= 300 {
            return (false, httpStatus > 0 ? "http_\(httpStatus)" : "download_failed")
        }
        if !movedOk {
            return (false, "save_failed")
        }
        return (true, "")
    }

    func urlSession(
        _ session: URLSession,
        task: URLSessionTask,
        willPerformHTTPRedirection response: HTTPURLResponse,
        newRequest request: URLRequest,
        completionHandler: @escaping (URLRequest?) -> Void
    ) {
        if request.url?.scheme?.lowercased() == "https" {
            completionHandler(request)
        } else {
            lock.lock()
            finishedError = "insecure_redirect_blocked"
            lock.unlock()
            completionHandler(nil)
        }
    }

    func urlSession(
        _ session: URLSession,
        downloadTask: URLSessionDownloadTask,
        didWriteData bytesWritten: Int64,
        totalBytesWritten: Int64,
        totalBytesExpectedToWrite: Int64
    ) {
        let total = totalBytesExpectedToWrite > 0 ? UInt64(totalBytesExpectedToWrite) : expectedSizeHint
        guard total > 0 else { return }
        let pct = Int(min(99, (UInt64(max(0, totalBytesWritten)) * 100) / total))
        lock.lock()
        let changed = (pct != lastPct)
        if changed { lastPct = pct }
        lock.unlock()
        if changed {
            onProgress(pct)
        }
    }

    func urlSession(_ session: URLSession, downloadTask: URLSessionDownloadTask, didFinishDownloadingTo location: URL) {
        let status = (downloadTask.response as? HTTPURLResponse)?.statusCode ?? 0
        var moveErr: String?
        var ok = false
        if status >= 200 && status < 300 {
            let fm = FileManager.default
            try? fm.removeItem(at: destUrl)
            do {
                try fm.moveItem(at: location, to: destUrl)
                ok = true
            } catch {
                moveErr = "save_failed"
            }
        }
        lock.lock()
        httpStatus = status
        movedOk = ok
        if let e = moveErr { finishedError = e }
        lock.unlock()
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
        let status = (task.response as? HTTPURLResponse)?.statusCode ?? 0
        lock.lock()
        if httpStatus == 0 { httpStatus = status }
        if let err = error, finishedError == nil {
            finishedError = err.localizedDescription
        }
        lock.unlock()
        doneSem.signal()
    }
}

final class HostUpdater: @unchecked Sendable {
    static let shared = HostUpdater()

    static let postUpdateAdhocFlagUrl: URL = FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent("Library/Application Support/Desk2XRHost/post_update_from_adhoc.flag")

    private let lock = NSLock()
    private var state = HostUpdateSnapshot()
    private var bgTimer: DispatchSourceTimer?
    private var checkInFlight = false
    private var applyInFlight = false
    private var running = false

    var customPortArg: UInt16 = DESK2XR_DEFAULT_TCP_PORT
    var onStateChanged: (() -> Void)?
    var onRequestShutdownForUpdate: (() -> Void)?

    static func currentArch() -> String {
        #if arch(arm64)
        return "arm64"
        #else
        return "x86_64"
        #endif
    }

    static func currentBundlePath() -> String {
        Bundle.main.bundleURL.standardizedFileURL.path
    }

    static func updateCacheDir() -> URL {
        let dir = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Caches/Desk2XRHost/update", isDirectory: true)
        try? FileManager.default.createDirectory(
            at: dir,
            withIntermediateDirectories: true,
            attributes: [.posixPermissions: 0o700]
        )
        return dir
    }

    func snapshot() -> HostUpdateSnapshot {
        lock.lock()
        defer { lock.unlock() }
        return state
    }

    private func notifyStateChanged() {
        onStateChanged?()
    }

    private static func isActiveInstallState(_ s: String) -> Bool {
        s == "downloading" || s == "verifying" || s == "installing"
    }

    static func stripPrefix(_ v: String) -> String {
        let s = v.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.hasPrefix("v") || s.hasPrefix("V") {
            return String(s.dropFirst())
        }
        return s
    }

    static func isNewer(_ candidate: String, than current: String) -> Bool {
        let a = stripPrefix(candidate).split(separator: ".").map { Int($0.prefix(while: { $0.isNumber })) ?? 0 }
        let b = stripPrefix(current).split(separator: ".").map { Int($0.prefix(while: { $0.isNumber })) ?? 0 }
        if a.isEmpty { return false }
        let n = max(a.count, b.count)
        for i in 0..<n {
            let va = i < a.count ? a[i] : 0
            let vb = i < b.count ? b[i] : 0
            if va != vb { return va > vb }
        }
        return false
    }

    static func normalizeSha256Digest(_ raw: String) -> String {
        var d = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if d.lowercased().hasPrefix("sha256:") {
            d = String(d.dropFirst(7))
        }
        guard d.count == 64 else { return "" }
        for ch in d {
            if !ch.isHexDigit { return "" }
        }
        return d.lowercased()
    }

    static func sha256Hex(data: Data) -> String {
        let digest = SHA256.hash(data: data)
        return digest.map { String(format: "%02x", $0) }.joined()
    }

    static func sha256Hex(fileUrl: URL) -> String? {
        guard let fh = try? FileHandle(forReadingFrom: fileUrl) else { return nil }
        defer { try? fh.close() }
        var hasher = SHA256()
        while true {
            let chunk = autoreleasepool { () -> Data in
                (try? fh.read(upToCount: 65536)) ?? Data()
            }
            if chunk.isEmpty { break }
            hasher.update(data: chunk)
        }
        let digest = hasher.finalize()
        return digest.map { String(format: "%02x", $0) }.joined()
    }

    static func isEligibleBundlePath(_ path: String) -> Bool {
        let std = (path as NSString).standardizingPath
        guard std.hasSuffix(".app") else { return false }
        if std.hasPrefix("/Volumes/") { return false }
        if std.contains("/AppTranslocation/") { return false }
        return true
    }

    static func canSelfUpdateBundlePath(_ path: String, requireExecutable: Bool = true) -> Bool {
        guard isEligibleBundlePath(path) else { return false }
        if requireExecutable {
            let exe = (path as NSString).appendingPathComponent("Contents/MacOS/Desk2XRHost")
            return FileManager.default.isExecutableFile(atPath: exe)
        }
        return true
    }

    static func parseCodesignInfo(_ stderrText: String) -> (isAdHoc: Bool, authority: String) {
        var isAdHoc = false
        var authority = ""
        for rawLine in stderrText.split(separator: "\n", omittingEmptySubsequences: true) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line == "Signature=adhoc" || line.contains("flags=0x2(adhoc)") {
                isAdHoc = true
            } else if authority.isEmpty && line.hasPrefix("Authority=") {
                authority = String(line.dropFirst("Authority=".count)).trimmingCharacters(in: .whitespaces)
            }
        }
        return (isAdHoc, authority)
    }

    static func parseIdentitySha1(from findIdentityOutput: String, matchingAuthority authority: String) -> String? {
        guard !authority.isEmpty else { return nil }
        let targetQuoted = "\"\(authority)\""
        for rawLine in findIdentityOutput.split(separator: "\n", omittingEmptySubsequences: true) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            guard line.contains(targetQuoted) else { continue }
            let tokens = line.split(separator: " ")
            for tok in tokens {
                if tok.count == 40 && tok.allSatisfy({ $0.isHexDigit }) {
                    return String(tok).uppercased()
                }
            }
        }
        return nil
    }

    static func parseReleaseJson(
        _ data: Data,
        currentVersion: String = DESK2XR_HOST_VERSION,
        hostArch: String = currentArch(),
        canSelfUpdate: Bool = canSelfUpdateBundlePath(currentBundlePath())
    ) -> HostUpdateSnapshot? {
        guard let obj = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
              let tag = obj["tag_name"] as? String else {
            return nil
        }

        let latest = stripPrefix(tag)
        guard !latest.isEmpty else { return nil }

        var snap = HostUpdateSnapshot()
        snap.currentVersion = currentVersion
        snap.latestVersion = latest
        snap.hostArch = hostArch
        if let htmlUrl = obj["html_url"] as? String, htmlUrl.hasPrefix("https://") {
            snap.releaseUrl = htmlUrl
        }

        let bodyLower = ((obj["body"] as? String) ?? "").lowercased()
        let manualMarker = bodyLower.contains("desk2xr-manual-update-only") ||
                           bodyLower.contains("desk2xr-requires-full-setup")

        let expectedPrefix = "Desk2XRHost-macOS-v"
        let expectedSuffix = "-\(hostArch).dmg"
        if let assets = obj["assets"] as? [[String: Any]] {
            for asset in assets {
                guard let name = asset["name"] as? String,
                      let dlUrl = asset["browser_download_url"] as? String else { continue }
                if name.hasPrefix(expectedPrefix) && name.hasSuffix(expectedSuffix) &&
                   dlUrl.hasPrefix(DESK2XR_TRUSTED_DL_PREFIX) {
                    snap.assetName = name
                    snap.downloadUrl = dlUrl
                    snap.expectedSha256 = normalizeSha256Digest((asset["digest"] as? String) ?? "")
                    if let sz = asset["size"] as? NSNumber {
                        snap.expectedSize = sz.uint64Value
                    }
                    break
                }
            }
        }

        if isNewer(latest, than: currentVersion) {
            snap.updateAvailable = true
            snap.manualUpdateRequired = manualMarker || !canSelfUpdate ||
                                        snap.downloadUrl.isEmpty || snap.expectedSha256.isEmpty
            snap.state = "available"
        } else {
            snap.updateAvailable = false
            snap.manualUpdateRequired = false
            snap.state = "idle"
        }
        snap.error = ""
        snap.progress = 0
        return snap
    }

    func startBackgroundChecker() {
        lock.lock()
        if running {
            lock.unlock()
            return
        }
        running = true
        let timer = DispatchSource.makeTimerSource(queue: DispatchQueue.global(qos: .utility))
        timer.schedule(deadline: .now() + 3.0, repeating: .seconds(6 * 3600))
        timer.setEventHandler { [weak self] in
            self?.performCheckOnce(isBackground: true, timeoutSec: 6.0)
        }
        bgTimer = timer
        lock.unlock()
        timer.resume()
    }

    func stop() {
        lock.lock()
        running = false
        let t = bgTimer
        bgTimer = nil
        lock.unlock()
        t?.cancel()
    }

    func checkAsync() {
        DispatchQueue.global(qos: .utility).async {
            self.performCheckOnce(isBackground: true, timeoutSec: 5.0)
        }
    }

    @discardableResult
    func checkBlocking(timeoutSec: Double = 4.5) -> HostUpdateSnapshot {
        performCheckOnce(isBackground: false, timeoutSec: timeoutSec)
        return snapshot()
    }

    private func fetchReleasesLatest(timeoutSec: Double) -> (data: Data?, status: Int, error: String) {
        guard let url = URL(string: DESK2XR_RELEASES_API_URL) else {
            return (nil, 0, "invalid_url")
        }
        var req = URLRequest(url: url, timeoutInterval: timeoutSec)
        req.setValue("Desk2XR-macOS-Host/\(DESK2XR_HOST_VERSION)", forHTTPHeaderField: "User-Agent")
        req.setValue("application/vnd.github+json", forHTTPHeaderField: "Accept")
        req.setValue("2022-11-28", forHTTPHeaderField: "X-GitHub-Api-Version")

        let cfg = URLSessionConfiguration.ephemeral
        cfg.timeoutIntervalForRequest = timeoutSec
        cfg.timeoutIntervalForResource = timeoutSec + 1.0
        let del = HttpsOnlyDataDelegate()
        let session = URLSession(configuration: cfg, delegate: del, delegateQueue: nil)
        defer { session.finishTasksAndInvalidate() }

        let sem = DispatchSemaphore(value: 0)
        var resultData: Data?
        var resultErr: Error?
        var statusCode = 0

        let task = session.dataTask(with: req) { data, resp, err in
            resultData = data
            resultErr = err
            statusCode = (resp as? HTTPURLResponse)?.statusCode ?? 0
            sem.signal()
        }
        task.resume()
        if sem.wait(timeout: .now() + timeoutSec + 1.0) == .timedOut {
            task.cancel()
            return (nil, 0, "timeout")
        }
        if let err = resultErr {
            return (nil, statusCode, err.localizedDescription)
        }
        return (resultData, statusCode, "")
    }

    private func performCheckOnce(isBackground: Bool, timeoutSec: Double) {
        lock.lock()
        if checkInFlight || Self.isActiveInstallState(state.state) {
            lock.unlock()
            return
        }
        checkInFlight = true
        let prev = state
        if !isBackground {
            state.state = "checking"
            state.error = ""
        }
        lock.unlock()
        if !isBackground { notifyStateChanged() }

        let fetched = fetchReleasesLatest(timeoutSec: timeoutSec)

        lock.lock()
        defer {
            checkInFlight = false
            lock.unlock()
        }
        if Self.isActiveInstallState(state.state) {
            return
        }
        guard fetched.error.isEmpty, fetched.status == 200, let data = fetched.data,
              let parsed = Self.parseReleaseJson(data) else {
            if isBackground {
                state = prev
                HostLogger.shared.warn("[updater] Background check failed: status=\(fetched.status) err=\(fetched.error)")
            } else {
                state.state = prev.updateAvailable ? "available" : "idle"
                state.error = !fetched.error.isEmpty ? fetched.error : "http_\(fetched.status)"
            }
            notifyStateChanged()
            return
        }
        state = parsed
        HostLogger.shared.info("[updater] Checked: current=\(state.currentVersion) latest=\(state.latestVersion) update=\(state.updateAvailable) manual=\(state.manualUpdateRequired)")
        notifyStateChanged()
    }

    @discardableResult
    func startApplyUpdateAsync() -> Bool {
        var jobSnap: HostUpdateSnapshot
        var needsRefresh = false

        lock.lock()
        if applyInFlight || Self.isActiveInstallState(state.state) {
            lock.unlock()
            return true
        }
        if state.manualUpdateRequired {
            state.error = "manual_update_required"
            lock.unlock()
            return false
        }
        if !Self.canSelfUpdateBundlePath(Self.currentBundlePath()) {
            state.manualUpdateRequired = true
            state.error = "manual_update_required"
            lock.unlock()
            return false
        }
        applyInFlight = true
        needsRefresh = !state.updateAvailable || state.downloadUrl.isEmpty || state.expectedSha256.isEmpty ||
                       state.state == "checking" || state.state == "error"
        state.state = "downloading"
        state.progress = 0
        state.error = ""
        jobSnap = state
        lock.unlock()
        notifyStateChanged()

        DispatchQueue.global(qos: .userInitiated).async {
            defer {
                self.lock.lock()
                self.applyInFlight = false
                self.lock.unlock()
                self.notifyStateChanged()
            }
            if needsRefresh {
                let fetched = self.fetchReleasesLatest(timeoutSec: 8.0)
                guard fetched.error.isEmpty, fetched.status == 200, let data = fetched.data,
                      let parsed = Self.parseReleaseJson(data) else {
                    self.failUpdate("release_check_failed")
                    return
                }
                self.lock.lock()
                self.state = parsed
                if !parsed.updateAvailable {
                    self.state.state = "idle"
                    self.state.error = ""
                    self.lock.unlock()
                    return
                }
                if parsed.manualUpdateRequired || parsed.downloadUrl.isEmpty || parsed.expectedSha256.isEmpty {
                    self.state.manualUpdateRequired = true
                    self.state.state = "available"
                    self.state.error = "manual_update_required"
                    self.lock.unlock()
                    return
                }
                self.state.state = "downloading"
                self.state.progress = 0
                self.state.error = ""
                jobSnap = self.state
                self.lock.unlock()
                self.notifyStateChanged()
            }
            self.runDownloadAndInstall(job: jobSnap)
        }
        return true
    }

    private func setPhase(_ phase: String, progress: Int? = nil, error: String? = nil) {
        lock.lock()
        state.state = phase
        if let p = progress { state.progress = p }
        if let e = error { state.error = e }
        lock.unlock()
        notifyStateChanged()
    }

    private func failUpdate(_ errCode: String) {
        HostLogger.shared.err("[updater] Update failed: \(errCode)")
        setPhase("error", error: errCode)
    }

    private func downloadFile(urlStr: String, destUrl: URL, expectedSize: UInt64, updateProgress: Bool) -> (ok: Bool, error: String) {
        guard urlStr.hasPrefix(DESK2XR_TRUSTED_DL_PREFIX), let url = URL(string: urlStr) else {
            return (false, "untrusted_download_url")
        }
        let cfg = URLSessionConfiguration.ephemeral
        cfg.timeoutIntervalForRequest = 30.0
        cfg.timeoutIntervalForResource = 180.0
        let del = HttpsOnlyDownloadDelegate(destUrl: destUrl, expectedSizeHint: expectedSize) { [weak self] pct in
            guard updateProgress, let self else { return }
            self.lock.lock()
            if self.state.state == "downloading" && self.state.progress != pct {
                self.state.progress = pct
            }
            self.lock.unlock()
            self.notifyStateChanged()
        }
        let session = URLSession(configuration: cfg, delegate: del, delegateQueue: nil)
        defer { session.finishTasksAndInvalidate() }
        var req = URLRequest(url: url, timeoutInterval: 30.0)
        req.setValue("Desk2XR-macOS-Host/\(DESK2XR_HOST_VERSION)", forHTTPHeaderField: "User-Agent")
        let task = session.downloadTask(with: req)
        task.resume()
        return del.wait(timeoutSec: 185.0)
    }

    private func mountDmg(path: String) -> String? {
        let res = runSubprocess("/usr/bin/hdiutil", ["attach", "-nobrowse", "-readonly", "-noautoopen", "-plist", path], timeoutSec: 45.0)
        guard res.exitCode == 0,
              let plist = try? PropertyListSerialization.propertyList(from: res.stdout, format: nil) as? [String: Any],
              let entities = plist["system-entities"] as? [[String: Any]] else {
            HostLogger.shared.err("[updater] hdiutil attach failed rc=\(res.exitCode) err=\(res.stderrString)")
            return nil
        }
        for e in entities {
            if let mp = e["mount-point"] as? String, !mp.isEmpty {
                return mp
            }
        }
        return nil
    }

    private func detachDmg(mountPoint: String) {
        _ = runSubprocess("/usr/bin/hdiutil", ["detach", "-force", mountPoint], timeoutSec: 20.0)
    }

    private func tryResignWithLocalIdentity(currentBundlePath: String, stagedBundlePath: String) -> Bool {
        let curInfoRes = runSubprocess("/usr/bin/codesign", ["-dvv", currentBundlePath], timeoutSec: 15.0)
        let stagedInfoRes = runSubprocess("/usr/bin/codesign", ["-dvv", stagedBundlePath], timeoutSec: 15.0)
        let curSig = Self.parseCodesignInfo(curInfoRes.stderrString)
        let stagedSig = Self.parseCodesignInfo(stagedInfoRes.stderrString)

        if !stagedSig.isAdHoc {
            return true
        }
        if curSig.authority.isEmpty ||
           curSig.authority.hasPrefix("Developer ID Application:") ||
           curSig.authority.hasPrefix("Apple ") {
            return false
        }
        // Omit -v because local self-signed certs report CSSMERR_TP_NOT_TRUSTED.
        let idRes = runSubprocess("/usr/bin/security", ["find-identity", "-p", "codesigning"], timeoutSec: 15.0)
        guard let sha1 = Self.parseIdentitySha1(from: idRes.stdoutString, matchingAuthority: curSig.authority) else {
            HostLogger.shared.warn("[updater] Local signing identity '\(curSig.authority)' not found in keychain; keeping ad-hoc signature")
            return false
        }
        let signRes = runSubprocess(
            "/usr/bin/codesign",
            ["--force", "--deep", "--sign", sha1, "--identifier", "com.k-root.desk2xr.host", stagedBundlePath],
            timeoutSec: 30.0
        )
        if signRes.exitCode == 0 {
            HostLogger.shared.info("[updater] Re-signed staged bundle with local identity '\(curSig.authority)' (\(sha1.prefix(8))...)")
            return true
        }
        HostLogger.shared.warn("[updater] Local re-sign failed (rc=\(signRes.exitCode)): \(signRes.stderrString.trimmingCharacters(in: .whitespacesAndNewlines))")
        return false
    }

    private static func spawnDetachedHelper(exePath: String, args: [String]) -> Bool {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: exePath)
        proc.arguments = args
        proc.standardInput = FileHandle.nullDevice
        proc.standardOutput = FileHandle.nullDevice
        proc.standardError = FileHandle.nullDevice
        do {
            try proc.run()
            return true
        } catch {
            HostLogger.shared.err("[updater] Failed to spawn helper: \(error.localizedDescription)")
            return false
        }
    }

    private func runDownloadAndInstall(job initialJob: HostUpdateSnapshot) {
        var job = initialJob
        let fm = FileManager.default
        let cacheDir = Self.updateCacheDir()
        let dmgName = job.assetName.isEmpty ? "Desk2XRHost-macOS-v\(job.latestVersion)-\(job.hostArch).dmg" : job.assetName
        let partUrl = cacheDir.appendingPathComponent(dmgName + ".part")
        let dmgUrl = cacheDir.appendingPathComponent(dmgName)
        let stagedUrl = cacheDir.appendingPathComponent("Desk2XRHost.app.staged")

        try? fm.removeItem(at: partUrl)
        try? fm.removeItem(at: dmgUrl)
        try? fm.removeItem(at: stagedUrl)

        let dl = downloadFile(urlStr: job.downloadUrl, destUrl: partUrl, expectedSize: job.expectedSize, updateProgress: true)
        if !dl.ok {
            try? fm.removeItem(at: partUrl)
            failUpdate(dl.error)
            return
        }

        setPhase("verifying", progress: 100)

        var actualHash = Self.sha256Hex(fileUrl: partUrl) ?? ""
        if actualHash.isEmpty || actualHash != job.expectedSha256 {
            var recovered = false
            let fetched = fetchReleasesLatest(timeoutSec: 8.0)
            if fetched.error.isEmpty, fetched.status == 200, let data = fetched.data,
               let fresh = Self.parseReleaseJson(data), !fresh.expectedSha256.isEmpty {
                if !actualHash.isEmpty && actualHash == fresh.expectedSha256 {
                    job.expectedSha256 = fresh.expectedSha256
                    recovered = true
                } else if fresh.expectedSha256 != job.expectedSha256 && !fresh.downloadUrl.isEmpty {
                    let retry = downloadFile(urlStr: fresh.downloadUrl, destUrl: partUrl, expectedSize: fresh.expectedSize, updateProgress: false)
                    if retry.ok {
                        let retryHash = Self.sha256Hex(fileUrl: partUrl) ?? ""
                        if !retryHash.isEmpty && retryHash == fresh.expectedSha256 {
                            job = fresh
                            actualHash = retryHash
                            recovered = true
                        }
                    }
                }
            }
            if !recovered {
                try? fm.removeItem(at: partUrl)
                failUpdate("sha256_mismatch")
                return
            }
        }

        do {
            try fm.moveItem(at: partUrl, to: dmgUrl)
        } catch {
            try? fm.removeItem(at: partUrl)
            failUpdate("move_dmg_failed")
            return
        }

        guard let mountPoint = mountDmg(path: dmgUrl.path) else {
            try? fm.removeItem(at: dmgUrl)
            failUpdate("dmg_mount_failed")
            return
        }

        var detached = false
        defer {
            if !detached { detachDmg(mountPoint: mountPoint) }
        }

        let mountedAppUrl = URL(fileURLWithPath: mountPoint).appendingPathComponent("Desk2XRHost.app")
        let plistUrl = mountedAppUrl.appendingPathComponent("Contents/Info.plist")
        let mountedExeUrl = mountedAppUrl.appendingPathComponent("Contents/MacOS/Desk2XRHost")
        guard let plistData = try? Data(contentsOf: plistUrl),
              let plist = (try? PropertyListSerialization.propertyList(from: plistData, format: nil)) as? [String: Any],
              (plist["CFBundleIdentifier"] as? String) == "com.k-root.desk2xr.host",
              fm.isExecutableFile(atPath: mountedExeUrl.path) else {
            try? fm.removeItem(at: dmgUrl)
            failUpdate("invalid_app_bundle")
            return
        }

        let dittoRes = runSubprocess("/usr/bin/ditto", [mountedAppUrl.path, stagedUrl.path], timeoutSec: 45.0)
        detachDmg(mountPoint: mountPoint)
        detached = true
        try? fm.removeItem(at: dmgUrl)

        guard dittoRes.exitCode == 0 else {
            try? fm.removeItem(at: stagedUrl)
            failUpdate("stage_copy_failed")
            return
        }

        _ = runSubprocess("/usr/bin/xattr", ["-dr", "com.apple.quarantine", stagedUrl.path], timeoutSec: 15.0)

        let verifyRes = runSubprocess("/usr/bin/codesign", ["--verify", "--deep", "--strict", stagedUrl.path], timeoutSec: 20.0)
        guard verifyRes.exitCode == 0 else {
            HostLogger.shared.err("[updater] codesign verify failed: \(verifyRes.stderrString)")
            try? fm.removeItem(at: stagedUrl)
            failUpdate("codesign_verify_failed")
            return
        }

        let targetPath = Self.currentBundlePath()
        _ = tryResignWithLocalIdentity(currentBundlePath: targetPath, stagedBundlePath: stagedUrl.path)

        let finalSig = Self.parseCodesignInfo(runSubprocess("/usr/bin/codesign", ["-dvv", stagedUrl.path], timeoutSec: 15.0).stderrString)
        let flagUrl = Self.postUpdateAdhocFlagUrl
        if finalSig.isAdHoc {
            try? fm.createDirectory(at: flagUrl.deletingLastPathComponent(), withIntermediateDirectories: true)
            try? Data("1".utf8).write(to: flagUrl, options: .atomic)
        } else {
            try? fm.removeItem(at: flagUrl)
        }

        setPhase("installing", progress: 100)

        let targetParent = (targetPath as NSString).deletingLastPathComponent
        let helperExeUrl = cacheDir.appendingPathComponent("desk2xr-updater-helper")
        // Copy current known-good executable so --apply-update-helper always matches our flags
        // regardless of the target release binary's CLI support.
        guard let currentExeUrl = Bundle.main.executableURL else {
            try? fm.removeItem(at: stagedUrl)
            failUpdate("prepare_helper_failed")
            return
        }
        do {
            try? fm.removeItem(at: helperExeUrl)
            try fm.copyItem(at: currentExeUrl, to: helperExeUrl)
            try fm.setAttributes([.posixPermissions: 0o755], ofItemAtPath: helperExeUrl.path)
        } catch {
            HostLogger.shared.err("[updater] Failed to copy helper executable: \(error.localizedDescription)")
            try? fm.removeItem(at: stagedUrl)
            failUpdate("prepare_helper_failed")
            return
        }
        let helperExe = helperExeUrl.path
        let curPid = ProcessInfo.processInfo.processIdentifier
        let portArgs: [String] = (customPortArg != DESK2XR_DEFAULT_TCP_PORT) ? ["--port", String(customPortArg)] : []

        let writable = fm.isWritableFile(atPath: targetPath) && fm.isWritableFile(atPath: targetParent)
        if writable {
            var helperArgs = ["--apply-update-helper", "--pid", String(curPid), "--target", targetPath, "--staged", stagedUrl.path]
            helperArgs.append(contentsOf: portArgs)
            guard Self.spawnDetachedHelper(exePath: helperExe, args: helperArgs) else {
                failUpdate("spawn_helper_failed")
                return
            }
            HostLogger.shared.info("[updater] Spawned self-update helper for v\(job.latestVersion); shutting down")
            usleep(150_000)
            onRequestShutdownForUpdate?()
        } else {
            // Elevate only the swap so the relaunched GUI app stays owned by the logged-in user.
            let appleScript = """
            on run argv
                do shell script quoted form of item 1 of argv & " --apply-update-helper --swap-only --target " & quoted form of item 2 of argv & " --staged " & quoted form of item 3 of argv with administrator privileges
            end run
            """
            let osaRes = runSubprocess("/usr/bin/osascript", ["-e", appleScript, helperExe, targetPath, stagedUrl.path], timeoutSec: 120.0)
            if osaRes.exitCode != 0 {
                let errTxt = osaRes.stderrString
                if errTxt.contains("-128") || errTxt.lowercased().contains("user canceled") {
                    HostLogger.shared.info("[updater] User cancelled macOS admin prompt")
                    try? fm.removeItem(at: stagedUrl)
                    try? fm.removeItem(at: helperExeUrl)
                    setPhase("available", progress: 0, error: "uac_cancelled")
                    return
                }
                HostLogger.shared.err("[updater] Elevated swap failed: \(errTxt)")
                try? fm.removeItem(at: stagedUrl)
                try? fm.removeItem(at: helperExeUrl)
                failUpdate("elevation_failed")
                return
            }
            var helperArgs = ["--apply-update-helper", "--relaunch-only", "--pid", String(curPid), "--target", targetPath]
            helperArgs.append(contentsOf: portArgs)
            guard Self.spawnDetachedHelper(exePath: helperExe, args: helperArgs) else {
                failUpdate("spawn_relaunch_failed")
                return
            }
            HostLogger.shared.info("[updater] Elevated swap complete for v\(job.latestVersion); relaunching")
            usleep(150_000)
            onRequestShutdownForUpdate?()
        }
    }

    static func replaceAppBundleAtomically(target: URL, staged: URL) -> Bool {
        let fm = FileManager.default
        var origUid: uid_t = 0
        var origGid: gid_t = 0
        var haveStat = false
        var st = stat()
        if lstat(target.path, &st) == 0 {
            origUid = st.st_uid
            origGid = st.st_gid
            haveStat = true
        }

        var swapped = false
        if fm.fileExists(atPath: target.path) {
            do {
                _ = try fm.replaceItemAt(
                    target,
                    withItemAt: staged,
                    backupItemName: "Desk2XRHost.app.bak",
                    options: [.usingNewMetadataOnly]
                )
                swapped = true
            } catch {
                fputs("[updater-helper] replaceItemAt failed (\(error.localizedDescription)), trying fallback\n", stderr)
                let bak = target.deletingLastPathComponent().appendingPathComponent("Desk2XRHost.app.bak")
                try? fm.removeItem(at: bak)
                do {
                    try fm.moveItem(at: target, to: bak)
                    let ditto = runSubprocess("/usr/bin/ditto", [staged.path, target.path], timeoutSec: 45.0)
                    if ditto.exitCode == 0 {
                        try? fm.removeItem(at: bak)
                        try? fm.removeItem(at: staged)
                        swapped = true
                    } else {
                        try? fm.removeItem(at: target)
                        try? fm.moveItem(at: bak, to: target)
                    }
                } catch {
                    fputs("[updater-helper] fallback swap failed: \(error.localizedDescription)\n", stderr)
                }
            }
        } else {
            let ditto = runSubprocess("/usr/bin/ditto", [staged.path, target.path], timeoutSec: 45.0)
            if ditto.exitCode == 0 {
                try? fm.removeItem(at: staged)
                swapped = true
            }
        }

        if swapped && haveStat && geteuid() == 0 {
            _ = runSubprocess("/usr/sbin/chown", ["-R", "\(origUid):\(origGid)", target.path], timeoutSec: 20.0)
        }
        return swapped
    }

    static func runApplyUpdateHelper(args: [String]) -> Int32 {
        _ = setsid()

        func argValue(_ flag: String) -> String? {
            guard let i = args.firstIndex(of: flag), i + 1 < args.count else { return nil }
            return args[i + 1]
        }

        let swapOnly = args.contains("--swap-only")
        let relaunchOnly = args.contains("--relaunch-only")
        guard let targetPath = argValue("--target"), isEligibleBundlePath(targetPath) else {
            fputs("[updater-helper] Invalid or missing --target\n", stderr)
            return 2
        }
        let targetUrl = URL(fileURLWithPath: targetPath)

        if swapOnly {
            guard let stagedPath = argValue("--staged"), FileManager.default.fileExists(atPath: stagedPath) else {
                fputs("[updater-helper] Invalid or missing --staged\n", stderr)
                return 2
            }
            return replaceAppBundleAtomically(target: targetUrl, staged: URL(fileURLWithPath: stagedPath)) ? 0 : 1
        }

        if let pidStr = argValue("--pid"), let oldPid = Int32(pidStr), oldPid > 1 {
            for _ in 0..<120 {
                if kill(oldPid, 0) != 0 && errno == ESRCH {
                    break
                }
                usleep(100_000)
            }
            usleep(200_000)
        }

        if !relaunchOnly {
            guard let stagedPath = argValue("--staged"), FileManager.default.fileExists(atPath: stagedPath) else {
                fputs("[updater-helper] Invalid or missing --staged\n", stderr)
                return 2
            }
            guard replaceAppBundleAtomically(target: targetUrl, staged: URL(fileURLWithPath: stagedPath)) else {
                return 1
            }
        }

        var openArgs = ["-n", targetUrl.path]
        if let portStr = argValue("--port"), let p = UInt16(portStr), p != DESK2XR_DEFAULT_TCP_PORT {
            openArgs.append(contentsOf: ["--args", "--port", String(p)])
        }
        let openRes = runSubprocess("/usr/bin/open", openArgs, timeoutSec: 15.0)
        if openRes.exitCode != 0 {
            fputs("[updater-helper] open failed: \(openRes.stderrString)\n", stderr)
            return 1
        }
        try? FileManager.default.removeItem(at: updateCacheDir())
        return 0
    }
}
