#pragma once

#include <windows.h>
#include <shellapi.h>
#include <array>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "app_storage.h"
#include "app_identity.h"
#include "display_switch.h"
#include "keyboard_router.h"
#include "native_hook_controller.h"
#include "startup_registration.h"
#include "updater.h"

struct AppOptions {
    bool background{};
    bool preview{};
    bool dryRun{};
    bool selfTest{};
    DWORD waitPid{};
    std::filesystem::path reportPath;
};

// One instance owns the UI thread, all windows and the keyboard hook. Windows
// carry the owning instance in GWLP_USERDATA; only the global hook needs a bridge.
class Application final {
  public:
    explicit Application(AppOptions options);
    ~Application();
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;
    int Run(HINSTANCE instance);

  private:
    static constexpr auto kSettingsClass = winpplus::kSettingsClass;
    static constexpr auto kMenuClass = winpplus::kMenuClass;
    static constexpr auto kTrayClass = winpplus::kTrayClass;
    static constexpr UINT kTrayEvent = WM_APP + 11, kShowSettings = WM_APP + 10;
    static constexpr UINT kKeyAction = WM_APP + 20, kFocusCheck = WM_APP + 21;
    static constexpr UINT kMaskStart = WM_APP + 22, kResetKeys = WM_APP + 23, kUpdateChanged = WM_APP + 24;
    static constexpr ULONG_PTR kInputTag = 0x57505011;
    static constexpr std::array<int, 8> kSettingsControls{104, 100, 101, 102, 103, 108, 106, 107};
    static Application* keyboardOwner;

    static Application* WindowOwner(HWND hwnd, UINT msg, LPARAM lp);
    static LRESULT CALLBACK SettingsCallback(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK MenuCallback(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK TrayCallback(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK KeyboardCallback(int code, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK SettingButtonCallback(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static void CALLBACK DesktopSwitchCallback(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG idObject,
                                               LONG idChild, DWORD eventThread, DWORD eventTime);
    static UINT DpiForMonitor(HMONITOR monitor);
    static bool IsShellSurface(HWND window);
    static void RoundWindow(HWND hwnd);
    static void MaskStartMenu();

    const wchar_t* Tr(const wchar_t* zh, const wchar_t* en) const;
    bool RegisterWindows(HINSTANCE instance);
    void RepaintMenus();
    void RefreshSettings();
    void RefreshStartupState();
    const wchar_t* StartupHint() const;
    void SetSettingsHover(int id);
    void SetStatus(const std::wstring& text);
    void SaveConfig();
    void LoadConfig();
    HMONITOR ActiveMonitor(bool foregroundFirst);
    void CloseMenu(bool resetChord = false);
    void CommitSelection(bool releasedWin);
    void ShowMenu(bool visualPreview = false);
    void ChangeSelection(int delta);
    void ConfigureModes();
    void ResetKeyboardState();
    bool StartKeyboardHook();
    void StopKeyboardHook();
    void ActivateSetting(int id);
    void ApplyLanguage(bool useChinese);
    void LayoutControls(HWND hwnd);
    void ShowSettings();
    void SyncUpdateStatus();
    void TriggerUpdateRestart(bool reopenSettings);
    void SetUpdateViewForTest(const winpplus::updater::UpdateStatusView& view);
    bool AddTrayIcon();
    void Tick();
    int RunSelfTests();
    LRESULT MenuProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT KeyboardProc(int code, WPARAM wp, LPARAM lp);
    LRESULT SettingButtonProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT SettingsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT TrayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    AppOptions options_;
    std::filesystem::path selfTestRoot_;
    AppStorage storage;
    StartupRegistration startup;
    StartupInfo startupInfo;
    ULONGLONG nextStartupCheck{};
    DisplaySwitch displaySwitch;
    HWND trayWindow{}, settingsWindow{}, menuWindow{};
    HHOOK keyboardHook{};
    HICON appIcon{}, trayIcon{};
    HANDLE instanceMutex{};
    WNDPROC buttonProc{};
    decltype(&Shell_NotifyIconW) notifyIconFn = &Shell_NotifyIconW;
    decltype(&SetForegroundWindow) foregroundFn = &SetForegroundWindow;
    decltype(&MaskStartMenu) maskStartFn = &Application::MaskStartMenu;
    bool trayIconAdded{};
    bool showTrayIcon = true;
    bool wtsRegistered{};
    std::vector<HWND> menus;
    std::mutex routerMutex;
    KeyboardRouter router;
    std::thread hookThread;
    DWORD hookThreadId{};
    bool hookInstalled{};
    std::unique_ptr<NativeHookController> nativeHook;
    std::unique_ptr<winpplus::updater::UpdateCoordinator> updater;
    winpplus::updater::UpdateStatusView updateView;
    bool chinese = true, customMode = true, optimizeMode = false;
    bool dryRun{}, selfTest{}, previewMenu{}, menuPreviewSession{};
    bool closingMenu{}, openingMenu{}, hoverEnabled{}, menuCycled{};
    int selected = -1, currentMode = -1, hovered = -1, settingsHover = -1;
    HWND hoveredMenu{}, pressedMenu{};
    int pressedTarget = -2;
    POINT initialCursor{};
    HMONITOR triggerMonitor{};
    HMONITOR nativeTriggerMonitor{};
    ULONGLONG nativeFastUntil{};
    std::wstring statusText;
};
