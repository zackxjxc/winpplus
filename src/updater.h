#pragma once

#include <windows.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace winpplus::updater {

inline constexpr wchar_t kDefaultManifestUrl[] =
    L"https://github.com/zackxjxc/winpplus/releases/latest/download/latest.json";
inline constexpr wchar_t kPlatformKey[] = L"windows-x86_64";

enum class UpdatePhase {
    Idle,
    Downloading,
    ReadyToRestart,
    NeedsElevation,
    Applying,
};

struct UpdateStatusView {
    UpdatePhase phase = UpdatePhase::Idle;
    std::wstring version;
    bool needsElevation{};
    std::optional<int> progress;
    std::optional<std::uint64_t> downloadedBytes;
    std::optional<std::uint64_t> totalBytes;
    std::optional<std::uint64_t> speedBps;

    bool VisibleInUi() const {
        return phase != UpdatePhase::Idle;
    }

    bool ReadyToApply() const {
        return phase == UpdatePhase::ReadyToRestart || phase == UpdatePhase::NeedsElevation;
    }
};

struct DownloadProgress {
    std::wstring version;
    std::uint64_t downloadedBytes{};
    std::optional<std::uint64_t> totalBytes;
    std::optional<int> progress;
    std::optional<std::uint64_t> speedBps;
};

struct PreparedUpdate {
    std::wstring version;
    bool needsElevation{};
    std::filesystem::path targetExe;
    std::filesystem::path stagedExe;
    std::filesystem::path cleanupDir;

    UpdateStatusView ToView() const {
        UpdateStatusView view;
        view.phase = needsElevation ? UpdatePhase::NeedsElevation : UpdatePhase::ReadyToRestart;
        view.version = version;
        view.needsElevation = needsElevation;
        return view;
    }
};

struct UpdateAsset {
    std::wstring filename;
    std::wstring sha256;
    std::uint64_t size{};
    std::wstring url;
};

struct UpdateManifest {
    std::wstring version;
    std::wstring publishedAt;
    std::wstring notes;
    UpdateAsset windowsX64;
    bool hasWindowsX64{};
};

bool ParseSemverTriple(std::wstring_view raw, std::array<std::uint64_t, 3>& out);
bool IsNewerVersion(std::wstring_view currentVersion, std::wstring_view candidateVersion);
bool ParseUpdateManifestJson(std::string_view jsonUtf8, UpdateManifest& out);

std::wstring NormalizeHttpProxyUrl(std::wstring_view raw);
std::wstring ParseWindowsProxyServer(std::wstring_view raw);
std::wstring DetectSystemProxyUrl();
std::wstring ResolveManifestUrl();

std::wstring Sha256Bytes(const void* data, std::size_t size);
std::wstring Sha256File(const std::filesystem::path& path);

bool CanWriteDirectory(const std::filesystem::path& directory);
void CleanupOldUpdateFiles(const std::filesystem::path& installDir, std::wstring_view keepSuffix = {});
bool ApplyStagedExecutable(const std::filesystem::path& stagedExe, const std::filesystem::path& targetExe,
                           std::wstring& errorOut);

bool CheckAndPrepareUpdate(std::wstring_view currentVersion, std::wstring_view manifestUrl,
                           std::wstring_view proxyUrl, const std::filesystem::path& dataRoot,
                           const std::filesystem::path& targetExe, bool canWriteInstall,
                           const std::atomic<bool>* cancelFlag,
                           const std::function<void(const DownloadProgress&)>& onProgress,
                           std::optional<PreparedUpdate>& preparedOut, std::wstring& errorOut);

bool RunElevatedApply(const std::filesystem::path& currentExe, const std::filesystem::path& stagedExe,
                      const std::filesystem::path& targetExe, std::wstring& errorOut);
void WaitForProcessExit(DWORD pid, DWORD maxWaitMs = 15000);
bool RelaunchUpdatedApp(const std::filesystem::path& targetExe, bool background, std::wstring& errorOut);
std::wstring FormatDownloadDetail(const UpdateStatusView& view, bool chinese);

class UpdateCoordinator final {
  public:
    UpdateCoordinator(std::filesystem::path dataRoot, std::filesystem::path currentExe, HWND notifyWindow,
                      UINT notifyMessage);
    ~UpdateCoordinator();
    UpdateCoordinator(const UpdateCoordinator&) = delete;
    UpdateCoordinator& operator=(const UpdateCoordinator&) = delete;

    void Start();
    void Stop();
    UpdateStatusView Snapshot() const;
    bool ApplyAndRelaunch(bool reopenSettings, std::wstring& errorOut);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace winpplus::updater
