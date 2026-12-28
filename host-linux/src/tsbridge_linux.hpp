#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <sys/types.h>

namespace d2x {

struct TsBridgeStatus {
    bool enabled = false;
    bool binary_present = false;
    std::string mode = "off"; // "off", "os_tailscale", "embedded", "missing_binary"
    std::string backend_state = "Stopped";
    std::string tailscale_ip;
    std::string auth_url;
    std::string hostname;
    std::string error;

    std::string toJson() const;
};

class TsBridgeSupervisor {
public:
    static TsBridgeSupervisor& shared();
    ~TsBridgeSupervisor();

    static std::string sanitizeHostname(const std::string& raw);
    static bool verifyBridgeHeadersStatic(
        const std::string& expectedSecret,
        const std::string& secretHdr,
        const std::string& peerHdr,
        std::string& outPeerIp
    );
    static std::string locateBinary();

    bool verifyBridgeHeaders(
        const std::string& secretHdr,
        const std::string& peerHdr,
        std::string& outPeerIp
    ) const;

    void start(const std::string& serverName, uint16_t tcpPort, uint16_t udpPort, bool enabled);
    void stop();
    void setEnabled(bool enabled);
    bool isEnabled() const;

    TsBridgeStatus snapshot();
    std::string activeTailscaleIp();
    std::string statusJson();

    bool triggerLogin(std::string& outAuthUrl, std::string& outErr);
    bool triggerLogout(std::string& outErr);

private:
    TsBridgeSupervisor();

    int controlHttpRequest(uint16_t port, const char* method, const char* path, std::string& outBody, int timeoutMs = 3000);
    void applySidecarStatusJson(const std::string& body);
    bool startChildProcess();
    void stopChildProcess();
    void supervisorLoop();

    std::string secret_;
    std::string hostname_ = "desk2xr-linux";
    std::string binaryPath_;
    uint16_t tcpPort_ = 49152;
    uint16_t udpPort_ = 49153;
    std::atomic<bool> enabled_{false};
    std::atomic<bool> stop_{false};
    std::thread thread_;

    std::mutex mtx_;
    pid_t childPid_ = -1;
    uint16_t ctrlPort_ = 0;
    TsBridgeStatus status_;
};

} // namespace d2x
