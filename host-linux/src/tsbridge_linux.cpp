#include "tsbridge_linux.hpp"
#include "config.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <vector>

namespace d2x {

std::string TsBridgeStatus::toJson() const {
    std::ostringstream oss;
    oss << "{\"ok\":true"
        << ",\"enabled\":" << (enabled ? "true" : "false")
        << ",\"binary_present\":" << (binary_present ? "true" : "false")
        << ",\"mode\":\"" << jsonEscape(mode) << "\""
        << ",\"backend_state\":\"" << jsonEscape(backend_state) << "\""
        << ",\"tailscale_ip\":\"" << jsonEscape(tailscale_ip) << "\""
        << ",\"auth_url\":\"" << jsonEscape(auth_url) << "\""
        << ",\"hostname\":\"" << jsonEscape(hostname) << "\""
        << ",\"error\":\"" << jsonEscape(error) << "\""
        << "}";
    return oss.str();
}

TsBridgeSupervisor& TsBridgeSupervisor::shared() {
    static TsBridgeSupervisor inst;
    return inst;
}

TsBridgeSupervisor::TsBridgeSupervisor()
    : secret_(ConfigStore::randomHex(32)) {}

TsBridgeSupervisor::~TsBridgeSupervisor() {
    stop();
}

std::string TsBridgeSupervisor::sanitizeHostname(const std::string& raw) {
    std::string out;
    bool lastDash = false;
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            out.push_back(static_cast<char>(c));
            lastDash = false;
        } else if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
            lastDash = false;
        } else if (!lastDash && !out.empty()) {
            out.push_back('-');
            lastDash = true;
        }
        if (out.size() >= 38) break;
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    if (out.empty()) out = "linux";
    return "desk2xr-" + out;
}

bool TsBridgeSupervisor::verifyBridgeHeadersStatic(
    const std::string& expectedSecret,
    const std::string& secretHdr,
    const std::string& peerHdr,
    std::string& outPeerIp
) {
    if (expectedSecret.size() < 16 || secretHdr.empty() || peerHdr.empty()) return false;
    if (!ConfigStore::constantTimeEquals(expectedSecret, secretHdr)) return false;
    if (!isTailscaleCgnatIp(peerHdr)) return false;
    outPeerIp = peerHdr;
    return true;
}

bool TsBridgeSupervisor::verifyBridgeHeaders(
    const std::string& secretHdr,
    const std::string& peerHdr,
    std::string& outPeerIp
) const {
    return verifyBridgeHeadersStatic(secret_, secretHdr, peerHdr, outPeerIp);
}

std::string TsBridgeSupervisor::locateBinary() {
    char buf[4096]{};
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    std::filesystem::path selfDir = (n > 0)
        ? std::filesystem::path(std::string(buf, static_cast<size_t>(n))).parent_path()
        : std::filesystem::path("/usr/bin");

    std::vector<std::filesystem::path> cands = {
        selfDir / "tsbridge/desk2xr-tsbridge",
        std::filesystem::path("/usr/lib/desk2xr/tsbridge/desk2xr-tsbridge"),
    };
    if (const char* home = std::getenv("HOME"); home && *home) {
        cands.push_back(std::filesystem::path(home) / ".local/lib/desk2xr/tsbridge/desk2xr-tsbridge");
    }
    cands.push_back(selfDir / "../tsbridge/desk2xr-tsbridge");

    for (const auto& p : cands) {
        if (::access(p.c_str(), X_OK) == 0) {
            return p.string();
        }
    }
    return {};
}

void TsBridgeSupervisor::start(const std::string& serverName, uint16_t tcpPort, uint16_t udpPort, bool enabled) {
    stop();
    hostname_ = sanitizeHostname(serverName);
    tcpPort_ = tcpPort;
    udpPort_ = udpPort;
    binaryPath_ = locateBinary();
    enabled_.store(enabled, std::memory_order_release);
    stop_.store(false, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lk(mtx_);
        status_ = {};
        status_.enabled = enabled;
        status_.binary_present = !binaryPath_.empty();
        status_.hostname = hostname_;
        auto osIps = getOsTailscaleIPv4Addresses();
        if (!osIps.empty()) {
            status_.mode = "os_tailscale";
            status_.backend_state = "Running";
            status_.tailscale_ip = osIps[0];
        } else if (!enabled) {
            status_.mode = "off";
            status_.backend_state = "Stopped";
        } else if (binaryPath_.empty()) {
            status_.mode = "missing_binary";
            status_.backend_state = "Stopped";
        }
    }

    thread_ = std::thread([this]() { supervisorLoop(); });
}

void TsBridgeSupervisor::stop() {
    stop_.store(true, std::memory_order_release);
    if (thread_.joinable()) {
        thread_.join();
    }
    stopChildProcess();
}

void TsBridgeSupervisor::setEnabled(bool enabled) {
    enabled_.store(enabled, std::memory_order_release);
    std::lock_guard<std::mutex> lk(mtx_);
    status_.enabled = enabled;
    if (!enabled && status_.mode != "os_tailscale") {
        status_.mode = "off";
        status_.backend_state = "Stopped";
        status_.tailscale_ip.clear();
        status_.auth_url.clear();
        status_.error.clear();
    }
}

bool TsBridgeSupervisor::isEnabled() const {
    return enabled_.load(std::memory_order_acquire);
}

TsBridgeStatus TsBridgeSupervisor::snapshot() {
    std::lock_guard<std::mutex> lk(mtx_);
    return status_;
}

std::string TsBridgeSupervisor::activeTailscaleIp() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (status_.backend_state == "Running" && isTailscaleCgnatIp(status_.tailscale_ip)) {
        return status_.tailscale_ip;
    }
    return {};
}

std::string TsBridgeSupervisor::statusJson() {
    return snapshot().toJson();
}

bool TsBridgeSupervisor::triggerLogin(std::string& outAuthUrl, std::string& outErr) {
    outAuthUrl.clear();
    outErr.clear();
    setEnabled(true);

    uint16_t ctrlPort = 0;
    for (int i = 0; i < 40; ++i) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (status_.mode == "os_tailscale") return true;
            if (status_.mode == "missing_binary") {
                outErr = "tsbridge_binary_missing";
                return false;
            }
            ctrlPort = ctrlPort_;
        }
        if (ctrlPort != 0) break;
        if (stop_.load(std::memory_order_acquire)) {
            outErr = "stopping";
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    if (ctrlPort == 0) {
        outErr = "tsbridge_start_timeout";
        return false;
    }

    std::string respBody;
    int code = controlHttpRequest(ctrlPort, "POST", "/login", respBody, 13000);
    if (code != 200) {
        outErr = jsonGetString(respBody, "error");
        if (outErr.empty()) outErr = "login_http_" + std::to_string(code);
        return false;
    }
    applySidecarStatusJson(respBody);
    outAuthUrl = jsonGetString(respBody, "auth_url");
    return true;
}

bool TsBridgeSupervisor::triggerLogout(std::string& outErr) {
    outErr.clear();
    uint16_t ctrlPort = 0;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        ctrlPort = ctrlPort_;
        if (status_.mode == "os_tailscale") {
            outErr = "managed_by_os_tailscale";
            return false;
        }
    }
    if (ctrlPort == 0) return true;
    std::string respBody;
    int code = controlHttpRequest(ctrlPort, "POST", "/logout", respBody, 9000);
    if (code != 200) {
        outErr = "logout_http_" + std::to_string(code);
        return false;
    }
    applySidecarStatusJson(respBody);
    return true;
}

int TsBridgeSupervisor::controlHttpRequest(uint16_t port, const char* method, const char* path, std::string& outBody, int timeoutMs) {
    outBody.clear();
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (fd < 0) return -1;

    struct timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }

    std::ostringstream req;
    req << method << " " << path << " HTTP/1.1\r\n"
        << "Host: 127.0.0.1:" << port << "\r\n"
        << "X-Desk2XR-TsBridge-Secret: " << secret_ << "\r\n"
        << "Content-Length: 0\r\n"
        << "Connection: close\r\n\r\n";
    std::string reqStr = req.str();
    size_t sent = 0;
    while (sent < reqStr.size()) {
        ssize_t n = ::send(fd, reqStr.data() + sent, reqStr.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            ::close(fd);
            return -1;
        }
        sent += static_cast<size_t>(n);
    }

    std::string raw;
    char buf[2048];
    while (raw.size() < 65536) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);

    size_t hdrEnd = raw.find("\r\n\r\n");
    if (hdrEnd == std::string::npos) return -1;
    size_t sp1 = raw.find(' ');
    if (sp1 == std::string::npos || sp1 > hdrEnd) return -1;
    int code = std::atoi(raw.c_str() + sp1 + 1);
    outBody = raw.substr(hdrEnd + 4);
    return code;
}

void TsBridgeSupervisor::applySidecarStatusJson(const std::string& body) {
    std::string bs = jsonGetString(body, "backend_state");
    std::string ip = jsonGetString(body, "tailscale_ip");
    std::string authUrl = jsonGetString(body, "auth_url");
    std::string hn = jsonGetString(body, "hostname");
    std::string err = jsonGetString(body, "error");

    std::lock_guard<std::mutex> lk(mtx_);
    if (!bs.empty()) status_.backend_state = bs;
    status_.tailscale_ip = ip;
    status_.auth_url = authUrl;
    if (!hn.empty()) status_.hostname = hn;
    status_.error = err;
}

bool TsBridgeSupervisor::startChildProcess() {
    stopChildProcess();
    if (binaryPath_.empty()) return false;

    const char* home = std::getenv("HOME");
    std::filesystem::path stateDir = (home && *home)
        ? std::filesystem::path(home) / ".local/share/Desk2XRHost/tsnet-state"
        : std::filesystem::temp_directory_path() / "desk2xr-tsnet-state";
    std::error_code ec;
    std::filesystem::create_directories(stateDir, ec);

    int pipeFds[2]{-1, -1};
    if (::pipe2(pipeFds, O_CLOEXEC) != 0) {
        return false;
    }

    std::string stateDirStr = stateDir.string();
    std::string tcpStr = std::to_string(tcpPort_);
    std::string udpStr = std::to_string(udpPort_);
    std::string ppidStr = std::to_string(::getpid());
    std::string binPath = binaryPath_;
    std::string hn = hostname_;
    std::string sec = secret_;

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipeFds[0]);
        ::close(pipeFds[1]);
        HostLogger::shared().warn("[tsbridge] fork() failed");
        return false;
    }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        ::close(pipeFds[0]);
        int devNull = ::open("/dev/null", O_RDONLY);
        if (devNull >= 0) {
            ::dup2(devNull, STDIN_FILENO);
            if (devNull > 2) ::close(devNull);
        }
        ::dup2(pipeFds[1], STDOUT_FILENO);
        ::dup2(pipeFds[1], STDERR_FILENO);
        ::close(pipeFds[1]);
        ::setenv("DESK2XR_TSBRIDGE_SECRET", sec.c_str(), 1);
        const char* argv[] = {
            binPath.c_str(),
            "--state-dir", stateDirStr.c_str(),
            "--hostname", hn.c_str(),
            "--target-tcp", tcpStr.c_str(),
            "--target-udp", udpStr.c_str(),
            "--parent-pid", ppidStr.c_str(),
            nullptr
        };
        ::execv(binPath.c_str(), const_cast<char* const*>(argv));
        _exit(127);
    }
    ::close(pipeFds[1]);

    uint16_t ctrlPort = 0;
    std::string lineBuf;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    char ch[256];
    while (std::chrono::steady_clock::now() < deadline && !stop_.load(std::memory_order_acquire)) {
        struct pollfd pfd{};
        pfd.fd = pipeFds[0];
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, 100);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            ssize_t got = ::read(pipeFds[0], ch, sizeof(ch));
            if (got > 0) {
                lineBuf.append(ch, static_cast<size_t>(got));
                size_t pos = lineBuf.find("DESK2XR_TSBRIDGE_CTRL_PORT=");
                if (pos != std::string::npos) {
                    ctrlPort = static_cast<uint16_t>(std::atoi(lineBuf.c_str() + pos + 27));
                    if (ctrlPort > 0) break;
                }
            } else {
                break;
            }
        } else if (pr == 0) {
            int st = 0;
            if (::waitpid(pid, &st, WNOHANG) == pid) {
                pid = -1;
                break;
            }
        } else {
            break;
        }
    }
    if (ctrlPort == 0) {
        if (pid > 0) {
            ::kill(pid, SIGTERM);
            int st = 0;
            ::waitpid(pid, &st, 0);
        }
        ::close(pipeFds[0]);
        HostLogger::shared().warn("[tsbridge] sidecar did not report control port; output=" + lineBuf.substr(0, 200));
        std::lock_guard<std::mutex> lk(mtx_);
        status_.error = "ctrl_port_timeout";
        return false;
    }

    int drainFd = pipeFds[0];
    std::thread([drainFd]() {
        char drainBuf[512];
        while (::read(drainFd, drainBuf, sizeof(drainBuf)) > 0) {}
        ::close(drainFd);
    }).detach();

    {
        std::lock_guard<std::mutex> lk(mtx_);
        childPid_ = pid;
        ctrlPort_ = ctrlPort;
        status_.mode = "embedded";
        status_.backend_state = "Starting";
        status_.error.clear();
    }
    HostLogger::shared().info("[tsbridge] Started sidecar (pid=" + std::to_string(pid) +
                              " ctrl_port=" + std::to_string(ctrlPort) + ")");
    return true;
}

void TsBridgeSupervisor::stopChildProcess() {
    pid_t pid = -1;
    uint16_t ctrlPort = 0;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        pid = childPid_;
        ctrlPort = ctrlPort_;
        childPid_ = -1;
        ctrlPort_ = 0;
    }
    if (ctrlPort > 0) {
        std::string body;
        controlHttpRequest(ctrlPort, "POST", "/shutdown", body, 1000);
    }
    if (pid > 0) {
        bool exited = false;
        for (int i = 0; i < 12; ++i) {
            int st = 0;
            if (::waitpid(pid, &st, WNOHANG) == pid) {
                exited = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!exited) {
            ::kill(pid, SIGTERM);
            int st = 0;
            ::waitpid(pid, &st, 0);
        }
        HostLogger::shared().info("[tsbridge] Sidecar stopped");
    }
}

void TsBridgeSupervisor::supervisorLoop() {
    int backoffSec = 1;
    auto nextRetry = std::chrono::steady_clock::now();

    while (!stop_.load(std::memory_order_acquire)) {
        auto osIps = getOsTailscaleIPv4Addresses();
        if (!osIps.empty()) {
            stopChildProcess();
            {
                std::lock_guard<std::mutex> lk(mtx_);
                status_.mode = "os_tailscale";
                status_.backend_state = "Running";
                status_.tailscale_ip = osIps[0];
                status_.auth_url.clear();
                status_.error.clear();
            }
            backoffSec = 1;
            for (int i = 0; i < 20 && !stop_.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        if (!enabled_.load(std::memory_order_acquire)) {
            stopChildProcess();
            {
                std::lock_guard<std::mutex> lk(mtx_);
                status_.mode = "off";
                status_.backend_state = "Stopped";
                status_.tailscale_ip.clear();
                status_.auth_url.clear();
                status_.error.clear();
            }
            backoffSec = 1;
            for (int i = 0; i < 10 && !stop_.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        if (binaryPath_.empty()) {
            binaryPath_ = locateBinary();
            std::lock_guard<std::mutex> lk(mtx_);
            status_.binary_present = !binaryPath_.empty();
            if (binaryPath_.empty()) {
                status_.mode = "missing_binary";
                status_.backend_state = "Stopped";
                status_.error = "tsbridge_binary_missing";
            }
            if (binaryPath_.empty()) {
                for (int i = 0; i < 30 && !stop_.load(std::memory_order_acquire); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                continue;
            }
        }

        pid_t curPid = -1;
        uint16_t curCtrl = 0;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            curPid = childPid_;
            curCtrl = ctrlPort_;
        }

        bool alive = false;
        if (curPid > 0) {
            int st = 0;
            alive = (::waitpid(curPid, &st, WNOHANG) == 0);
        }
        if (!alive) {
            if (curPid > 0) {
                std::lock_guard<std::mutex> lk(mtx_);
                if (childPid_ == curPid) {
                    childPid_ = -1;
                    ctrlPort_ = 0;
                }
            }
            auto now = std::chrono::steady_clock::now();
            if (now >= nextRetry) {
                if (startChildProcess()) {
                    backoffSec = 1;
                } else {
                    nextRetry = now + std::chrono::seconds(backoffSec);
                    backoffSec = std::min(backoffSec * 2, 15);
                }
            }
            for (int i = 0; i < 10 && !stop_.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        if (curCtrl > 0) {
            std::string body;
            int code = controlHttpRequest(curCtrl, "GET", "/status", body, 2500);
            if (code == 200) {
                applySidecarStatusJson(body);
            }
        }
        for (int i = 0; i < 15 && !stop_.load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

} // namespace d2x
