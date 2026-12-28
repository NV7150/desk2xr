#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "discovery.hpp"
#include "net_http_io.hpp"
#include "text_json_win.hpp"
#include "logger_win.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace desk2xr {

struct TsBridgeStatus {
    bool enabled = false;
    bool binary_present = false;
    std::string mode = "off"; // "off", "os_tailscale", "embedded", "missing_binary"
    std::string backend_state = "Stopped";
    std::string tailscale_ip;
    std::string auth_url;
    std::string hostname;
    std::string error;

    std::string to_json() const {
        std::ostringstream oss;
        oss << "{\"ok\":true"
            << ",\"enabled\":" << (enabled ? "true" : "false")
            << ",\"binary_present\":" << (binary_present ? "true" : "false")
            << ",\"mode\":\"" << json_escape(mode) << "\""
            << ",\"backend_state\":\"" << json_escape(backend_state) << "\""
            << ",\"tailscale_ip\":\"" << json_escape(tailscale_ip) << "\""
            << ",\"auth_url\":\"" << json_escape(auth_url) << "\""
            << ",\"hostname\":\"" << json_escape(hostname) << "\""
            << ",\"error\":\"" << json_escape(error) << "\""
            << "}";
        return oss.str();
    }
};

class TsBridgeSupervisor {
public:
    TsBridgeSupervisor() : m_secret(random_hex(32)) {}

    ~TsBridgeSupervisor() {
        stop();
    }

    static std::string sanitize_hostname(const std::string& raw) {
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
        if (out.empty()) out = "pc";
        return "desk2xr-" + out;
    }

    static bool verify_bridge_headers_static(
        const std::string& expectedSecret,
        const std::string& secretHdr,
        const std::string& peerHdr,
        std::string& outPeerIp
    ) {
        if (expectedSecret.size() < 16 || secretHdr.empty() || peerHdr.empty()) return false;
        if (!constant_time_equals(expectedSecret, secretHdr)) return false;
        if (!is_tailscale_cgnat_ip(peerHdr)) return false;
        outPeerIp = peerHdr;
        return true;
    }

    bool verify_bridge_headers(
        const std::string& secretHdr,
        const std::string& peerHdr,
        std::string& outPeerIp
    ) const {
        return verify_bridge_headers_static(m_secret, secretHdr, peerHdr, outPeerIp);
    }

    void start(const std::string& dataDir, const std::string& serverName, uint16_t tcpPort, uint16_t udpPort, bool enabled) {
        stop();
        m_dataDir = dataDir;
        m_hostname = sanitize_hostname(serverName);
        m_tcpPort = tcpPort;
        m_udpPort = udpPort;
        m_binaryPathW = locate_tsbridge_binary(dataDir);
        m_enabled.store(enabled, std::memory_order_release);
        m_stop.store(false, std::memory_order_release);

        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_status = {};
            m_status.enabled = enabled;
            m_status.binary_present = !m_binaryPathW.empty();
            m_status.hostname = m_hostname;
            auto osIps = get_os_tailscale_ipv4_addresses();
            if (!osIps.empty()) {
                m_status.mode = "os_tailscale";
                m_status.backend_state = "Running";
                m_status.tailscale_ip = osIps[0];
            } else if (!enabled) {
                m_status.mode = "off";
                m_status.backend_state = "Stopped";
            } else if (m_binaryPathW.empty()) {
                m_status.mode = "missing_binary";
                m_status.backend_state = "Stopped";
            }
        }

        m_thread = std::thread([this]() { supervisor_loop(); });
    }

    void stop() {
        m_stop.store(true, std::memory_order_release);
        if (m_thread.joinable()) {
            m_thread.join();
        }
        stop_child_process();
    }

    void set_enabled(bool enabled) {
        m_enabled.store(enabled, std::memory_order_release);
        std::lock_guard<std::mutex> lock(m_mtx);
        m_status.enabled = enabled;
        if (!enabled && m_status.mode != "os_tailscale") {
            m_status.mode = "off";
            m_status.backend_state = "Stopped";
            m_status.tailscale_ip.clear();
            m_status.auth_url.clear();
            m_status.error.clear();
        }
    }

    bool is_enabled() const {
        return m_enabled.load(std::memory_order_acquire);
    }

    TsBridgeStatus snapshot() {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_status;
    }

    std::string active_tailscale_ip() {
        std::lock_guard<std::mutex> lock(m_mtx);
        if (m_status.backend_state == "Running" && is_tailscale_cgnat_ip(m_status.tailscale_ip)) {
            return m_status.tailscale_ip;
        }
        return {};
    }

    std::string status_json() {
        return snapshot().to_json();
    }

    bool trigger_login(std::string& outAuthUrl, std::string& outErr) {
        outAuthUrl.clear();
        outErr.clear();
        set_enabled(true);

        // Wait briefly for sidecar control port if just enabled.
        uint16_t ctrlPort = 0;
        for (int i = 0; i < 40; ++i) {
            {
                std::lock_guard<std::mutex> lock(m_mtx);
                if (m_status.mode == "os_tailscale") {
                    return true;
                }
                if (m_status.mode == "missing_binary") {
                    outErr = "tsbridge_binary_missing";
                    return false;
                }
                ctrlPort = m_ctrlPort;
            }
            if (ctrlPort != 0) break;
            if (m_stop.load(std::memory_order_acquire)) {
                outErr = "stopping";
                return false;
            }
            Sleep(150);
        }
        if (ctrlPort == 0) {
            outErr = "tsbridge_start_timeout";
            return false;
        }

        std::string respBody;
        int httpCode = control_http_request(ctrlPort, "POST", "/login", respBody, 13000);
        if (httpCode != 200) {
            outErr = respBody.empty() ? "login_request_failed" : extract_json_str_val(respBody, "error");
            if (outErr.empty()) outErr = "login_http_" + std::to_string(httpCode);
            return false;
        }
        apply_sidecar_status_json(respBody);
        outAuthUrl = extract_json_str_val(respBody, "auth_url");
        return true;
    }

    bool trigger_logout(std::string& outErr) {
        outErr.clear();
        uint16_t ctrlPort = 0;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            ctrlPort = m_ctrlPort;
            if (m_status.mode == "os_tailscale") {
                outErr = "managed_by_os_tailscale";
                return false;
            }
        }
        if (ctrlPort == 0) return true;
        std::string respBody;
        int httpCode = control_http_request(ctrlPort, "POST", "/logout", respBody, 9000);
        if (httpCode != 200) {
            outErr = "logout_http_" + std::to_string(httpCode);
            return false;
        }
        apply_sidecar_status_json(respBody);
        return true;
    }

    static std::wstring locate_tsbridge_binary(const std::string& dataDir) {
        wchar_t exeBuf[MAX_PATH]{};
        DWORD n = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
        std::wstring exeDir(exeBuf, n);
        size_t sl = exeDir.find_last_of(L"\\/");
        if (sl != std::wstring::npos) exeDir.resize(sl);

        std::vector<std::wstring> cands;
        cands.push_back(exeDir + L"\\tsbridge\\desk2xr-tsbridge.exe");
        if (!dataDir.empty()) {
            cands.push_back(utf8_to_wide(dataDir) + L"\\tsbridge\\desk2xr-tsbridge.exe");
        }
        for (const auto& p : cands) {
            DWORD attr = GetFileAttributesW(p.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                return p;
            }
        }
        return {};
    }

private:
    static std::vector<wchar_t> build_child_env_block(const std::string& secret) {
        std::vector<wchar_t> block;
        LPWCH curEnv = GetEnvironmentStringsW();
        if (curEnv) {
            const wchar_t* p = curEnv;
            while (*p) {
                std::wstring entry(p);
                size_t eq = entry.find(L'=');
                bool skip = false;
                if (eq != std::wstring::npos) {
                    std::wstring key = entry.substr(0, eq);
                    if (_wcsicmp(key.c_str(), L"DESK2XR_TSBRIDGE_SECRET") == 0) {
                        skip = true;
                    }
                }
                if (!skip) {
                    block.insert(block.end(), entry.begin(), entry.end());
                    block.push_back(L'\0');
                }
                p += entry.size() + 1;
            }
            FreeEnvironmentStringsW(curEnv);
        }
        std::wstring secretEntry = L"DESK2XR_TSBRIDGE_SECRET=" + utf8_to_wide(secret);
        block.insert(block.end(), secretEntry.begin(), secretEntry.end());
        block.push_back(L'\0');
        block.push_back(L'\0');
        return block;
    }

    int control_http_request(uint16_t port, const char* method, const char* path, std::string& outBody, DWORD timeoutMs = 3000) {
        outBody.clear();
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return -1;

        DWORD tv = timeoutMs;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            closesocket(s);
            return -1;
        }

        std::ostringstream req;
        req << method << " " << path << " HTTP/1.1\r\n"
            << "Host: 127.0.0.1:" << port << "\r\n"
            << "X-Desk2XR-TsBridge-Secret: " << m_secret << "\r\n"
            << "Content-Length: 0\r\n"
            << "Connection: close\r\n\r\n";
        std::string reqStr = req.str();
        if (!send_all(s, reqStr.data(), reqStr.size())) {
            closesocket(s);
            return -1;
        }

        std::string raw;
        char buf[2048];
        while (raw.size() < 65536) {
            int n = recv(s, buf, sizeof(buf), 0);
            if (n <= 0) break;
            raw.append(buf, n);
        }
        closesocket(s);

        size_t hdrEnd = raw.find("\r\n\r\n");
        if (hdrEnd == std::string::npos) return -1;
        size_t sp1 = raw.find(' ');
        if (sp1 == std::string::npos || sp1 > hdrEnd) return -1;
        int code = std::atoi(raw.c_str() + sp1 + 1);
        outBody = raw.substr(hdrEnd + 4);
        return code;
    }

    void apply_sidecar_status_json(const std::string& body) {
        std::string bs = extract_json_str_val(body, "backend_state");
        std::string ip = extract_json_str_val(body, "tailscale_ip");
        std::string authUrl = extract_json_str_val(body, "auth_url");
        std::string hn = extract_json_str_val(body, "hostname");
        std::string err = extract_json_str_val(body, "error");

        std::lock_guard<std::mutex> lock(m_mtx);
        if (!bs.empty()) m_status.backend_state = bs;
        m_status.tailscale_ip = ip;
        m_status.auth_url = authUrl;
        if (!hn.empty()) m_status.hostname = hn;
        m_status.error = err;
    }

    bool start_child_process() {
        stop_child_process();
        if (m_binaryPathW.empty()) return false;

        std::wstring stateDirW = utf8_to_wide(m_dataDir) + L"\\tsnet-state";
        CreateDirectoryW(stateDirW.c_str(), nullptr);

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE hRead = nullptr, hWrite = nullptr;
        if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
            return false;
        }
        SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

        std::wstring cmdLine = L"\"" + m_binaryPathW + L"\""
            + L" --state-dir \"" + stateDirW + L"\""
            + L" --hostname \"" + utf8_to_wide(m_hostname) + L"\""
            + L" --target-tcp " + std::to_wstring(m_tcpPort)
            + L" --target-udp " + std::to_wstring(m_udpPort)
            + L" --parent-pid " + std::to_wstring(GetCurrentProcessId());

        auto envBlock = build_child_env_block(m_secret);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hWrite;
        si.hStdError = hWrite;
        si.hStdInput = nullptr;

        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessW(
            m_binaryPathW.c_str(),
            cmdLine.data(),
            nullptr,
            nullptr,
            TRUE,
            CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
            envBlock.data(),
            nullptr,
            &si,
            &pi
        );
        CloseHandle(hWrite);
        if (!ok) {
            DWORD err = GetLastError();
            CloseHandle(hRead);
            DESK2XR_LOG_WARN("[tsbridge] CreateProcessW failed (err=%lu)", static_cast<unsigned long>(err));
            std::lock_guard<std::mutex> lock(m_mtx);
            m_status.error = "spawn_failed_" + std::to_string(err);
            return false;
        }
        CloseHandle(pi.hThread);

        uint16_t ctrlPort = 0;
        std::string lineBuf;
        DWORD startTick = GetTickCount();
        while (GetTickCount() - startTick < 8000 && !m_stop.load(std::memory_order_acquire)) {
            DWORD avail = 0;
            if (!PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr)) break;
            if (avail > 0) {
                char ch[256];
                DWORD toRead = std::min<DWORD>(avail, sizeof(ch));
                DWORD got = 0;
                if (ReadFile(hRead, ch, toRead, &got, nullptr) && got > 0) {
                    lineBuf.append(ch, got);
                    size_t pos = lineBuf.find("DESK2XR_TSBRIDGE_CTRL_PORT=");
                    if (pos != std::string::npos) {
                        ctrlPort = static_cast<uint16_t>(std::atoi(lineBuf.c_str() + pos + 27));
                        if (ctrlPort > 0) break;
                    }
                }
            } else {
                if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) {
                    break;
                }
            }
        }
        CloseHandle(hRead);

        if (ctrlPort == 0) {
            TerminateProcess(pi.hProcess, 0);
            CloseHandle(pi.hProcess);
            DESK2XR_LOG_WARN("[tsbridge] sidecar did not report control port; output=%.200s", lineBuf.c_str());
            std::lock_guard<std::mutex> lock(m_mtx);
            m_status.error = "ctrl_port_timeout";
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_proc = pi.hProcess;
            m_ctrlPort = ctrlPort;
            m_status.mode = "embedded";
            m_status.backend_state = "Starting";
            m_status.error.clear();
        }
        DESK2XR_LOG_INFO("[tsbridge] Started sidecar (pid=%lu ctrl_port=%u)",
                         static_cast<unsigned long>(pi.dwProcessId), static_cast<unsigned>(ctrlPort));
        return true;
    }

    void stop_child_process() {
        HANDLE proc = nullptr;
        uint16_t ctrlPort = 0;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            proc = m_proc;
            ctrlPort = m_ctrlPort;
            m_proc = nullptr;
            m_ctrlPort = 0;
        }
        if (ctrlPort > 0) {
            std::string body;
            control_http_request(ctrlPort, "POST", "/shutdown", body, 1000);
        }
        if (proc) {
            if (WaitForSingleObject(proc, 1200) != WAIT_OBJECT_0) {
                TerminateProcess(proc, 0);
                WaitForSingleObject(proc, 1000);
            }
            CloseHandle(proc);
            DESK2XR_LOG_INFO("[tsbridge] Sidecar stopped");
        }
    }

    void supervisor_loop() {
        int backoffSec = 1;
        auto nextRetry = std::chrono::steady_clock::now();

        while (!m_stop.load(std::memory_order_acquire)) {
            auto osIps = get_os_tailscale_ipv4_addresses();
            if (!osIps.empty()) {
                stop_child_process();
                {
                    std::lock_guard<std::mutex> lock(m_mtx);
                    m_status.mode = "os_tailscale";
                    m_status.backend_state = "Running";
                    m_status.tailscale_ip = osIps[0];
                    m_status.auth_url.clear();
                    m_status.error.clear();
                }
                backoffSec = 1;
                for (int i = 0; i < 20 && !m_stop.load(std::memory_order_acquire); ++i) Sleep(100);
                continue;
            }

            bool en = m_enabled.load(std::memory_order_acquire);
            if (!en) {
                stop_child_process();
                {
                    std::lock_guard<std::mutex> lock(m_mtx);
                    m_status.mode = "off";
                    m_status.backend_state = "Stopped";
                    m_status.tailscale_ip.clear();
                    m_status.auth_url.clear();
                    m_status.error.clear();
                }
                backoffSec = 1;
                for (int i = 0; i < 10 && !m_stop.load(std::memory_order_acquire); ++i) Sleep(100);
                continue;
            }

            if (m_binaryPathW.empty()) {
                m_binaryPathW = locate_tsbridge_binary(m_dataDir);
                std::lock_guard<std::mutex> lock(m_mtx);
                m_status.binary_present = !m_binaryPathW.empty();
                if (m_binaryPathW.empty()) {
                    m_status.mode = "missing_binary";
                    m_status.backend_state = "Stopped";
                    m_status.error = "tsbridge_binary_missing";
                }
                if (m_binaryPathW.empty()) {
                    for (int i = 0; i < 30 && !m_stop.load(std::memory_order_acquire); ++i) Sleep(100);
                    continue;
                }
            }

            HANDLE curProc = nullptr;
            uint16_t curCtrl = 0;
            {
                std::lock_guard<std::mutex> lock(m_mtx);
                curProc = m_proc;
                curCtrl = m_ctrlPort;
            }

            bool alive = (curProc != nullptr && WaitForSingleObject(curProc, 0) == WAIT_TIMEOUT);
            if (!alive) {
                if (curProc != nullptr) {
                    stop_child_process();
                }
                auto now = std::chrono::steady_clock::now();
                if (now >= nextRetry) {
                    if (start_child_process()) {
                        backoffSec = 1;
                    } else {
                        nextRetry = now + std::chrono::seconds(backoffSec);
                        backoffSec = std::min(backoffSec * 2, 15);
                    }
                }
                for (int i = 0; i < 10 && !m_stop.load(std::memory_order_acquire); ++i) Sleep(100);
                continue;
            }

            if (curCtrl > 0) {
                std::string body;
                int code = control_http_request(curCtrl, "GET", "/status", body, 2500);
                if (code == 200) {
                    apply_sidecar_status_json(body);
                }
            }
            for (int i = 0; i < 15 && !m_stop.load(std::memory_order_acquire); ++i) Sleep(100);
        }
    }

    std::string m_secret;
    std::string m_dataDir;
    std::string m_hostname;
    std::wstring m_binaryPathW;
    uint16_t m_tcpPort = 49152;
    uint16_t m_udpPort = 49153;
    std::atomic<bool> m_enabled{ false };
    std::atomic<bool> m_stop{ false };
    std::thread m_thread;

    std::mutex m_mtx;
    HANDLE m_proc = nullptr;
    uint16_t m_ctrlPort = 0;
    TsBridgeStatus m_status;
};

} // namespace desk2xr
