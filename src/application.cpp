#include "application.h"
#include "modern_ui.h"

#include <shellapi.h>
#include <shellscalingapi.h>
#include <dwmapi.h>
#include <algorithm>
#include <utility>

namespace {
std::filesystem::path MakeSelfTestRoot(bool enabled) {
    if (!enabled)
        return {};
    wchar_t temp[MAX_PATH]{};
    GetTempPathW(ARRAYSIZE(temp), temp);
    return std::filesystem::path(temp) /
           (L"WinPPlus-SelfTest-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(GetTickCount64()));
}

void SetSessionNotification(HWND hwnd, bool enable, bool& registered) {
    if (!hwnd)
        return;
    HMODULE wts = LoadLibraryW(L"wtsapi32.dll");
    if (!wts)
        return;
    if (enable && !registered) {
        using RegisterFn = BOOL(WINAPI*)(HWND, DWORD);
        if (const auto reg = reinterpret_cast<RegisterFn>(GetProcAddress(wts, "WTSRegisterSessionNotification")))
            registered = reg(hwnd, 0) != FALSE;
    } else if (!enable && registered) {
        using UnregisterFn = BOOL(WINAPI*)(HWND);
        if (const auto unreg =
                reinterpret_cast<UnregisterFn>(GetProcAddress(wts, "WTSUnRegisterSessionNotification")))
            unreg(hwnd);
        registered = false;
    }
    FreeLibrary(wts);
}
} // namespace

Application* Application::keyboardOwner{};

Application::Application(AppOptions options)
    : options_(std::move(options)),
      selfTestRoot_(MakeSelfTestRoot(options_.selfTest)),
      storage(options_.selfTest ? AppStorage(selfTestRoot_) : AppStorage()),
      dryRun(options_.dryRun),
      selfTest(options_.selfTest),
      previewMenu(options_.preview) {
    keyboardOwner = this;
}

Application::~Application() {
    if (updater)
        updater->Stop();
    updater.reset();
    if (nativeHook)
        nativeHook->Enable(false);
    CloseMenu();
    StopKeyboardHook();
    if (settingsWindow)
        DestroyWindow(settingsWindow);
    if (trayWindow) {
        SetSessionNotification(trayWindow, false, wtsRegistered);
        KillTimer(trayWindow, 1);
        KillTimer(trayWindow, 2);
        if (trayIconAdded) {
            NOTIFYICONDATAW icon{sizeof(icon)};
            icon.hWnd = trayWindow;
            icon.uID = 1;
            notifyIconFn(NIM_DELETE, &icon);
        }
        DestroyWindow(trayWindow);
    }
    nativeHook.reset();
    if (appIcon)
        DestroyIcon(appIcon);
    if (trayIcon)
        DestroyIcon(trayIcon);
    if (instanceMutex)
        CloseHandle(instanceMutex);
    if (!selfTestRoot_.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(selfTestRoot_, ec);
    }
    keyboardOwner = nullptr;
}

Application* Application::WindowOwner(HWND hwnd, UINT msg, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    return reinterpret_cast<Application*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

LRESULT CALLBACK Application::SettingsCallback(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* app = WindowOwner(hwnd, msg, lp);
    return app ? app->SettingsProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK Application::MenuCallback(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* app = WindowOwner(hwnd, msg, lp);
    return app ? app->MenuProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK Application::TrayCallback(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* app = WindowOwner(hwnd, msg, lp);
    return app ? app->TrayProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK Application::KeyboardCallback(int code, WPARAM wp, LPARAM lp) {
    return keyboardOwner ? keyboardOwner->KeyboardProc(code, wp, lp) : CallNextHookEx(nullptr, code, wp, lp);
}

void CALLBACK Application::DesktopSwitchCallback(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) {
    if (keyboardOwner && keyboardOwner->trayWindow)
        PostMessageW(keyboardOwner->trayWindow, kResetKeys, 0, 0);
}

LRESULT CALLBACK Application::SettingButtonCallback(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* app = WindowOwner(GetParent(hwnd), 0, 0);
    return app ? app->SettingButtonProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

bool Application::RegisterWindows(HINSTANCE instance) {
    WNDCLASSW wc{};
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = appIcon;
    wc.lpfnWndProc = SettingsCallback;
    wc.lpszClassName = kSettingsClass;
    if (!RegisterClassW(&wc))
        return false;
    wc.lpfnWndProc = MenuCallback;
    wc.lpszClassName = kMenuClass;
    if (!RegisterClassW(&wc))
        return false;
    wc.lpfnWndProc = TrayCallback;
    wc.lpszClassName = kTrayClass;
    wc.style = 0;
    return RegisterClassW(&wc) != 0;
}

const wchar_t* Application::Tr(const wchar_t* zh, const wchar_t* en) const {
    return chinese ? zh : en;
}

void Application::SetStatus(const std::wstring& text) {
    if (text == statusText)
        return;
    statusText = text;
    RefreshSettings();
}

void Application::SaveConfig() {
    if (!selfTest && !storage.Save({chinese, customMode, optimizeMode, showTrayIcon}))
        SetStatus(Tr(L"无法保存设置", L"Could not save settings"));
}

void Application::LoadConfig() {
    const auto settings = storage.Load();
    chinese = settings.chinese;
    customMode = settings.custom;
    optimizeMode = settings.native;
    showTrayIcon = settings.showTrayIcon;
    RefreshStartupState();
}

UINT Application::DpiForMonitor(HMONITOR monitor) {
    UINT x = 96, y = 96;
    if (FAILED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &x, &y)))
        x = 96;
    return x;
}

bool Application::IsShellSurface(HWND window) {
    if (!window) return false;
    HWND root = GetAncestor(window, GA_ROOT);
    if (!root) root = window;
    if (root == GetShellWindow() || root == GetDesktopWindow()) return true;
    wchar_t cls[128]{};
    GetClassNameW(root, cls, ARRAYSIZE(cls));
    return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0;
}

HMONITOR Application::ActiveMonitor(bool foregroundFirst) {
    HWND foreground = GetForegroundWindow();
    if (foregroundFirst && foreground && foreground != settingsWindow && foreground != menuWindow &&
        !IsShellSurface(foreground) && !(nativeHook && nativeHook->IsProjectionWindow(foreground)))
        return MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST);
    POINT point{};
    if (GetCursorPos(&point))
        return MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST);
    return MonitorFromWindow(foreground, MONITOR_DEFAULTTOPRIMARY);
}

void Application::RoundWindow(HWND hwnd) {
    const DWORD round = 2;
    DwmSetWindowAttribute(hwnd, 33, &round, sizeof(round));
    const BOOL dark = FALSE;
    DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
}

void Application::MaskStartMenu() {
    INPUT input[2]{};
    for (auto& event : input) {
        event.type = INPUT_KEYBOARD;
        // A modifier-only pair suppresses the bare-Win Start action without
        // delivering an unhandled function key (and possible alert) to the app.
        event.ki.wVk = VK_LCONTROL;
        event.ki.dwExtraInfo = kInputTag;
    }
    input[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, input, sizeof(INPUT));
}

LRESULT Application::KeyboardProc(int code, WPARAM wp, LPARAM lp) {
    if (code < 0)
        return CallNextHookEx(keyboardHook, code, wp, lp);
    const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
    if (key->dwExtraInfo == kInputTag)
        return CallNextHookEx(keyboardHook, code, wp, lp);
    const bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN, up = wp == WM_KEYUP || wp == WM_SYSKEYUP;
    if (!down && !up)
        return CallNextHookEx(keyboardHook, code, wp, lp);
    KeyDecision decision{};
    bool cancelNative = false;
    HMONITOR routeMonitor{};
    {
        std::lock_guard<std::mutex> lock(routerMutex);
        decision = selfTest ? router.Feed(key->vkCode, down) : router.FeedLive(key->vkCode, down);
        if (optimizeMode && down &&
            ((router.WinHeld() && !KeyboardRouter::IsModifierOrProjectionKey(key->vkCode)) ||
             key->vkCode == VK_ESCAPE)) {
            router.CancelNativeGesture();
            nativeTriggerMonitor = nullptr;
            cancelNative = true;
        }
        if (decision.action == KeyAction::NativeRoute) {
            if (decision.beginNativeRoute || !nativeTriggerMonitor)
                nativeTriggerMonitor = ActiveMonitor(true);
            routeMonitor = nativeTriggerMonitor;
        }
        if (up && !router.WinHeld())
            nativeTriggerMonitor = nullptr;
        if (decision.action == KeyAction::Open)
            triggerMonitor = ActiveMonitor(false);
    }
    if (cancelNative && nativeHook) {
        nativeHook->RouteTo(nullptr);
        nativeFastUntil = 0;
        if (trayWindow)
            KillTimer(trayWindow, 2);
    }
    if (decision.action == KeyAction::NativeRoute && nativeHook) {
        nativeHook->RouteTo(routeMonitor);
        // Only the opening gesture needs a short, faster poll. Keep the normal
        // background timer at 250 ms when no native menu is being opened.
        nativeFastUntil = GetTickCount64() + 2000;
        if (trayWindow)
            SetTimer(trayWindow, 2, 16, nullptr);
    }
    if (decision.maskStart && !selfTest && trayWindow)
        PostMessageW(trayWindow, kMaskStart, 0, 0);
    if (decision.action != KeyAction::None && decision.action != KeyAction::NativeRoute && trayWindow)
        PostMessageW(trayWindow, kKeyAction, static_cast<WPARAM>(decision.action), 0);
    return decision.consume ? 1 : CallNextHookEx(keyboardHook, code, wp, lp);
}

bool Application::StartKeyboardHook() {
    if (hookInstalled)
        return true;
    StopKeyboardHook();
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready)
        return false;
    bool installed = false;
    try {
        hookThread = std::thread([this, ready, &installed]() {
            MSG msg{};
            PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
            hookThreadId = GetCurrentThreadId();
            keyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardCallback, GetModuleHandleW(nullptr), 0);
            installed = keyboardHook != nullptr;
            HWINEVENTHOOK desktopHook{};
            if (installed) {
                desktopHook = SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH, nullptr,
                                              DesktopSwitchCallback, 0, 0, WINEVENT_OUTOFCONTEXT);
            }
            SetEvent(ready);
            if (!installed)
                return;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (desktopHook)
                UnhookWinEvent(desktopHook);
            if (keyboardHook) {
                UnhookWindowsHookEx(keyboardHook);
                keyboardHook = nullptr;
            }
        });
    } catch (...) {
        CloseHandle(ready);
        return false;
    }
    WaitForSingleObject(ready, INFINITE);
    CloseHandle(ready);
    hookInstalled = installed;
    if (!hookInstalled)
        StopKeyboardHook();
    return hookInstalled;
}

void Application::StopKeyboardHook() {
    if (hookThread.joinable()) {
        if (hookThreadId)
            PostThreadMessageW(hookThreadId, WM_QUIT, 0, 0);
        hookThread.join();
    }
    hookThreadId = 0;
    hookInstalled = false;
    if (keyboardHook) {
        UnhookWindowsHookEx(keyboardHook);
        keyboardHook = nullptr;
    }
}

void Application::ResetKeyboardState() {
    {
        std::lock_guard<std::mutex> lock(routerMutex);
        router.ResetKeys();
        nativeTriggerMonitor = nullptr;
    }
    nativeFastUntil = 0;
    if (trayWindow)
        KillTimer(trayWindow, 2);
    if (nativeHook)
        nativeHook->RouteTo(nullptr);
    if (menuWindow)
        CloseMenu(true);
}

void Application::ConfigureModes() {
    CloseMenu();
    nativeFastUntil = 0;
    if (trayWindow)
        KillTimer(trayWindow, 2);
    {
        std::lock_guard<std::mutex> lock(routerMutex);
        nativeTriggerMonitor = nullptr;
        router.Mode(customMode, optimizeMode);
        if (!selfTest)
            router.Synchronize();
    }
    if (nativeHook)
        nativeHook->Enable(optimizeMode);
    if (!selfTest && (customMode || optimizeMode) && !hookInstalled)
        StartKeyboardHook();
    if (!customMode && !optimizeMode && hookInstalled)
        StopKeyboardHook();
    if (!selfTest && (customMode || optimizeMode) && !hookInstalled) {
        customMode = false;
        optimizeMode = false;
        if (nativeHook)
            nativeHook->Enable(false);
        SetStatus(Tr(L"快捷键监听启动失败", L"Keyboard hook could not be started"));
    } else
        SetStatus(customMode     ? Tr(L"自定义菜单已启用", L"Custom menu enabled")
                  : optimizeMode ? L""
                                 : Tr(L"使用 Windows 默认菜单", L"Using the default Windows menu"));
    RefreshSettings();
}

void Application::Tick() {
    if (menuWindow && !previewMenu && !openingMenu && !closingMenu) {
        bool winHeld = false;
        {
            std::lock_guard<std::mutex> lock(routerMutex);
            winHeld = router.WinHeld();
        }
        if (!winHeld) {
            HWND focus = GetForegroundWindow();
            if (std::find(menus.begin(), menus.end(), focus) == menus.end())
                CloseMenu();
        }
    }
    if (!selfTest && settingsWindow && IsWindowVisible(settingsWindow) && GetTickCount64() >= nextStartupCheck)
        RefreshStartupState();
    if (nativeHook && optimizeMode) {
        nativeHook->Tick();
        SetStatus(nativeHook->Ready()       ? Tr(L"系统菜单优化已启用", L"System menu optimization enabled")
                  : nativeHook->LastError() ? Tr(L"系统菜单连接失败", L"System menu connection failed")
                                            : L"");
    }
    if (!displaySwitch.Pending())
        return;
    DisplayState state;
    switch (displaySwitch.Poll(state)) {
    case SwitchUpdate::Confirmed:
        SetStatus(Tr(L"显示配置已更新", L"Display configuration updated"));
        storage.Log(L"SWITCH_CONFIRMED " + state.summary);
        break;
    case SwitchUpdate::Unconfirmed:
        SetStatus(
            Tr(L"未确认显示切换，请检查显示器连接", L"Switch not confirmed; check display connections"));
        storage.Log(L"SWITCH_UNCONFIRMED " + state.summary);
        break;
    case SwitchUpdate::Failed:
        SetStatus(Tr(L"无法应用显示配置", L"Could not apply display configuration"));
        storage.Log(L"SWITCH_FAILED error=" + std::to_wstring(displaySwitch.LastError()));
        break;
    case SwitchUpdate::None:
        break;
    }
}

int Application::Run(HINSTANCE instance) {
    if (selfTest) {
        std::error_code error;
        std::filesystem::create_directories(storage.Root(), error);
        const int exitCode = RunSelfTests();
        if (!selfTestRoot_.empty())
            std::filesystem::remove_all(selfTestRoot_, error);
        return exitCode;
    }
    if (options_.waitPid != 0)
        winpplus::updater::WaitForProcessExit(options_.waitPid, 15000);
    instanceMutex = CreateMutexW(nullptr, TRUE, winpplus::kSingleton);
    if (!instanceMutex)
        return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND previous = FindWindowW(kTrayClass, nullptr))
            PostMessageW(previous, kShowSettings, 0, 0);
        return 0;
    }
    LoadConfig();
    appIcon = modern_ui::CreateAppIcon(32);
    if (!RegisterWindows(instance))
        return 1;
    trayWindow = CreateWindowExW(WS_EX_TOOLWINDOW, kTrayClass, winpplus::kName, WS_POPUP, 0, 0, 0, 0,
                                 nullptr, nullptr, instance, this);
    if (!trayWindow)
        return 1;
    SetSessionNotification(trayWindow, true, wtsRegistered);
    nativeHook = std::make_unique<NativeHookController>(storage.ExtractHook());
    if (!options_.preview) {
        wchar_t exePath[32768]{};
        const DWORD exeLen = GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath));
        if (exeLen > 0 && exeLen < ARRAYSIZE(exePath)) {
            updater = std::make_unique<winpplus::updater::UpdateCoordinator>(
                storage.Root(), std::filesystem::path(exePath), trayWindow, kUpdateChanged);
            updater->Start();
        }
    }
    AddTrayIcon();
    ConfigureModes();
    SetTimer(trayWindow, 1, 250, nullptr);
    if (!options_.background && !options_.preview)
        ShowSettings();
    if (options_.preview) {
        customMode = true;
        optimizeMode = false;
        ConfigureModes();
        triggerMonitor = ActiveMonitor(false);
        ShowMenu();
    }
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (settingsWindow && IsWindowVisible(settingsWindow) &&
            (msg.hwnd == settingsWindow || IsChild(settingsWindow, msg.hwnd)) && msg.message == WM_KEYDOWN &&
            msg.wParam == VK_TAB) {
            std::vector<HWND> focusable;
            for (int id : kSettingsControls) {
                HWND ctrl = GetDlgItem(settingsWindow, id);
                if (ctrl && IsWindowVisible(ctrl) && IsWindowEnabled(ctrl))
                    focusable.push_back(ctrl);
            }
            if (!focusable.empty()) {
                const int count = static_cast<int>(focusable.size());
                const auto found = std::find(focusable.begin(), focusable.end(), GetFocus());
                const bool reverse = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                const int index =
                    found == focusable.end()
                        ? (reverse ? count - 1 : 0)
                        : (static_cast<int>(found - focusable.begin()) + (reverse ? count - 1 : 1)) % count;
                SetFocus(focusable[static_cast<size_t>(index)]);
            }
        } else {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return 0;
}
