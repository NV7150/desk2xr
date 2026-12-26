#include "updater.hpp"
#include "config.hpp"

#include <openssl/evp.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>

namespace d2x {

namespace {

constexpr const char* kReleasesApiUrl =
    "https://api.github.com/repos/Torch-Katsuragi/desk2xr/releases/latest";
constexpr const char* kReleasesHtmlUrl =
    "https://github.com/Torch-Katsuragi/desk2xr/releases/latest";
constexpr const char* kTrustedDlPrefix =
    "https://github.com/Torch-Katsuragi/desk2xr/releases/download/";
constexpr const char* kApplyDebHelperPath = "/usr/lib/desk2xr/apply-deb-update";
constexpr const char* kPkexecPath = "/usr/bin/pkexec";

std::string detectArch() {
#if defined(__aarch64__)
    return "arm64";
#elif defined(__x86_64__)
    return "x64";
#else
    return "linux";
#endif
}

std::string stripV(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    if (!s.empty() && (s.front() == 'v' || s.front() == 'V')) s.erase(s.begin());
    return s;
}

std::vector<int> parseSemver(const std::string& raw) {
    std::string s = stripV(raw);
    std::vector<int> parts;
    std::istringstream iss(s);
    std::string tok;
    while (std::getline(iss, tok, '.')) {
        std::string num;
        for (char c : tok) {
            if (c >= '0' && c <= '9') num.push_back(c);
            else break;
        }
        if (num.empty() && parts.empty()) return {};
        parts.push_back(num.empty() ? 0 : std::atoi(num.c_str()));
    }
    return parts;
}

bool isActiveInstallState(const std::string& s) {
    return s == "downloading" || s == "verifying" || s == "installing";
}

std::string bytesToLowerHex(const unsigned char* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0xF]);
        out.push_back(kHex[data[i] & 0xF]);
    }
    return out;
}

std::string resolveSelfExePath() {
    char buf[4096]{};
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return {};
    buf[n] = '\0';
    std::string path(buf, static_cast<size_t>(n));
    const std::string deletedSuffix = " (deleted)";
    if (path.size() > deletedSuffix.size() &&
        path.compare(path.size() - deletedSuffix.size(), deletedSuffix.size(), deletedSuffix) == 0) {
        path.resize(path.size() - deletedSuffix.size());
    }
    return path;
}

std::string runCommandCapture(const std::vector<std::string>& args, int* exitOut = nullptr) {
    if (args.empty()) {
        if (exitOut) *exitOut = -1;
        return {};
    }
    int pipefd[2]{-1, -1};
    if (::pipe2(pipefd, O_CLOEXEC) != 0) {
        if (exitOut) *exitOut = -1;
        return {};
    }
    pid_t pid = ::fork();
    if (pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        _exit(127);
    }
    ::close(pipefd[1]);
    std::string out;
    if (pid > 0) {
        char buf[4096];
        ssize_t n;
        while ((n = ::read(pipefd[0], buf, sizeof(buf))) > 0) {
            out.append(buf, static_cast<size_t>(n));
            if (out.size() > 524288) break;
        }
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        if (exitOut) *exitOut = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    } else if (exitOut) {
        *exitOut = -1;
    }
    ::close(pipefd[0]);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
        out.pop_back();
    }
    return out;
}

int runCommandWait(const std::vector<std::string>& args) {
    if (args.empty()) return -1;
    pid_t pid = ::fork();
    if (pid == 0) {
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        _exit(127);
    }
    if (pid < 0) return -1;
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// Depth-aware minimal JSON helpers (safe for nested assets[] objects)
namespace jdetail {

size_t skipWs(const std::string& s, size_t i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    return i;
}

bool readStringAt(const std::string& s, size_t quotePos, std::string& out, size_t* outEndPos = nullptr) {
    if (quotePos >= s.size() || s[quotePos] != '"') return false;
    out.clear();
    size_t i = quotePos + 1;
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') {
            if (outEndPos) *outEndPos = i;
            return true;
        }
        if (c == '\\' && i < s.size()) {
            char esc = s[i++];
            switch (esc) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                default:   out.push_back(esc); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

size_t findValueStart(const std::string& obj, const std::string& key, int targetDepth = -1) {
    int depth = 0;
    bool inStr = false;
    for (size_t i = 0; i < obj.size(); ++i) {
        char c = obj[i];
        if (inStr) {
            if (c == '\\' && i + 1 < obj.size()) ++i;
            else if (c == '"') inStr = false;
            continue;
        }
        if (c == '{' || c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            --depth;
        } else if (c == '"') {
            std::string k;
            size_t endPos = 0;
            if (readStringAt(obj, i, k, &endPos)) {
                size_t p = skipWs(obj, endPos);
                if (p < obj.size() && obj[p] == ':' && k == key && (targetDepth < 0 || depth == targetDepth)) {
                    return skipWs(obj, p + 1);
                }
                i = endPos - 1;
            } else {
                inStr = true;
            }
        }
    }
    return std::string::npos;
}

std::string getString(const std::string& obj, const std::string& key, int targetDepth = -1) {
    size_t v = findValueStart(obj, key, targetDepth);
    if (v == std::string::npos || v >= obj.size() || obj[v] != '"') return {};
    std::string out;
    readStringAt(obj, v, out);
    return out;
}

uint64_t getUint64(const std::string& obj, const std::string& key, int targetDepth = -1) {
    size_t v = findValueStart(obj, key, targetDepth);
    if (v == std::string::npos) return 0;
    uint64_t num = 0;
    while (v < obj.size() && std::isdigit(static_cast<unsigned char>(obj[v]))) {
        num = num * 10 + static_cast<uint64_t>(obj[v] - '0');
        ++v;
    }
    return num;
}

} // namespace jdetail

std::string fetchGithubLatestJson(int timeoutSec, int* exitOut) {
    std::string maxTime = std::to_string(std::clamp(timeoutSec, 2, 15));
    std::string ua = std::string("Desk2XR-Linux-Host/") + DESK2XR_HOST_VERSION;
    return runCommandCapture({
        "curl", "-fsSL", "--proto", "=https", "--proto-redir", "=https",
        "--max-time", maxTime,
        "-H", "Accept: application/vnd.github+json",
        "-H", "X-GitHub-Api-Version: 2022-11-28",
        "-A", ua,
        kReleasesApiUrl
    }, exitOut);
}

std::filesystem::path updateCacheDir() {
    std::filesystem::path base;
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) {
        base = std::filesystem::path(xdg);
    } else if (const char* home = std::getenv("HOME"); home && *home) {
        base = std::filesystem::path(home) / ".cache";
    } else {
        base = std::filesystem::temp_directory_path() / ("desk2xr-cache-" + std::to_string(::getuid()));
    }
    std::filesystem::path dir = base / "desk2xr" / "update";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    ::chmod(dir.c_str(), 0700);
    return dir;
}

bool downloadFileWithProgress(
    const std::string& url,
    const std::string& destPath,
    uint64_t expectedSize,
    const std::function<void(int)>& onProgress,
    int* exitOut
) {
    if (url.rfind(kTrustedDlPrefix, 0) != 0) {
        if (exitOut) *exitOut = -2;
        return false;
    }
    std::string ua = std::string("Desk2XR-Linux-Host/") + DESK2XR_HOST_VERSION;
    pid_t pid = ::fork();
    if (pid == 0) {
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        execlp("curl", "curl", "-fL",
               "--proto", "=https", "--proto-redir", "=https",
               "--max-time", "90",
               "-A", ua.c_str(),
               "-o", destPath.c_str(),
               url.c_str(),
               static_cast<char*>(nullptr));
        _exit(127);
    }
    if (pid < 0) {
        if (exitOut) *exitOut = -1;
        return false;
    }
    int lastPct = -1;
    int status = 0;
    while (true) {
        pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (w < 0 && errno != EINTR) break;
        if (expectedSize > 0 && onProgress) {
            struct stat st{};
            if (::stat(destPath.c_str(), &st) == 0 && st.st_size > 0) {
                uint64_t got = static_cast<uint64_t>(st.st_size);
                int pct = static_cast<int>(std::min<uint64_t>(99, (got * 100ULL) / expectedSize));
                if (pct != lastPct) {
                    lastPct = pct;
                    onProgress(pct);
                }
            }
        }
        ::usleep(200000);
    }
    int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (exitOut) *exitOut = rc;
    return rc == 0;
}

bool checkFileMagic(const std::string& path, const char* magic, size_t magicLen) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    std::string buf(magicLen, '\0');
    ifs.read(buf.data(), static_cast<std::streamsize>(magicLen));
    return ifs.gcount() == static_cast<std::streamsize>(magicLen) &&
           std::memcmp(buf.data(), magic, magicLen) == 0;
}

bool copyFileFsyncMode(const std::string& src, const std::string& dst, mode_t mode) {
    int inFd = ::open(src.c_str(), O_RDONLY);
    if (inFd < 0) return false;
    int outFd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (outFd < 0) {
        ::close(inFd);
        return false;
    }
    char buf[65536];
    bool ok = true;
    while (true) {
        ssize_t n = ::read(inFd, buf, sizeof(buf));
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = ::write(outFd, buf + off, static_cast<size_t>(n - off));
            if (w <= 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            off += w;
        }
        if (!ok) break;
    }
    if (ok) {
        ::fchmod(outFd, mode);
        ::fsync(outFd);
    }
    ::close(outFd);
    ::close(inFd);
    if (!ok) ::unlink(dst.c_str());
    return ok;
}

bool isRunningUnderSystemdUser() {
    const char* inv = std::getenv("INVOCATION_ID");
    if (!inv || !*inv) return false;
    return runCommandWait({"systemctl", "--user", "is-active", "--quiet", "desk2xr-host.service"}) == 0;
}

void triggerWatchdogSafeRestart(const std::string& exePath, const std::vector<std::string>& origArgs) {
    if (isRunningUnderSystemdUser()) {
        pid_t pid = ::fork();
        if (pid == 0) {
            ::setsid();
            int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                ::dup2(devnull, STDIN_FILENO);
                ::dup2(devnull, STDOUT_FILENO);
                ::dup2(devnull, STDERR_FILENO);
                if (devnull > 2) ::close(devnull);
            }
            ::usleep(300000);
            execlp("systemctl", "systemctl", "--user", "restart", "desk2xr-host.service",
                   static_cast<char*>(nullptr));
            _exit(127);
        }
        HostLogger::shared().info("[updater] Scheduled systemd user service restart");
        return;
    }

    pid_t selfPid = ::getpid();
    pid_t pid = ::fork();
    if (pid == 0) {
        ::setsid();
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        std::vector<std::string> args = {
            exePath, "--apply-update-relaunch", std::to_string(selfPid), exePath, "--"
        };
        for (const auto& a : origArgs) {
            if (a == "--show-ui" || a == "--apply-update") continue;
            args.push_back(a);
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& s : args) argv.push_back(const_cast<char*>(s.c_str()));
        argv.push_back(nullptr);
        ::execv(exePath.c_str(), argv.data());
        _exit(127);
    }
    HostLogger::shared().info("[updater] Spawned relaunch helper; sending SIGTERM for clean shutdown");
    ::usleep(150000);
    ::kill(selfPid, SIGTERM);
}

void updateUserSystemdUnitIfPresent(const std::filesystem::path& stageRoot, const std::string& exePath) {
    const char* home = std::getenv("HOME");
    if (!home || !*home) return;
    std::filesystem::path h(home);
    std::filesystem::path userUnit = h / ".config/systemd/user/desk2xr-host.service";
    std::filesystem::path pkgUnit = stageRoot / "packaging/desk2xr-host.service";
    if (!std::filesystem::exists(userUnit) || !std::filesystem::exists(pkgUnit)) return;

    std::ifstream ifs(pkgUnit);
    std::stringstream ss;
    ss << ifs.rdbuf();
    std::string content = ss.str();
    const std::string needle = "/usr/bin/desk2xr-host";
    size_t pos = 0;
    while ((pos = content.find(needle, pos)) != std::string::npos) {
        content.replace(pos, needle.size(), exePath);
        pos += exePath.size();
    }
    std::filesystem::path tmp = userUnit;
    tmp += ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::trunc);
        if (!ofs) return;
        ofs << content;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, userUnit, ec);
    runCommandWait({"systemctl", "--user", "daemon-reload"});
}

} // namespace

std::string HostUpdateSnapshot::toJsonFields() const {
    return "\"version\":\"" + jsonEscape(currentVersion) + "\","
           "\"update_available\":" + (updateAvailable ? "true" : "false") + ","
           "\"manual_update_required\":" + (manualUpdateRequired ? "true" : "false") + ","
           "\"latest_version\":\"" + jsonEscape(latestVersion) + "\","
           "\"state\":\"" + jsonEscape(state) + "\","
           "\"progress\":" + std::to_string(progress) + ","
           "\"error\":\"" + jsonEscape(error) + "\","
           "\"update_state\":\"" + jsonEscape(state) + "\","
           "\"update_progress\":" + std::to_string(progress) + ","
           "\"update_error\":\"" + jsonEscape(error) + "\","
           "\"host_arch\":\"" + jsonEscape(hostArch) + "\"";
}

HostUpdater::HostUpdater() {
    state_.currentVersion = DESK2XR_HOST_VERSION;
    state_.latestVersion = DESK2XR_HOST_VERSION;
    state_.hostArch = detectArch();
    state_.installMode = detectInstallMode();
}

HostUpdater::~HostUpdater() {
    stop();
}

HostUpdater& HostUpdater::shared() {
    static HostUpdater inst;
    return inst;
}

void HostUpdater::setOriginalArgs(int argc, char** argv) {
    std::lock_guard<std::mutex> lk(mu_);
    origArgs_.clear();
    for (int i = 1; i < argc; ++i) {
        if (argv[i]) origArgs_.emplace_back(argv[i]);
    }
}

bool HostUpdater::isNewerSemver(const std::string& candidate, const std::string& current) {
    auto a = parseSemver(candidate);
    auto b = parseSemver(current);
    if (a.empty()) return false;
    size_t n = std::max(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        int va = (i < a.size()) ? a[i] : 0;
        int vb = (i < b.size()) ? b[i] : 0;
        if (va != vb) return va > vb;
    }
    return false;
}

std::string HostUpdater::normalizeSha256Digest(const std::string& rawDigest) {
    std::string d = rawDigest;
    while (!d.empty() && std::isspace(static_cast<unsigned char>(d.front()))) d.erase(d.begin());
    while (!d.empty() && std::isspace(static_cast<unsigned char>(d.back()))) d.pop_back();
    if (d.size() > 7 &&
        (d.compare(0, 7, "sha256:") == 0 || d.compare(0, 7, "SHA256:") == 0)) {
        d.erase(0, 7);
    }
    if (d.size() != 64) return {};
    for (char& ch : d) {
        if (!std::isxdigit(static_cast<unsigned char>(ch))) return {};
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return d;
}

std::string HostUpdater::sha256BytesHex(const void* data, size_t len) {
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int digestLen = 0;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return {};
    bool ok = (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1);
    if (ok && len > 0 && data) {
        ok = (EVP_DigestUpdate(ctx, data, len) == 1);
    }
    if (ok) {
        ok = (EVP_DigestFinal_ex(ctx, digest, &digestLen) == 1);
    }
    EVP_MD_CTX_free(ctx);
    return (ok && digestLen == 32) ? bytesToLowerHex(digest, digestLen) : std::string{};
}

std::string HostUpdater::sha256FileHex(const std::string& filePath) {
    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs) return {};
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return {};
    bool ok = (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1);
    std::vector<char> buf(65536);
    while (ok && ifs) {
        ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        std::streamsize got = ifs.gcount();
        if (got > 0) {
            ok = (EVP_DigestUpdate(ctx, buf.data(), static_cast<size_t>(got)) == 1);
        }
    }
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int digestLen = 0;
    if (ok) {
        ok = (EVP_DigestFinal_ex(ctx, digest, &digestLen) == 1);
    }
    EVP_MD_CTX_free(ctx);
    return (ok && digestLen == 32) ? bytesToLowerHex(digest, digestLen) : std::string{};
}

InstallMode HostUpdater::detectInstallModeForPath(
    const std::string& exePath,
    bool dirWritable,
    bool isDpkgManaged,
    bool hasApplyHelper,
    bool hasPkexec,
    bool hasGuiDisplay
) {
    if (exePath.empty()) return InstallMode::ManualOnly;
    if (!isDpkgManaged && dirWritable) {
        return InstallMode::Portable;
    }
    if (isDpkgManaged && hasApplyHelper && hasPkexec && hasGuiDisplay) {
        return InstallMode::DebPackage;
    }
    return InstallMode::ManualOnly;
}

InstallMode HostUpdater::detectInstallMode() {
    std::string exe = resolveSelfExePath();
    if (exe.empty()) return InstallMode::ManualOnly;
    std::filesystem::path dir = std::filesystem::path(exe).parent_path();
    bool dirWritable = (::access(dir.c_str(), W_OK) == 0);
    int dpkgRc = 0;
    std::string dpkgOut = runCommandCapture({"dpkg", "-S", exe}, &dpkgRc);
    bool isDpkgManaged = (dpkgRc == 0 && dpkgOut.rfind("desk2xr-host:", 0) == 0) ||
                         (exe == "/usr/bin/desk2xr-host");
    bool hasApplyHelper = (::access(kApplyDebHelperPath, X_OK) == 0);
    bool hasPkexec = (::access(kPkexecPath, X_OK) == 0);
    bool hasGuiDisplay = (std::getenv("WAYLAND_DISPLAY") != nullptr || std::getenv("DISPLAY") != nullptr);
    return detectInstallModeForPath(exe, dirWritable, isDpkgManaged, hasApplyHelper, hasPkexec, hasGuiDisplay);
}

bool HostUpdater::parseReleaseJson(
    const std::string& json,
    const std::string& currentVer,
    const std::string& hostArch,
    InstallMode mode,
    HostUpdateSnapshot& outSnap
) {
    outSnap = HostUpdateSnapshot{};
    outSnap.currentVersion = currentVer;
    outSnap.hostArch = hostArch;
    outSnap.installMode = mode;

    std::string tag = jdetail::getString(json, "tag_name", 1);
    if (tag.empty()) tag = jdetail::getString(json, "tag_name", -1);
    std::string latest = stripV(tag);
    if (latest.empty()) {
        outSnap.state = "error";
        outSnap.error = "missing_tag_name";
        return false;
    }
    outSnap.latestVersion = latest;

    std::string htmlUrl = jdetail::getString(json, "html_url", 1);
    if (htmlUrl.rfind("https://", 0) == 0) {
        outSnap.releaseUrl = htmlUrl;
    }

    std::string body = jdetail::getString(json, "body", 1);
    if (body.empty()) body = jdetail::getString(json, "body", -1);
    std::string lowerBody = body;
    for (char& ch : lowerBody) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    bool manualMarker = (lowerBody.find("desk2xr-manual-update-only") != std::string::npos ||
                         lowerBody.find("desk2xr-requires-full-setup") != std::string::npos);

    std::string wantedAsset;
    if (mode == InstallMode::Portable) {
        wantedAsset = "Desk2XRHost-Linux-" + hostArch + ".tar.gz";
    } else if (mode == InstallMode::DebPackage) {
        wantedAsset = "Desk2XRHost-Linux-" + hostArch + ".deb";
    }

    if (!wantedAsset.empty()) {
        size_t assetsVal = jdetail::findValueStart(json, "assets", 1);
        if (assetsVal == std::string::npos) assetsVal = jdetail::findValueStart(json, "assets", -1);
        if (assetsVal != std::string::npos && assetsVal < json.size() && json[assetsVal] == '[') {
            int arrDepth = 0;
            bool inStr = false;
            size_t objStart = std::string::npos;
            int braceDepth = 0;
            for (size_t i = assetsVal; i < json.size(); ++i) {
                char c = json[i];
                if (inStr) {
                    if (c == '\\' && i + 1 < json.size()) ++i;
                    else if (c == '"') inStr = false;
                    continue;
                }
                if (c == '"') {
                    inStr = true;
                    continue;
                }
                if (c == '[') {
                    ++arrDepth;
                } else if (c == ']') {
                    --arrDepth;
                    if (arrDepth <= 0) break;
                } else if (c == '{' && arrDepth == 1) {
                    if (braceDepth == 0) objStart = i;
                    ++braceDepth;
                } else if (c == '}' && arrDepth == 1 && braceDepth > 0) {
                    --braceDepth;
                    if (braceDepth == 0 && objStart != std::string::npos) {
                        std::string assetObj = json.substr(objStart, i - objStart + 1);
                        std::string name = jdetail::getString(assetObj, "name", 1);
                        std::string url = jdetail::getString(assetObj, "browser_download_url", 1);
                        if (name == wantedAsset && url.rfind(kTrustedDlPrefix, 0) == 0) {
                            outSnap.assetName = name;
                            outSnap.downloadUrl = url;
                            outSnap.expectedSha256 = normalizeSha256Digest(jdetail::getString(assetObj, "digest", 1));
                            outSnap.expectedSize = jdetail::getUint64(assetObj, "size", 1);
                            break;
                        }
                        objStart = std::string::npos;
                    }
                }
            }
        }
    }

    if (isNewerSemver(latest, currentVer)) {
        outSnap.updateAvailable = true;
        outSnap.manualUpdateRequired = manualMarker || mode == InstallMode::ManualOnly ||
                                       outSnap.downloadUrl.empty() || outSnap.expectedSha256.empty();
        outSnap.state = "available";
    } else {
        outSnap.updateAvailable = false;
        outSnap.manualUpdateRequired = false;
        outSnap.state = "idle";
    }
    outSnap.error.clear();
    outSnap.progress = 0;
    return true;
}

HostUpdateSnapshot HostUpdater::snapshot() {
    std::lock_guard<std::mutex> lk(mu_);
    return state_;
}

void HostUpdater::startBackgroundChecker() {
    if (running_.exchange(true)) return;
    bgThread_ = std::thread([this]() { backgroundLoop(); });
}

void HostUpdater::stop() {
    bool wasRunning = running_.exchange(false);
    if (wasRunning) {
        bgCv_.notify_all();
    }
    if (bgThread_.joinable()) bgThread_.join();
    std::thread ap;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (applyThread_.joinable()) ap = std::move(applyThread_);
    }
    if (ap.joinable()) ap.join();
}

void HostUpdater::backgroundLoop() {
    {
        std::unique_lock<std::mutex> lk(bgMu_);
        bgCv_.wait_for(lk, std::chrono::seconds(3), [this]() { return !running_.load(); });
    }
    while (running_.load()) {
        performCheckOnce(true, 6);
        std::unique_lock<std::mutex> lk(bgMu_);
        bgCv_.wait_for(lk, std::chrono::hours(6), [this]() { return !running_.load(); });
    }
}

void HostUpdater::checkAsync() {
    std::thread([this]() { performCheckOnce(true, 5); }).detach();
}

HostUpdateSnapshot HostUpdater::checkBlocking(int timeoutSec) {
    performCheckOnce(false, timeoutSec);
    return snapshot();
}

void HostUpdater::performCheckOnce(bool isBackground, int timeoutSec) {
    if (checkInFlight_.exchange(true)) return;
    HostUpdateSnapshot prev;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (isActiveInstallState(state_.state)) {
            checkInFlight_.store(false);
            return;
        }
        prev = state_;
        if (!isBackground) {
            state_.state = "checking";
            state_.error.clear();
        }
    }

    int rc = 0;
    std::string body = fetchGithubLatestJson(timeoutSec, &rc);
    InstallMode mode = detectInstallMode();

    std::lock_guard<std::mutex> lk(mu_);
    checkInFlight_.store(false);
    if (isActiveInstallState(state_.state)) return;

    if (rc != 0 || body.empty()) {
        if (isBackground) {
            state_ = prev;
            HostLogger::shared().warn("[updater] Background release check failed rc=" + std::to_string(rc));
        } else {
            state_.state = prev.updateAvailable ? "available" : "idle";
            state_.error = (rc == 127) ? "curl_missing" : "fetch_failed";
        }
        return;
    }

    HostUpdateSnapshot parsed;
    if (!parseReleaseJson(body, DESK2XR_HOST_VERSION, detectArch(), mode, parsed)) {
        if (isBackground) {
            state_ = prev;
        } else {
            state_.state = prev.updateAvailable ? "available" : "idle";
            state_.error = "invalid_response";
        }
        return;
    }
    state_ = parsed;
    HostLogger::shared().info("[updater] Checked: current=" + state_.currentVersion +
                              " latest=" + state_.latestVersion +
                              " update=" + (state_.updateAvailable ? "true" : "false") +
                              " manual=" + (state_.manualUpdateRequired ? "true" : "false") +
                              " mode=" + std::to_string(static_cast<int>(mode)));
}

void HostUpdater::setPhase(const std::string& phase, int progress, const std::string* err) {
    std::lock_guard<std::mutex> lk(mu_);
    state_.state = phase;
    if (progress >= 0) state_.progress = progress;
    if (err) state_.error = *err;
}

void HostUpdater::failUpdate(const std::string& errCode) {
    HostLogger::shared().err("[updater] Update failed: " + errCode);
    setPhase("error", -1, &errCode);
}

bool HostUpdater::startApplyUpdateAsync() {
    HostUpdateSnapshot job;
    bool needsRefresh = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (isActiveInstallState(state_.state)) {
            return true;
        }
        if (state_.manualUpdateRequired) {
            state_.error = "manual_update_required";
            return false;
        }
        if (applyThread_.joinable()) {
            applyThread_.join();
        }
        needsRefresh = (!state_.updateAvailable || state_.downloadUrl.empty() ||
                        state_.expectedSha256.empty() || state_.state == "checking" ||
                        state_.state == "error");
        state_.state = "downloading";
        state_.progress = 0;
        state_.error.clear();
        job = state_;
    }

    applyThread_ = std::thread([this, job, needsRefresh]() mutable {
        if (needsRefresh) {
            int rc = 0;
            std::string body = fetchGithubLatestJson(8, &rc);
            if (rc != 0 || body.empty()) {
                failUpdate("release_check_failed");
                return;
            }
            InstallMode mode = detectInstallMode();
            HostUpdateSnapshot parsed;
            if (!parseReleaseJson(body, DESK2XR_HOST_VERSION, detectArch(), mode, parsed)) {
                failUpdate("release_parse_failed");
                return;
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                state_ = parsed;
                if (!parsed.updateAvailable) {
                    state_.state = "idle";
                    state_.error.clear();
                    return;
                }
                if (parsed.manualUpdateRequired || parsed.downloadUrl.empty() || parsed.expectedSha256.empty()) {
                    state_.manualUpdateRequired = true;
                    state_.state = "available";
                    state_.error = "manual_update_required";
                    return;
                }
                state_.state = "downloading";
                state_.progress = 0;
                state_.error.clear();
                job = state_;
            }
        }
        runDownloadAndInstall(job);
    });
    return true;
}

void HostUpdater::runDownloadAndInstall(HostUpdateSnapshot job) {
    std::filesystem::path cacheDir = updateCacheDir();
    std::string fallbackName = (job.installMode == InstallMode::DebPackage)
        ? ("Desk2XRHost-Linux-" + job.hostArch + ".deb")
        : ("Desk2XRHost-Linux-" + job.hostArch + ".tar.gz");
    std::string assetName = job.assetName.empty() ? fallbackName : job.assetName;
    std::filesystem::path partPath = cacheDir / (assetName + ".part");
    std::filesystem::path finalPath = cacheDir / assetName;
    std::filesystem::path stageDir = cacheDir / "stage";

    std::error_code ec;
    std::filesystem::remove(partPath, ec);
    std::filesystem::remove(finalPath, ec);
    std::filesystem::remove_all(stageDir, ec);

    int dlRc = 0;
    bool dlOk = downloadFileWithProgress(
        job.downloadUrl,
        partPath.string(),
        job.expectedSize,
        [this](int pct) {
            std::lock_guard<std::mutex> lk(mu_);
            if (state_.state == "downloading") state_.progress = pct;
        },
        &dlRc
    );
    if (!dlOk) {
        std::filesystem::remove(partPath, ec);
        failUpdate((dlRc == 127) ? "curl_missing" : ("download_failed_" + std::to_string(dlRc)));
        return;
    }

    setPhase("verifying", 100);

    std::string actualHex = sha256FileHex(partPath.string());
    if (actualHex.empty() || actualHex != job.expectedSha256) {
        bool recovered = false;
        int fRc = 0;
        std::string freshBody = fetchGithubLatestJson(8, &fRc);
        if (fRc == 0 && !freshBody.empty()) {
            HostUpdateSnapshot fresh;
            if (parseReleaseJson(freshBody, DESK2XR_HOST_VERSION, job.hostArch, job.installMode, fresh) &&
                !fresh.expectedSha256.empty()) {
                if (!actualHex.empty() && actualHex == fresh.expectedSha256) {
                    job.expectedSha256 = fresh.expectedSha256;
                    recovered = true;
                } else if (fresh.expectedSha256 != job.expectedSha256 && !fresh.downloadUrl.empty()) {
                    int retryRc = 0;
                    if (downloadFileWithProgress(fresh.downloadUrl, partPath.string(), fresh.expectedSize, nullptr, &retryRc)) {
                        std::string retryHex = sha256FileHex(partPath.string());
                        if (!retryHex.empty() && retryHex == fresh.expectedSha256) {
                            job = fresh;
                            actualHex = retryHex;
                            recovered = true;
                        }
                    }
                }
            }
        }
        if (!recovered) {
            std::filesystem::remove(partPath, ec);
            failUpdate("sha256_mismatch");
            return;
        }
    }

    std::vector<std::string> origArgsCopy;
    {
        std::lock_guard<std::mutex> lk(mu_);
        origArgsCopy = origArgs_;
    }

    if (job.installMode == InstallMode::Portable) {
        std::filesystem::create_directories(stageDir, ec);
        int tarRc = runCommandWait({"tar", "-xzf", partPath.string(), "--no-same-owner", "-C", stageDir.string()});
        std::filesystem::remove(partPath, ec);
        if (tarRc != 0) {
            std::filesystem::remove_all(stageDir, ec);
            failUpdate("tar_extract_failed");
            return;
        }
        std::filesystem::path stageRoot = stageDir / ("Desk2XRHost-Linux-" + job.hostArch);
        std::filesystem::path stagedBin = stageRoot / "desk2xr-host";
        static const char kElfMagic[4] = {0x7F, 'E', 'L', 'F'};
        if (!std::filesystem::exists(stagedBin) || !checkFileMagic(stagedBin.string(), kElfMagic, 4)) {
            std::filesystem::remove_all(stageDir, ec);
            failUpdate("invalid_elf_binary");
            return;
        }
        ::chmod(stagedBin.c_str(), 0755);
        if (runCommandWait({stagedBin.string(), "--help"}) != 0) {
            std::filesystem::remove_all(stageDir, ec);
            failUpdate("staged_smoke_test_failed");
            return;
        }

        setPhase("installing", 100);

        std::string exePath = resolveSelfExePath();
        if (exePath.empty()) {
            std::filesystem::remove_all(stageDir, ec);
            failUpdate("self_exe_unknown");
            return;
        }
        std::string tmpNew = exePath + ".new." + std::to_string(::getpid());
        if (!copyFileFsyncMode(stagedBin.string(), tmpNew, 0755)) {
            std::filesystem::remove_all(stageDir, ec);
            failUpdate("stage_copy_failed");
            return;
        }
        if (::rename(tmpNew.c_str(), exePath.c_str()) != 0) {
            ::unlink(tmpNew.c_str());
            std::filesystem::remove_all(stageDir, ec);
            failUpdate("atomic_rename_failed");
            return;
        }
        updateUserSystemdUnitIfPresent(stageRoot, exePath);
        std::filesystem::remove_all(stageDir, ec);
        HostLogger::shared().info("[updater] Portable update applied to v" + job.latestVersion + "; restarting");
        triggerWatchdogSafeRestart(exePath, origArgsCopy);
        return;
    }

    if (job.installMode == InstallMode::DebPackage) {
        static const char kArMagic[8] = {'!', '<', 'a', 'r', 'c', 'h', '>', '\n'};
        if (!checkFileMagic(partPath.string(), kArMagic, 8)) {
            std::filesystem::remove(partPath, ec);
            failUpdate("invalid_deb_archive");
            return;
        }
        int pRc = 0;
        std::string pkgName = runCommandCapture({"dpkg-deb", "--field", partPath.string(), "Package"}, &pRc);
        std::string pkgArch = runCommandCapture({"dpkg-deb", "--field", partPath.string(), "Architecture"});
        std::string sysArch = runCommandCapture({"dpkg", "--print-architecture"});
        if (pRc != 0 || pkgName != "desk2xr-host" || pkgArch != sysArch) {
            std::filesystem::remove(partPath, ec);
            failUpdate("deb_metadata_mismatch");
            return;
        }
        ::chmod(partPath.c_str(), 0644);
        std::filesystem::rename(partPath, finalPath, ec);
        if (ec) {
            std::filesystem::remove(partPath, ec);
            failUpdate("move_deb_failed");
            return;
        }

        setPhase("installing", 100);

        int pkRc = runCommandWait({kPkexecPath, kApplyDebHelperPath, finalPath.string()});
        std::filesystem::remove(finalPath, ec);
        if (pkRc == 126) {
            HostLogger::shared().info("[updater] User cancelled Polkit authentication");
            std::string cancelErr = "uac_cancelled";
            setPhase("available", 0, &cancelErr);
            return;
        }
        if (pkRc == 127) {
            failUpdate("polkit_unavailable");
            return;
        }
        if (pkRc != 0) {
            failUpdate("deb_install_failed_" + std::to_string(pkRc));
            return;
        }

        std::string exePath = resolveSelfExePath();
        HostLogger::shared().info("[updater] .deb update applied to v" + job.latestVersion + "; restarting");
        triggerWatchdogSafeRestart(exePath.empty() ? "/usr/bin/desk2xr-host" : exePath, origArgsCopy);
        return;
    }

    std::filesystem::remove(partPath, ec);
    failUpdate("manual_update_required");
}

int HostUpdater::applyUpdateBlockingForCli() {
    auto snap = checkBlocking(8);
    if (!snap.updateAvailable) {
        std::printf("[updater] Already up to date (v%s)\n", snap.currentVersion.c_str());
        return 0;
    }
    if (snap.manualUpdateRequired) {
        std::printf("[updater] Manual update required: %s\n", snap.releaseUrl.c_str());
        return 2;
    }
    if (!startApplyUpdateAsync()) {
        std::printf("[updater] Unable to start auto-update\n");
        return 1;
    }
    for (int i = 0; i < 600; ++i) {
        ::usleep(250000);
        auto s = snapshot();
        if (s.state == "error") {
            std::printf("[updater] Failed: %s\n", s.error.c_str());
            return 1;
        }
        if (s.state == "available" && s.error == "uac_cancelled") {
            std::printf("[updater] Cancelled\n");
            return 3;
        }
        if (s.state == "installing") {
            std::printf("[updater] Installing v%s...\n", s.latestVersion.c_str());
        }
        if (!isActiveInstallState(s.state) && s.error.empty()) {
            return 0;
        }
    }
    return 0;
}

int HostUpdater::runRelaunchHelper(
    pid_t oldPid,
    const std::string& exePath,
    const std::vector<std::string>& origArgs
) {
    ::setsid();
    if (oldPid > 1) {
        for (int i = 0; i < 120; ++i) {
            if (::kill(oldPid, 0) != 0 && errno == ESRCH) {
                break;
            }
            ::usleep(100000);
        }
        ::usleep(200000);
    }
    std::vector<std::string> full;
    full.reserve(origArgs.size() + 1);
    full.push_back(exePath);
    for (const auto& a : origArgs) full.push_back(a);
    std::vector<char*> argv;
    argv.reserve(full.size() + 1);
    for (const auto& s : full) argv.push_back(const_cast<char*>(s.c_str()));
    argv.push_back(nullptr);
    ::execv(exePath.c_str(), argv.data());
    return 127;
}

} // namespace d2x
