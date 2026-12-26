#pragma once
#include <sys/types.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace d2x {

enum class InstallMode {
    Portable = 0,
    DebPackage = 1,
    ManualOnly = 2,
};

struct HostUpdateSnapshot {
    std::string currentVersion;
    std::string latestVersion;
    bool updateAvailable = false;
    bool manualUpdateRequired = false;
    std::string state = "idle";
    int progress = 0;
    std::string error;
    std::string releaseUrl = "https://github.com/Torch-Katsuragi/desk2xr/releases/latest";
    std::string hostArch;
    std::string assetName;
    std::string downloadUrl;
    std::string expectedSha256;
    uint64_t expectedSize = 0;
    InstallMode installMode = InstallMode::ManualOnly;

    std::string toJsonFields() const;
};

class HostUpdater {
public:
    static HostUpdater& shared();

    HostUpdateSnapshot snapshot();
    HostUpdateSnapshot checkBlocking(int timeoutSec = 5);
    void checkAsync();
    void startBackgroundChecker();
    void stop();

    void setOriginalArgs(int argc, char** argv);
    bool startApplyUpdateAsync();
    int applyUpdateBlockingForCli();

    static bool isNewerSemver(const std::string& candidate, const std::string& current);
    static std::string sha256BytesHex(const void* data, size_t len);
    static std::string sha256FileHex(const std::string& filePath);
    static std::string normalizeSha256Digest(const std::string& rawDigest);

    static InstallMode detectInstallModeForPath(
        const std::string& exePath,
        bool dirWritable,
        bool isDpkgManaged,
        bool hasApplyHelper,
        bool hasPkexec,
        bool hasGuiDisplay
    );
    static InstallMode detectInstallMode();

    static bool parseReleaseJson(
        const std::string& json,
        const std::string& currentVer,
        const std::string& hostArch,
        InstallMode mode,
        HostUpdateSnapshot& outSnap
    );

    static int runRelaunchHelper(
        pid_t oldPid,
        const std::string& exePath,
        const std::vector<std::string>& origArgs
    );

private:
    HostUpdater();
    ~HostUpdater();

    void backgroundLoop();
    void performCheckOnce(bool isBackground, int timeoutSec);
    void runDownloadAndInstall(HostUpdateSnapshot job);
    void setPhase(const std::string& phase, int progress = -1, const std::string* err = nullptr);
    void failUpdate(const std::string& errCode);

    std::mutex mu_;
    HostUpdateSnapshot state_;
    std::vector<std::string> origArgs_;

    std::atomic<bool> running_{false};
    std::atomic<bool> checkInFlight_{false};
    std::mutex bgMu_;
    std::condition_variable bgCv_;
    std::thread bgThread_;
    std::thread applyThread_;
};

} // namespace d2x
