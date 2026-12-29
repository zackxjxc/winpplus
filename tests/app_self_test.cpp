#include "application.h"
#include "modern_ui.h"
#include "app_version.h"
#include "platform_support.h"
#include "updater.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <algorithm>
#include <dwmapi.h>
#include <shlobj.h>
#include <wtsapi32.h>
#include <windowsx.h>
#include <fstream>
#include <iterator>

int RunStartupTests(std::ostream& report);

int Application::RunSelfTests() {
    const auto reportTarget = options_.reportPath.empty() ? (storage.Root() / L"self-test.txt") : options_.reportPath;
    if (reportTarget.has_parent_path()) {
        std::error_code dirError;
        std::filesystem::create_directories(reportTarget.parent_path(), dirError);
    }
    std::ofstream report(reportTarget);
    if (!report)
        return 3;
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        report << (ok ? "PASS " : "FAIL ") << name << "\n";
        if (!ok)
            ++failures;
    };
    static int versionNotices{};
    static bool validVersionNotice{};
    versionNotices = 0;
    validVersionNotice = false;
    const auto notice = +[](HWND owner, LPCWSTR message, LPCWSTR title, UINT flags) -> int {
        ++versionNotices;
        validVersionNotice = owner == nullptr && wcscmp(title, L"WinPPlus") == 0 &&
            (wcscmp(message, L"仅限 Windows 10 及以上系统使用。") == 0 ||
             wcscmp(message, L"Windows 10 or later is required.") == 0) &&
            flags == (MB_OK | MB_ICONINFORMATION);
        return IDOK;
    };
    check(!RequireWindows10(false, notice) && versionNotices == 1 && validVersionNotice,
          "unsupported Windows is rejected with one explicit version notice");
    check(RequireWindows10(IsWindows10OrGreater(), notice) && versionNotices == 1,
          "supported Windows passes the manifested version check without a notice");
    KeyboardRouter test;
    test.Mode(true, false);
    check(!test.Feed(VK_LWIN, true).consume, "Win down forwarded");
    for (DWORD vk : {'E', 'D', 'R', 'A', 'L', 'X', 'I', 'S'})
        check(!test.Feed(vk, true).consume && !test.Feed(vk, false).consume, "other Win shortcuts forwarded");
    auto opened = test.Feed('P', true);
    check(opened.consume && opened.action == KeyAction::Open && opened.maskStart, "Win+P intercepted");
    test.Feed('P', false);
    const auto sameHoldCycle = test.Feed('P', true);
    check(sameHoldCycle.action == KeyAction::Cycle && !sameHoldCycle.maskStart,
          "cycling P during the same Win hold does not re-inject Start menu mask");
    test.Feed('P', false);
    test.MenuClosed();
    test.Feed(VK_LWIN, false);
    test.Feed(VK_LWIN, true);
    test.Feed('P', true);
    test.Feed('P', false);
    check(test.Feed(VK_LWIN, false).action == KeyAction::None, "first chord release keeps menu");
    test.Feed(VK_LWIN, true);
    const auto secondPress = test.Feed('P', true);
    check(secondPress.action == KeyAction::Cycle && secondPress.maskStart,
          "second P in a fresh Win hold cycles and masks the new Win press");
    test.Feed('P', false);
    check(test.Feed(VK_LWIN, false).action == KeyAction::Commit, "cycled Win release commits");
    test.MenuClosed();
    test.Feed(VK_RWIN, true);
    test.Feed('P', true);
    test.Feed(VK_RWIN, false);
    check(test.Feed('P', false).consume, "P up after Win still consumed");
    test.Mode(false, false);
    test.Feed(VK_LWIN, true);
    check(!test.Feed('P', true).consume, "disabled mode passes Win+P");
    test.Feed('P', false);
    test.Feed(VK_LWIN, false);
    test.Mode(true, false);
    test.Feed(VK_LWIN, true);
    test.Feed(VK_LCONTROL, true);
    check(!test.Feed('P', true).consume, "Win+Ctrl+P passes");
    KeyboardRouter stale;
    stale.Mode(true, false);
    stale.Feed(VK_LWIN, true);
    stale.Mode(false, false);
    stale.Mode(true, false);
    check(!stale.Feed('P', true).consume, "reenabling mode clears stale Win state");
    KeyboardRouter native;
    native.Mode(false, true);
    native.Feed(VK_LWIN, true);
    const auto routed = native.Feed('P', true);
    check(!routed.consume && routed.action == KeyAction::NativeRoute && routed.beginNativeRoute,
          "native mode routes while forwarding Win+P");
    native.Feed('P', false);
    const auto nativeCycle = native.Feed('P', true);
    check(!nativeCycle.consume && nativeCycle.action == KeyAction::NativeRoute && !nativeCycle.beginNativeRoute,
          "native repeated P preserves the original screen after Shell takes focus");
    native.Feed('P', false);
    native.Feed(VK_LWIN, false);
    native.Feed(VK_RWIN, true);
    check(native.Feed('P', true).beginNativeRoute,
          "new native Win chord captures a new target screen");
    native.Feed('P', false);
    native.CancelNativeGesture();
    check(native.Feed('P', true).beginNativeRoute,
          "cancelled native chord does not reuse a stale target screen");
    const auto display = QueryCurrentDisplayState();
    report << "DISPLAY mode=" << display.mode << " paths=" << display.activePathCount << "\n";
    test.Feed('P', false);
    test.Feed(VK_RCONTROL, true);
    test.Feed(VK_LCONTROL, false);
    check(!test.Feed('P', true).consume, "one Ctrl release preserves other Ctrl modifier");

    KeyboardRouter stuckModifiers;
    stuckModifiers.Mode(true, false);
    stuckModifiers.SetKeyStateQuery(+[](int vk) -> SHORT {
        return vk == VK_LWIN ? static_cast<SHORT>(0x8000) : 0;
    });
    stuckModifiers.Feed(VK_LCONTROL, true);
    stuckModifiers.Feed(VK_LMENU, true);
    stuckModifiers.Feed(VK_LSHIFT, true);
    stuckModifiers.Feed('P', true);
    stuckModifiers.Feed(VK_LWIN, true);
    stuckModifiers.ReconcileWinState();
    check(stuckModifiers.Feed('P', true).action == KeyAction::Open,
          "reconciling key state clears stale Ctrl/Alt/Shift/P flags dropped across UIPI or lock");

    KeyboardRouter genericModifier;
    genericModifier.Mode(true, false);
    genericModifier.Feed(VK_CONTROL, true);
    genericModifier.Feed(VK_LCONTROL, false);
    genericModifier.Feed(VK_LWIN, true);
    check(genericModifier.Feed('P', true).action == KeyAction::Open,
          "releasing a specific modifier clears a paired generic modifier press");
    if (!RegisterWindows(GetModuleHandleW(nullptr)))
        return 3;
    trayWindow = CreateWindowW(kTrayClass, L"Self test", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                               GetModuleHandleW(nullptr), this);
    customMode = true;
    optimizeMode = false;
    dryRun = true;
    router.Mode(true, false);
    auto pump = []() {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    };
    auto key = [](DWORD vk, bool down) {
        KBDLLHOOKSTRUCT event{};
        event.vkCode = vk;
        KeyboardCallback(HC_ACTION, down ? WM_KEYDOWN : WM_KEYUP, reinterpret_cast<LPARAM>(&event));
    };
    key(VK_LWIN, true);
    key('P', true);
    key('P', false);
    key(VK_LWIN, false);
    pump();
    check(menuWindow && IsWindowVisible(menuWindow), "live callback first release keeps visible menu");
    RECT menuClient{}, menuFrame{};
    GetClientRect(menuWindow, &menuClient);
    GetWindowRect(menuWindow, &menuFrame);
    check(menuClient.right == menuFrame.right - menuFrame.left && menuClient.bottom == menuFrame.bottom - menuFrame.top,
          "borderless menu preserves the full content client area");
    check(SendMessageW(menuWindow, WM_NCHITTEST, 0, 0) == HTCLIENT,
          "borderless menu does not expose resize or drag borders");
    const HWND openedMenu = menuWindow;
    BOOL nativeRendering = FALSE;
    check(SUCCEEDED(DwmGetWindowAttribute(menuWindow, DWMWA_NCRENDERING_ENABLED,
                                        &nativeRendering, sizeof(nativeRendering))) && nativeRendering,
          "popup retains native DWM nonclient rendering for its system shadow");
    check(GetWindow(menuWindow, GW_OWNER) == nullptr &&
              (GetWindowLongPtrW(menuWindow, GWL_STYLE) & WS_THICKFRAME) != 0 &&
              (GetWindowLongPtrW(menuWindow, GWL_EXSTYLE) & WS_EX_LAYERED) == 0,
          "popup uses a native frame without a separate shadow window or pixel alpha");
    check(display.mode < 0 || selected == display.mode, "menu initialization matches actual topology");
    std::vector<HMONITOR> monitors;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
            reinterpret_cast<std::vector<HMONITOR>*>(data)->push_back(monitor);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&monitors));
    check(menus.size() == monitors.size(), "one synchronized menu per active display regardless of topology classification");
    for (HWND window : menus) {
        RECT rect{};
        GetWindowRect(window, &rect);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &mi);
        check(abs((rect.left + rect.right) - (mi.rcWork.left + mi.rcWork.right)) <= 2 &&
                  abs((rect.top + rect.bottom) - (mi.rcWork.top + mi.rcWork.bottom)) <= 2,
              "menu centered in correct monitor work area");
    }
    if (menuWindow) {
        const int before = selected;
        SendMessageW(menuWindow, WM_MOUSEMOVE, 0, MAKELPARAM(120, 180));
        check(before == selected, "stationary initial mouse does not replace topology selection");
        const int actual = currentMode;
        const int hoverTarget = (before + 1) % 4;
        RECT client{};
        GetClientRect(menuWindow, &client);
        hoverEnabled = true;
        SendMessageW(menuWindow, WM_MOUSEMOVE, 0,
                     MAKELPARAM((client.right * (2 * hoverTarget + 1)) / 8,
                                modern_ui::Scale(menuWindow, 80)));
        check(hovered == hoverTarget && selected == before && currentMode == actual,
              "mouse hover preserves keyboard selection and actual display mode");
        SendMessageW(menuWindow, WM_MOUSELEAVE, 0, 0);
        check(hovered == -1 && selected == before && currentMode == actual,
              "mouse leave clears only the hover highlight");
        if (menus.size() > 1) {
            const HWND firstMenu = menus.front();
            const HWND secondMenu = menus[1];
            RECT secondClient{};
            GetClientRect(secondMenu, &secondClient);
            hoverEnabled = true;
            SendMessageW(secondMenu, WM_MOUSEMOVE, 0,
                         MAKELPARAM((secondClient.right * 5) / 8, modern_ui::Scale(secondMenu, 80)));
            const int secondHover = hovered;
            SendMessageW(firstMenu, WM_MOUSELEAVE, 0, 0);
            check(hoveredMenu == secondMenu && hovered == secondHover,
                  "mouse hover remains local to the menu under the pointer");
            SendMessageW(secondMenu, WM_MOUSELEAVE, 0, 0);
        }
    }
    key(VK_LWIN, true);
    key('P', true);
    key('P', false);
    pump();
    check(selected == (display.mode < 0 ? 1 : (display.mode + 1) % 4),
          "callback repeated P advances selection");
    check(menuWindow && !displaySwitch.Pending(), "cycling P keeps menu open without switching displays");
    key(VK_LWIN, false);
    pump();
    check(!menuWindow, "cycled release confirms changed selection (dry run)");
    check(!IsWindow(openedMenu), "closing destroys the popup and releases its native frame");
    key(VK_LWIN, true);
    key('P', true);
    key('P', false);
    key(VK_LWIN, false);
    pump();
    if (menuWindow) {
        selected = currentMode;
        CommitSelection(true);
    }
    check(menuWindow != nullptr, "unchanged release keeps menu open");
    CommitSelection(false);
    check(!menuWindow && !displaySwitch.Pending(), "unchanged explicit confirm closes without switch");
    ShowSettings();
    pump();
    check(settingsWindow && IsWindowVisible(settingsWindow), "settings opens");
    check(IsShellSurface(GetShellWindow() ? GetShellWindow() : GetDesktopWindow()),
          "desktop foreground uses the pointer screen instead of its spanning window bounds");
    check(!IsShellSurface(settingsWindow), "ordinary application windows keep foreground screen priority");
    check(!GetDlgItem(settingsWindow, 105), "settings has no menu preview button");
    check(GetDlgItem(settingsWindow, 106) && showTrayIcon,
          "tray visibility checkbox exists and defaults to checked");
    ActivateSetting(106);
    check(!showTrayIcon && !trayIconAdded && !trayIcon,
          "unchecking tray visibility hides the icon without closing the application");
    SendMessageW(trayWindow, WM_THEMECHANGED, 0, 0);
    SendMessageW(trayWindow, WM_SETTINGCHANGE, 0, 0);
    SendMessageW(trayWindow, RegisterWindowMessageW(L"TaskbarCreated"), 0, 0);
    check(!showTrayIcon && !trayIconAdded && !trayIcon,
          "theme changes and Explorer restart do not restore a disabled tray icon");
    ShowWindow(settingsWindow, SW_HIDE);
    SendMessageW(trayWindow, kShowSettings, 0, 0);
    check(IsWindowVisible(settingsWindow),
          "existing-instance activation opens settings while the tray icon is hidden");
    SetFocus(GetDlgItem(settingsWindow, 106));
    SendMessageW(GetDlgItem(settingsWindow, 106), WM_KEYDOWN, VK_SPACE, 0);
    SendMessageW(GetDlgItem(settingsWindow, 106), WM_KEYUP, VK_SPACE, 0);
    check(showTrayIcon, "tray visibility checkbox supports keyboard activation");
    ActivateSetting(106);
    wchar_t caption[256]{};
    GetWindowTextW(settingsWindow, caption, ARRAYSIZE(caption));
    check(std::wstring(caption).find(kAppVersion) != std::wstring::npos,
          "settings caption contains the application version");
    check(std::wstring(caption).find(winpplus::kName) != std::wstring::npos,
          "settings caption uses the WinPPlus product identity");
    SetSettingsHover(0);
    UpdateWindow(settingsWindow);
    SendMessageW(GetDlgItem(settingsWindow, 101), WM_MOUSEMOVE, 0, MAKELPARAM(20, 20));
    RECT dirty{};
    check(GetUpdateRect(settingsWindow, &dirty, FALSE) &&
              dirty.top >= modern_ui::Scale(settingsWindow, 150) &&
              dirty.bottom <= modern_ui::Scale(settingsWindow, 214),
          "settings hover invalidates only the affected row");
    UpdateWindow(settingsWindow);
    SendMessageW(GetDlgItem(settingsWindow, 101), WM_MOUSEMOVE, 0, MAKELPARAM(20, 20));
    check(!GetUpdateRect(settingsWindow, &dirty, FALSE), "same hover target does not request another repaint");
    SetSettingsHover(-1);
    UpdateWindow(settingsWindow);
    SendMessageW(GetDlgItem(settingsWindow, 103), WM_MOUSEMOVE, 0, MAKELPARAM(20, 20));
    check(settingsHover == -1 && !GetUpdateRect(settingsWindow, &dirty, FALSE),
          "startup checkbox hover does not change background or request repaint");
    SetFocus(GetDlgItem(settingsWindow, 101));
    SendMessageW(GetDlgItem(settingsWindow, 101), WM_KEYDOWN, VK_SPACE, 0);
    SendMessageW(GetDlgItem(settingsWindow, 101), WM_KEYUP, VK_SPACE, 0);
    check(optimizeMode && !customMode, "native mode disables custom mode");
    ActivateSetting(102);
    check(customMode && !optimizeMode, "custom mode disables native mode");
    ActivateSetting(102);
    check(!customMode && !optimizeMode, "clicking the active mode restores Windows defaults");
    ActivateSetting(100);
    check(!customMode && !optimizeMode, "default menu disables both custom modes");
    ShowMenu(true);
    pump();
    check(menuWindow && menuPreviewSession && !customMode && !optimizeMode,
          "visual preview opens without changing configured modes");
    selected = (currentMode + 1) % 4;
    CommitSelection(false);
    check(!menuWindow && !displaySwitch.Pending(), "visual preview never starts a display switch");
    ShowMenu(true);
    pump();
    const int initialSelection = selected;
    SendMessageW(menuWindow, WM_KEYDOWN, VK_RIGHT, 0);
    check(selected == (initialSelection + 1) % 4 && currentMode == display.mode,
          "arrow changes pending selection independently of current mode");
    RECT menuRect{};
    GetClientRect(menuWindow, &menuRect);
    const LPARAM closePoint =
        MAKELPARAM(menuRect.right - modern_ui::Scale(menuWindow, 27), modern_ui::Scale(menuWindow, 25));
    SendMessageW(menuWindow, WM_LBUTTONUP, 0, closePoint);
    check(menuWindow != nullptr, "stray mouse button release without press inside menu does not activate controls");
    SendMessageW(menuWindow, WM_LBUTTONDOWN, MK_LBUTTON, closePoint);
    SendMessageW(menuWindow, WM_LBUTTONUP, 0, closePoint);
    check(!menuWindow && !displaySwitch.Pending(), "header close button dismisses without display switching");
    ShowWindow(settingsWindow, SW_HIDE);
    ShowMenu(true);
    pump();
    const auto settingsMenus = menus;
    selected = (currentMode + 1) % 4;
    const int pendingBeforeSettings = selected;
    GetClientRect(menuWindow, &menuRect);
    const LPARAM settingsPoint = MAKELPARAM(menuRect.right - modern_ui::Scale(menuWindow, 65),
                                           modern_ui::Scale(menuWindow, 25));
    hoverEnabled = true;
    SendMessageW(menuWindow, WM_MOUSEMOVE, 0, settingsPoint);
    check(hovered == 5 && selected == pendingBeforeSettings &&
              !modern_ui::MenuCloseHitTest(menuWindow,
                  {GET_X_LPARAM(settingsPoint), GET_Y_LPARAM(settingsPoint)}),
          "settings gear has its own hover target without changing the pending display selection");
    SendMessageW(menuWindow, WM_LBUTTONDOWN, MK_LBUTTON, settingsPoint);
    SendMessageW(menuWindow, WM_LBUTTONUP, 0, settingsPoint);
    check(!menuWindow && menus.empty() && IsWindowVisible(settingsWindow) && !displaySwitch.Pending() &&
              std::none_of(settingsMenus.begin(), settingsMenus.end(), [](HWND window) { return IsWindow(window); }),
          "settings gear closes every popup and opens settings without applying a pending display mode");
    ShowMenu(true);
    pump();
    const int clickTarget = (selected + 1) % 4;
    GetClientRect(menuWindow, &menuRect);
    const LPARAM clickPoint = MAKELPARAM((menuRect.right * (2 * clickTarget + 1)) / 8,
                                        modern_ui::Scale(menuWindow, 80));
    hoverEnabled = true;
    SendMessageW(menuWindow, WM_MOUSEMOVE, 0, clickPoint);
    SendMessageW(menuWindow, WM_LBUTTONDOWN, MK_LBUTTON, clickPoint);
    SendMessageW(menuWindow, WM_LBUTTONUP, 0, clickPoint);
    check(!menuWindow && selected == clickTarget && !displaySwitch.Pending(),
          "mouse click confirms its own item independently of keyboard selection");
    check(displaySwitch.Start(-1) == SwitchStart::Failed && displaySwitch.Start(4) == SwitchStart::Failed &&
              !displaySwitch.Pending(),
          "invalid display modes cannot queue a configuration change");
    auto switchState = display;
    check(displaySwitch.Poll(switchState) == SwitchUpdate::None, "idle display switch has no pending result");

    // A blocked graphics API must neither block the owner nor allow overlapping
    // requests, including after reporting a timeout or destroying the owner.
    static HANDLE applyEntered{}, applyRelease{}, applyExited{};
    applyEntered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    applyRelease = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    applyExited = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (applyEntered && applyRelease && applyExited) {
        auto blockedApply = +[](UINT32, DISPLAYCONFIG_PATH_INFO*, UINT32, DISPLAYCONFIG_MODE_INFO*, UINT32) -> LONG {
            const HANDLE entered = applyEntered, release = applyRelease, exited = applyExited;
            SetEvent(entered);
            WaitForSingleObject(release, 2000);
            SetEvent(exited);
            return ERROR_SUCCESS;
        };
        auto fakeQuery = +[]() { DisplayState value; value.mode = 0; return value; };
        {
            DisplaySwitch blocked(blockedApply, fakeQuery, 50);
            const auto before = GetTickCount64();
            check(blocked.Start(0) == SwitchStart::Started && GetTickCount64() - before < 500,
                  "display request returns while graphics API is blocked");
            check(WaitForSingleObject(applyEntered, 1000) == WAIT_OBJECT_0,
                  "display worker entered the graphics API");
            Sleep(70);
            check(blocked.Poll(switchState) == SwitchUpdate::Unconfirmed && blocked.LastError() == WAIT_TIMEOUT,
                  "blocked graphics API reports timeout without a UI wait");
            check(blocked.Start(1) == SwitchStart::Busy && blocked.Poll(switchState) == SwitchUpdate::None,
                  "timed out worker stays busy and reports timeout only once");
            SetEvent(applyRelease);
            for (int attempt = 0; blocked.Pending() && attempt < 100; ++attempt) {
                blocked.Poll(switchState);
                Sleep(5);
            }
            check(!blocked.Pending(), "finished timed out worker releases its busy state");
        }
        ResetEvent(applyEntered);
        ResetEvent(applyRelease);
        ResetEvent(applyExited);
        auto owner = std::make_unique<DisplaySwitch>(blockedApply, fakeQuery);
        owner->Start(0);
        check(WaitForSingleObject(applyEntered, 1000) == WAIT_OBJECT_0, "second blocked worker started");
        const auto before = GetTickCount64();
        owner.reset();
        check(GetTickCount64() - before < 500, "display switch destruction never joins a blocked worker");
        SetEvent(applyRelease);
        check(WaitForSingleObject(applyExited, 1000) == WAIT_OBJECT_0, "detached worker exits safely after owner destruction");
        auto deniedApply = +[](UINT32, DISPLAYCONFIG_PATH_INFO*, UINT32, DISPLAYCONFIG_MODE_INFO*, UINT32) -> LONG {
            return ERROR_ACCESS_DENIED;
        };
        DisplaySwitch denied(deniedApply, fakeQuery);
        denied.Start(0);
        SwitchUpdate update = SwitchUpdate::None;
        for (int attempt = 0; update == SwitchUpdate::None && attempt < 100; ++attempt) {
            update = denied.Poll(switchState);
            Sleep(5);
        }
        check(update == SwitchUpdate::Failed && denied.LastError() == ERROR_ACCESS_DENIED && !denied.Pending(),
              "graphics API failure preserves the Windows error and releases busy state");
    } else
        check(false, "display worker test events created");
    if (applyEntered) CloseHandle(applyEntered);
    if (applyRelease) CloseHandle(applyRelease);
    if (applyExited) CloseHandle(applyExited);
    const auto scratch = storage.Root() / (L"self-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                           std::to_wstring(GetTickCount64()));
    std::error_code error;
    const bool created = std::filesystem::create_directory(scratch, error);
    check(created, "isolated configuration test directory created");
    if (created) {
        AppStorage isolated(scratch);
        const auto defaults = isolated.Load();
        check(defaults.chinese && defaults.custom && !defaults.native && defaults.showTrayIcon,
              "missing configuration has safe defaults");
        check(isolated.Save({false, false, true, false}), "configuration save succeeds");
        const auto restored = isolated.Load();
        check(!restored.chinese && !restored.custom && restored.native && !restored.showTrayIcon,
              "language, menu mode and hidden tray preference survive round trip");
        const auto configPath = (scratch / L"config.ini").wstring();
        check(WritePrivateProfileStringW(L"General", L"ShowTrayIcon", nullptr, configPath.c_str()) &&
                  isolated.Load().showTrayIcon,
              "older configuration without a tray preference defaults to visible");
        check(isolated.Save({true, true, true}), "conflicting mode fixture saved");
        const auto normalized = isolated.Load();
        check(normalized.custom && !normalized.native,
              "configuration load normalizes mutually exclusive modes");
        // Only remove the unique directory this test successfully created.
        std::filesystem::remove_all(scratch, error);
        check(!error, "isolated configuration test data removed");
    }

    // --- Regression suite for sticky Win key and full-repo review bugs ---
    wchar_t roamingFolder[MAX_PATH]{};
    SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, roamingFolder);
    const auto realAppDataRoot = std::filesystem::path(roamingFolder) / winpplus::kDataFolder;
    std::error_code eqError;
    check(!std::filesystem::equivalent(storage.Root(), realAppDataRoot, eqError),
          "self-test storage is isolated from the user's live %APPDATA%/WinPPlus directory");

    // Hook callback must not synchronously call SendInput on the hook stack.
    static int maskCalls{};
    maskCalls = 0;
    const auto savedMaskFn = maskStartFn;
    maskStartFn = +[]() { ++maskCalls; };
    customMode = true;
    optimizeMode = false;
    router.Mode(true, false);
    router.SetKeyStateQuery(+[](int vk) -> SHORT {
        return vk == VK_LWIN ? static_cast<SHORT>(0x8000) : 0;
    });
    selfTest = false;
    key(VK_LWIN, true);
    key('P', true);
    const int maskCallsInsideHook = maskCalls;
    key('P', false);
    key(VK_LWIN, false);
    pump();
    const int maskCallsAfterPump = maskCalls;
    selfTest = true;
    maskStartFn = savedMaskFn;
    router.SetKeyStateQuery(nullptr);
    CloseMenu();
    check(maskCallsInsideHook == 0 && maskCallsAfterPump == 1,
          "Start menu mask runs outside the WH_KEYBOARD_LL callback stack");

    // Session lock/unlock and power resume must clear stuck Win state even if
    // GetAsyncKeyState still reports 0x8000 from before the secure desktop switch.
    router.Mode(true, false);
    router.SetKeyStateQuery(+[](int vk) -> SHORT {
        return vk == VK_LWIN ? static_cast<SHORT>(0x8000) : 0;
    });
    key(VK_LWIN, true);
    SendMessageW(trayWindow, WM_WTSSESSION_CHANGE, WTS_SESSION_UNLOCK, 0);
    selfTest = false;
    key('P', true);
    key('P', false);
    selfTest = true;
    pump();
    check(!router.WinHeld() && !menuWindow,
          "session unlock clears stuck Win state even when GetAsyncKeyState remains dirty");
    CloseMenu();

    router.Mode(true, false);
    router.SetKeyStateQuery(+[](int vk) -> SHORT {
        return vk == VK_LWIN ? static_cast<SHORT>(0x8000) : 0;
    });
    key(VK_LWIN, true);
    SendMessageW(trayWindow, WM_POWERBROADCAST, PBT_APMRESUMEAUTOMATIC, 0);
    selfTest = false;
    key('P', true);
    key('P', false);
    selfTest = true;
    pump();
    check(!router.WinHeld() && !menuWindow,
          "power resume clears stuck Win state even when GetAsyncKeyState remains dirty");
    CloseMenu();

    router.Mode(true, false);
    router.SetKeyStateQuery(+[](int vk) -> SHORT {
        return vk == VK_LWIN ? static_cast<SHORT>(0x8000) : 0;
    });
    key(VK_LWIN, true);
    DesktopSwitchCallback(nullptr, EVENT_SYSTEM_DESKTOPSWITCH, nullptr, 0, 0, 0, 0);
    pump();
    selfTest = false;
    key('P', true);
    key('P', false);
    selfTest = true;
    pump();
    check(!router.WinHeld() && !menuWindow,
          "UAC/secure desktop switch clears stuck Win state even when GetAsyncKeyState remains dirty");
    CloseMenu();

    const bool startedDedicatedHook = StartKeyboardHook();
    const DWORD dedicatedHookTid = hookThreadId;
    StopKeyboardHook();
    check(startedDedicatedHook && dedicatedHookTid != 0 && dedicatedHookTid != GetCurrentThreadId() && !hookInstalled,
          "low-level keyboard hook runs on a dedicated message-pump thread and stops cleanly");

    // Escaping a falsely triggered menu must break the repeated-P popup loop.
    router.Mode(true, false);
    router.SetKeyStateQuery(+[](int vk) -> SHORT {
        return vk == VK_LWIN ? static_cast<SHORT>(0x8000) : 0;
    });
    key(VK_LWIN, true);
    key('P', true);
    key('P', false);
    pump();
    if (menuWindow)
        SendMessageW(menuWindow, WM_KEYDOWN, VK_ESCAPE, 0);
    pump();
    selfTest = false;
    key('P', true);
    key('P', false);
    selfTest = true;
    pump();
    check(!menuWindow, "dismissing menu with Escape resets stale Win chord state so typing P does not reopen it");
    router.SetKeyStateQuery(nullptr);
    CloseMenu();

    // Cycling all 4 items back to currentMode and releasing Win must dismiss the menu.
    router.Mode(true, false);
    key(VK_LWIN, true);
    for (int i = 0; i < 5; ++i) {
        key('P', true);
        key('P', false);
        pump();
    }
    key(VK_LWIN, false);
    pump();
    check(!menuWindow, "releasing Win after cycling full circle back to current mode closes the menu");
    CloseMenu();

    // Unfocused zombie menu (when SetForegroundWindow is blocked) must be dismissed by focus/tick guard.
    ShowSettings();
    SetForegroundWindow(settingsWindow);
    pump();
    const auto savedForegroundFn = foregroundFn;
    foregroundFn = +[](HWND) -> BOOL { return FALSE; };
    ShowMenu(true);
    foregroundFn = savedForegroundFn;
    pump();
    Tick();
    pump();
    check(!menuWindow, "menu without foreground focus is cleaned up instead of remaining permanently topmost");
    CloseMenu();

    // Off-screen hidden settings window must recenter onto the active display work area when shown again.
    if (settingsWindow) {
        ShowWindow(settingsWindow, SW_HIDE);
        SetWindowPos(settingsWindow, nullptr, -20000, -20000, 300, 300, SWP_NOZORDER | SWP_NOACTIVATE);
        ShowSettings();
        pump();
        RECT settingsBounds{};
        GetWindowRect(settingsWindow, &settingsBounds);
        MONITORINFO activeInfo{sizeof(activeInfo)};
        GetMonitorInfoW(ActiveMonitor(false), &activeInfo);
        const POINT center{(settingsBounds.left + settingsBounds.right) / 2,
                           (settingsBounds.top + settingsBounds.bottom) / 2};
        check(PtInRect(&activeInfo.rcWork, center) != FALSE,
              "reopening hidden off-screen settings repositions it onto the active monitor work area");
    }

    // Tray icon deletion failure must roll back showTrayIcon; settings must offer an explicit exit control.
    const auto savedNotifyFn = notifyIconFn;
    notifyIconFn = +[](DWORD, PNOTIFYICONDATAW) -> BOOL { return FALSE; };
    showTrayIcon = true;
    trayIconAdded = true;
    ActivateSetting(106);
    check(showTrayIcon && trayIconAdded,
          "failed Shell_NotifyIcon delete rolls back showTrayIcon preference");
    trayIconAdded = false;
    showTrayIcon = false;
    notifyIconFn = savedNotifyFn;
    check(GetDlgItem(settingsWindow, 107) != nullptr,
          "settings window provides an explicit exit button when tray icon may be hidden");

    // Language update must not overwrite a failed/pending native hook status with fake 'enabled' text.
    customMode = false;
    optimizeMode = true;
    chinese = true;
    SetStatus(L"系统菜单连接失败");
    ApplyLanguage(false);
    check(statusText != L"System menu optimization enabled" && statusText != L"系统菜单优化已启用",
          "language switch does not fabricate a ready status for an unready native hook");
    customMode = true;
    optimizeMode = false;
    chinese = true;

    // On Windows 11 (build >= 22000), native controller must not poll legacy Win10 CoreWindow,
    // and shared route state must advance a monotonic generation on back-to-back routes.
    OSVERSIONINFOEXW osvi{sizeof(osvi)};
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    const auto rtlGetVersion = reinterpret_cast<RtlGetVersionFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    if (rtlGetVersion)
        rtlGetVersion(reinterpret_cast<PRTL_OSVERSIONINFOW>(&osvi));
    {
        const std::wstring testMapping =
            L"Local\\WinPPlus.SelfTest.RouteState." + std::to_wstring(GetCurrentProcessId());
        NativeHookController probe(storage.ExtractHook(), true, testMapping);
        probe.Enable(true);
        HMONITOR primary = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
        probe.RouteTo(primary);
        const auto gen1 = probe.RouteGeneration();
        probe.RouteTo(primary);
        const auto gen2 = probe.RouteGeneration();
        if (osvi.dwBuildNumber >= 22000)
            check(!probe.UsesLegacyFlyout(), "Windows 11 disables legacy Win10 CoreWindow polling");
        check(gen1 > 0 && gen2 > gen1,
              "back-to-back RouteTo calls publish strictly monotonic route generations");
        probe.Enable(false);
    }

    // Single-monitor no-op switch must not block Pending() for the full 12-second driver timeout.
    {
        auto okApply = +[](UINT32, DISPLAYCONFIG_PATH_INFO*, UINT32, DISPLAYCONFIG_MODE_INFO*, UINT32) -> LONG {
            return ERROR_SUCCESS;
        };
        auto singleMonitorQuery = +[]() {
            DisplayState s;
            s.mode = static_cast<int>(DisplayMode::Internal);
            s.activePathCount = 1;
            s.activeSourceCount = 1;
            s.activeDesktopCount = 1;
            return s;
        };
        DisplaySwitch singleScreen(okApply, singleMonitorQuery, 12000);
        singleScreen.Start(static_cast<int>(DisplayMode::Extend));
        SwitchUpdate singleResult = SwitchUpdate::None;
        for (int attempt = 0; singleResult == SwitchUpdate::None && attempt < 40; ++attempt) {
            Sleep(50);
            singleResult = singleScreen.Poll(switchState);
        }
        check(!singleScreen.Pending() && singleResult == SwitchUpdate::Unconfirmed,
              "single-display unchanged topology settles quickly without stalling Win+P for 12 seconds");
    }

    // UTF-8 Chinese logging without stream truncation and bounded log rotation.
    {
        const auto logScratch = storage.Root() / (L"log-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                                  std::to_wstring(GetTickCount64()));
        if (std::filesystem::create_directory(logScratch, error)) {
            AppStorage logStore(logScratch);
            logStore.Log(L"SWITCH [name=小米电视]");
            logStore.Log(L"SECOND_LINE");
            std::ifstream in(logScratch / L"app.log", std::ios::binary);
            const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            in.close();
            const std::string expectedUtf8 = "小米电视";
            check(content.find(expectedUtf8) != std::string::npos &&
                      content.find("\n") != std::string::npos &&
                      content.find("\n", content.find("\n") + 1) != std::string::npos &&
                      content.find("SECOND_LINE") > content.find(expectedUtf8),
                  "AppStorage::Log writes UTF-8 non-ASCII characters without truncating subsequent lines");

            {
                std::ofstream oversize(logScratch / L"app.log", std::ios::binary | std::ios::trunc);
                const std::string chunk(1024, 'x');
                for (int i = 0; i < 600; ++i)
                    oversize.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            }
            logStore.Log(L"AFTER_ROTATION");
            const auto rotatedSize = std::filesystem::file_size(logScratch / L"app.log", error);
            check(!error && rotatedSize < 65536 && std::filesystem::exists(logScratch / L"app.log.old", error),
                  "AppStorage::Log rotates oversized log files instead of growing without bound");
            std::filesystem::remove_all(logScratch, error);
        } else {
            check(false, "isolated log test directory created");
        }
    }

    // --- Native DevicesFlowUI.dll / ControlCenter.dll parity regression suite ---
    {
        // 1. Win+Shift+P opens the custom menu (instead of leaking to the OS native flyout)
        //    and reverses selection (-1) while cycling, then commits on Win release.
        KeyboardRouter nativeParity;
        nativeParity.Mode(true, false);
        nativeParity.Feed(VK_LWIN, true);
        nativeParity.Feed(VK_LSHIFT, true);
        const auto shiftOpen = nativeParity.Feed('P', true);
        check(shiftOpen.consume && shiftOpen.action == KeyAction::Open,
              "Win+Shift+P is intercepted to open custom menu instead of leaking to Windows native flyout");
        nativeParity.Feed('P', false);
        nativeParity.Feed(VK_LSHIFT, false);
        nativeParity.Feed(VK_LWIN, false);

        // 2. Native follow mode also routes Win+Shift+P to the active display.
        KeyboardRouter nativeShiftRoute;
        nativeShiftRoute.Mode(false, true);
        nativeShiftRoute.Feed(VK_LWIN, true);
        nativeShiftRoute.Feed(VK_LSHIFT, true);
        const auto shiftRouted = nativeShiftRoute.Feed('P', true);
        check(!shiftRouted.consume && shiftRouted.action == KeyAction::NativeRoute && shiftRouted.beginNativeRoute,
              "native follow mode routes Win+Shift+P to the active monitor");

    // 3. Hardware projection hotkeys: Win+Ctrl+Shift+F21 (0x84, ControlCenter ProjectAlternateHotkey)
    //    and F22 (0x85, DevicesFlowUI secondary projection key), plus stateless FeedLive verification.
        KeyboardRouter hwKeys;
        hwKeys.Mode(true, false);
        hwKeys.Feed(VK_LWIN, true);
        hwKeys.Feed(VK_LCONTROL, true);
        hwKeys.Feed(VK_LSHIFT, true);
        const auto f21Open = hwKeys.Feed(VK_F21, true);
        check(f21Open.consume && f21Open.action == KeyAction::Open,
              "Win+Ctrl+Shift+F21 hardware projection hotkey opens the custom menu");
        hwKeys.Feed(VK_F21, false);
        hwKeys.Feed(VK_LSHIFT, false);
        hwKeys.Feed(VK_LCONTROL, false);
        hwKeys.Feed(VK_LWIN, false);
        const auto f22Cycle = hwKeys.Feed(VK_F22, true);
        check(f22Cycle.consume && f22Cycle.action != KeyAction::None,
              "VK_F22 cycles selection while the projection menu is open");
        hwKeys.Feed(VK_F22, false);

        static SHORT liveShift{};
        static SHORT liveCtrl{};
        liveShift = static_cast<SHORT>(0x8000);
        liveCtrl = 0;
        KeyboardRouter liveRouter;
        liveRouter.Mode(true, false);
        liveRouter.SetKeyStateQuery(+[](int vk) -> SHORT {
            if (vk == VK_LWIN) return static_cast<SHORT>(0x8000);
            if (vk == VK_SHIFT || vk == VK_LSHIFT) return liveShift;
            if (vk == VK_CONTROL || vk == VK_LCONTROL) return liveCtrl;
            return 0;
        });
        // Even if synthetic Ctrl was stuck or never fed, FeedLive queries OS state on demand.
        liveRouter.FeedLive(VK_LWIN, true);
        const auto liveOpen = liveRouter.FeedLive('P', true);
        liveRouter.FeedLive('P', false);
        const auto liveRevCycle = liveRouter.FeedLive('P', true);
        liveRouter.FeedLive('P', false);
        liveCtrl = static_cast<SHORT>(0x8000);
        const auto liveCtrlBlocked = liveRouter.FeedLive('P', true);
        check(liveOpen.action == KeyAction::Open && liveRevCycle.action == KeyAction::CycleReverse &&
                  !liveCtrlBlocked.consume,
              "stateless FeedLive queries live OS modifiers on demand without modifier bookkeeping");
    }

    // 4. Live callback parity: Win+Shift+P cycles backward (-1) and commits on Win release.
    customMode = true;
    optimizeMode = false;
    dryRun = true;
    CloseMenu(true);
    router.Mode(true, false);
    key(VK_LWIN, true);
    key('P', true);
    key('P', false);
    pump();
    const int openedSelection = selected;
    key(VK_LSHIFT, true);
    key('P', true);
    key('P', false);
    key(VK_LSHIFT, false);
    pump();
    check(menuWindow && selected == (openedSelection + 3) % 4,
          "Win+Shift+P cycles selection backward while menu is open");
    key(VK_LWIN, false);
    pump();
    check(!menuWindow, "releasing Win after Win+Shift+P backward cycle commits and closes menu");

    // 5. Bare P and Shift+P while menu is open (after Win was released) cycle +1 / -1
    //    without auto-committing, and Enter/Space via global hook confirms even without window focus.
    router.Mode(true, false);
    key(VK_LWIN, true);
    key('P', true);
    key('P', false);
    key(VK_LWIN, false);
    pump();
    const int baseSelection = selected;
    auto hookKey = [](DWORD vk, bool down) -> LRESULT {
        KBDLLHOOKSTRUCT event{};
        event.vkCode = vk;
        return KeyboardCallback(HC_ACTION, down ? WM_KEYDOWN : WM_KEYUP, reinterpret_cast<LPARAM>(&event));
    };
    const LRESULT barePConsumed = hookKey('P', true);
    const LRESULT barePUpConsumed = hookKey('P', false);
    pump();
    check(barePConsumed == 1 && barePUpConsumed == 1 && menuWindow && selected == (baseSelection + 1) % 4,
          "bare P press while menu is open consumes key and cycles forward without holding Win");
    hookKey(VK_LSHIFT, true);
    const LRESULT shiftPConsumed = hookKey('P', true);
    hookKey('P', false);
    hookKey(VK_LSHIFT, false);
    pump();
    check(shiftPConsumed == 1 && menuWindow && selected == baseSelection,
          "Shift+P while menu is open consumes key and cycles backward without holding Win");

    // 6. Hook-level arrow / Tab / Shift+Tab navigation and Enter confirmation work even if
    //    SetForegroundWindow failed and another window holds foreground focus.
    CloseMenu(true);
    ShowSettings();
    SetForegroundWindow(settingsWindow);
    pump();
    foregroundFn = +[](HWND) -> BOOL { return FALSE; };
    ShowMenu(true);
    foregroundFn = savedForegroundFn;
    pump();
    const int unfocusedBase = selected;
    const LRESULT rightConsumed = hookKey(VK_RIGHT, true);
    hookKey(VK_RIGHT, false);
    pump();
    check(rightConsumed == 1 && menuWindow && selected == (unfocusedBase + 1) % 4,
          "hook-level Right arrow navigates open menu and swallows key even without menu focus");
    hookKey(VK_LSHIFT, true);
    const LRESULT shiftTabConsumed = hookKey(VK_TAB, true);
    hookKey(VK_TAB, false);
    hookKey(VK_LSHIFT, false);
    pump();
    check(shiftTabConsumed == 1 && menuWindow && selected == unfocusedBase,
          "hook-level Shift+Tab navigates open menu backward and swallows key");
    const LRESULT enterConsumed = hookKey(VK_RETURN, true);
    const LRESULT enterUpConsumed = hookKey(VK_RETURN, false);
    pump();
    check(enterConsumed == 1 && enterUpConsumed == 1 && !menuWindow,
          "hook-level Enter confirms and closes open menu while swallowing key press and release");

    // 7. Hook-level Escape and Win+Backspace dismiss open menu and swallow keys (DevicesFlowUI 0x1801D95F0).
    foregroundFn = +[](HWND) -> BOOL { return FALSE; };
    ShowMenu(true);
    foregroundFn = savedForegroundFn;
    pump();
    const LRESULT escConsumed = hookKey(VK_ESCAPE, true);
    const LRESULT escUpConsumed = hookKey(VK_ESCAPE, false);
    pump();
    check(escConsumed == 1 && escUpConsumed == 1 && !menuWindow,
          "hook-level Escape dismisses open menu and swallows key even without menu focus");

    foregroundFn = +[](HWND) -> BOOL { return FALSE; };
    ShowMenu(true);
    foregroundFn = savedForegroundFn;
    pump();
    hookKey(VK_LWIN, true);
    const LRESULT winBackConsumed = hookKey(VK_BACK, true);
    hookKey(VK_BACK, false);
    hookKey(VK_LWIN, false);
    pump();
    check(winBackConsumed == 1 && !menuWindow,
          "hook-level Win+Backspace dismisses open menu matching native DevicesFlowUI behavior");
    CloseMenu(true);

    // --- Auto-updater (GitHub channel + system proxy + on-demand UI) regression suite ---
    {
        using namespace winpplus::updater;

        // 1. Semver comparison rules
        check(IsNewerVersion(L"1.0.2", L"1.0.3") && IsNewerVersion(L"v1.0.2", L"v1.1.0") &&
                  IsNewerVersion(L"1.0.9", L"1.0.10") && !IsNewerVersion(L"1.0.2", L"1.0.2") &&
                  !IsNewerVersion(L"1.0.3", L"1.0.2") && !IsNewerVersion(L"1.0.2", L"invalid"),
              "updater strictly compares 3-part semantic versions and blocks downgrades");

        // 2. Windows system proxy parsing (matching StarBridge rules)
        check(ParseWindowsProxyServer(L"127.0.0.1:7897") == L"http://127.0.0.1:7897" &&
                  ParseWindowsProxyServer(L"http=127.0.0.1:7890;https=127.0.0.1:7897") == L"http://127.0.0.1:7897" &&
                  ParseWindowsProxyServer(L"socks=127.0.0.1:1080").empty(),
              "updater parses Windows ProxyServer strings and prioritizes HTTPS HTTP-tunnel proxies");

        // 3. Manifest JSON parsing & SHA-256 verification
        const std::string sampleManifest = R"({
  "version": "1.0.3",
  "published_at": "2026-12-29T08:00:00Z",
  "notes": "Auto-update support",
  "platforms": {
    "windows-x86_64": {
      "filename": "WinPPlus.exe",
      "sha256": "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
      "size": 3,
      "url": "https://github.com/zackxjxc/winpplus/releases/download/v1.0.3/WinPPlus.exe"
    }
  }
})";
        UpdateManifest parsed{};
        check(ParseUpdateManifestJson(sampleManifest, parsed) && parsed.version == L"1.0.3" &&
                  parsed.hasWindowsX64 && parsed.windowsX64.filename == L"WinPPlus.exe" &&
                  parsed.windowsX64.size == 3 &&
                  parsed.windowsX64.sha256 == L"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
              "updater parses GitHub latest.json manifest for windows-x86_64");
        check(Sha256Bytes("abc", 3) == L"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
              "BCrypt SHA-256 digest matches standard test vector");

        // 4. End-to-end download via HTTP system proxy, SHA-256 check, in-place pre-replace (.old.<ts>),
        //    cleanup on next launch, elevation staging, rollback on failure, and tamper rejection.
        WSADATA wsa{};
        const bool wsaStarted = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
        const auto updScratch = storage.Root() / (L"upd-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                                  std::to_wstring(GetTickCount64()));
        std::filesystem::create_directories(updScratch / L"install", error);
        std::filesystem::create_directories(updScratch / L"ro-install", error);
        std::filesystem::create_directories(updScratch / L"data", error);

        const std::string oldBinary = "old-winpplus-v1.0.2-binary";
        const std::string newBinary(48 * 1024, 'N');
        {
            std::ofstream f1(updScratch / L"install" / L"WinPPlus.exe", std::ios::binary);
            f1.write(oldBinary.data(), static_cast<std::streamsize>(oldBinary.size()));
            std::ofstream f2(updScratch / L"ro-install" / L"WinPPlus.exe", std::ios::binary);
            f2.write(oldBinary.data(), static_cast<std::streamsize>(oldBinary.size()));
        }
        const std::wstring newShaW = Sha256Bytes(newBinary.data(), newBinary.size());
        std::string newShaA;
        for (wchar_t ch : newShaW)
            newShaA.push_back(static_cast<char>(ch));

        SOCKET listenSock = wsaStarted ? socket(AF_INET, SOCK_STREAM, IPPROTO_TCP) : INVALID_SOCKET;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        int addrLen = sizeof(addr);
        bool serverBound = listenSock != INVALID_SOCKET &&
                           bind(listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                           listen(listenSock, SOMAXCONN) == 0 &&
                           getsockname(listenSock, reinterpret_cast<sockaddr*>(&addr), &addrLen) == 0;
        const UINT16 proxyPort = ntohs(addr.sin_port);
        std::atomic<bool> stopServer{false};
        std::atomic<int> proxyRequests{0};

        std::thread mockProxy;
        if (serverBound) {
            mockProxy = std::thread([&]() {
                while (!stopServer.load()) {
                    fd_set readSet{};
                    FD_ZERO(&readSet);
                    FD_SET(listenSock, &readSet);
                    timeval tv{0, 100000};
                    if (select(0, &readSet, nullptr, nullptr, &tv) <= 0)
                        continue;
                    SOCKET client = accept(listenSock, nullptr, nullptr);
                    if (client == INVALID_SOCKET)
                        break;
                    char reqBuf[2048]{};
                    const int n = recv(client, reqBuf, sizeof(reqBuf) - 1, 0);
                    if (n > 0) {
                        const std::string req(reqBuf, static_cast<std::size_t>(n));
                        if (req.find("http://github.winpplus-test.invalid/") != std::string::npos)
                            proxyRequests.fetch_add(1);
                        std::string body;
                        std::string contentType = "application/json";
                        if (req.find("/latest.json") != std::string::npos) {
                            body = "{\"version\":\"99.0.0\",\"platforms\":{\"windows-x86_64\":{"
                                   "\"filename\":\"WinPPlus.exe\",\"sha256\":\"" +
                                   newShaA + "\",\"size\":" + std::to_string(newBinary.size()) +
                                   ",\"url\":\"http://github.winpplus-test.invalid/WinPPlus.exe\"}}}";
                        } else if (req.find("/tampered.json") != std::string::npos) {
                            body = "{\"version\":\"99.0.0\",\"platforms\":{\"windows-x86_64\":{"
                                   "\"filename\":\"WinPPlus.exe\",\"sha256\":\"" +
                                   std::string(64, '0') + "\",\"size\":16,"
                                   "\"url\":\"http://github.winpplus-test.invalid/bad.exe\"}}}";
                        } else if (req.find("/emptysha.json") != std::string::npos) {
                            body = "{\"version\":\"99.0.0\",\"platforms\":{\"windows-x86_64\":{"
                                   "\"filename\":\"WinPPlus.exe\",\"sha256\":\"\",\"size\":16,"
                                   "\"url\":\"http://github.winpplus-test.invalid/bad.exe\"}}}";
                        } else if (req.find("/bad.exe") != std::string::npos) {
                            contentType = "application/octet-stream";
                            body = "corrupted-binary";
                        } else {
                            contentType = "application/octet-stream";
                            body = newBinary;
                        }
                        const std::string header =
                            "HTTP/1.1 200 OK\r\nContent-Type: " + contentType +
                            "\r\nContent-Length: " + std::to_string(body.size()) +
                            "\r\nConnection: close\r\n\r\n";
                        send(client, header.data(), static_cast<int>(header.size()), 0);
                        std::size_t sent = 0;
                        while (sent < body.size()) {
                            const int chunk = static_cast<int>(std::min<std::size_t>(8192, body.size() - sent));
                            const int w = send(client, body.data() + sent, chunk, 0);
                            if (w <= 0)
                                break;
                            sent += static_cast<std::size_t>(w);
                        }
                    }
                    closesocket(client);
                }
            });
        }

        const std::wstring proxyUrl = L"http://127.0.0.1:" + std::to_wstring(proxyPort);
        const std::wstring remoteManifestUrl = L"http://github.winpplus-test.invalid/latest.json";
        bool sawProgress = false;
        bool sawProgress100 = false;
        std::optional<PreparedUpdate> prepared;
        std::wstring updErr;
        const auto targetWritableExe = updScratch / L"install" / L"WinPPlus.exe";
        const bool okWritable =
            serverBound &&
            CheckAndPrepareUpdate(
                L"1.0.2", remoteManifestUrl, proxyUrl, updScratch / L"data", targetWritableExe, true, nullptr,
                [&](const DownloadProgress& prog) {
                    if (prog.version == L"99.0.0") {
                        sawProgress = true;
                        if (prog.progress == 100)
                            sawProgress100 = true;
                    }
                },
                prepared, updErr);
        std::ifstream replacedIn(targetWritableExe, std::ios::binary);
        const std::string replacedBytes((std::istreambuf_iterator<char>(replacedIn)),
                                        std::istreambuf_iterator<char>());
        replacedIn.close();
        int oldBackupCount = 0;
        for (const auto& entry : std::filesystem::directory_iterator(updScratch / L"install", error)) {
            if (entry.path().filename().wstring().find(L".old.") != std::wstring::npos)
                ++oldBackupCount;
        }
        check(okWritable && prepared.has_value() && !prepared->needsElevation && proxyRequests.load() >= 2 &&
                  sawProgress && sawProgress100 && replacedBytes == newBinary && oldBackupCount == 1,
              "updater downloads via system proxy, verifies SHA-256, and pre-replaces EXE in place for silent next-boot update");

        CleanupOldUpdateFiles(updScratch / L"install");
        int remainingOlds = 0;
        for (const auto& entry : std::filesystem::directory_iterator(updScratch / L"install", error)) {
            if (entry.path().filename().wstring().find(L".old.") != std::wstring::npos)
                ++remainingOlds;
        }
        check(remainingOlds == 0, "updater cleans up previous .old.<ts> backups on startup");

        // Read-only install directory stages update with needsElevation = true without modifying target.
        std::optional<PreparedUpdate> stagedOnly;
        const auto targetRoExe = updScratch / L"ro-install" / L"WinPPlus.exe";
        const bool okStaged =
            serverBound && CheckAndPrepareUpdate(L"1.0.2", remoteManifestUrl, proxyUrl, updScratch / L"data",
                                                 targetRoExe, false, nullptr, [](const DownloadProgress&) {},
                                                 stagedOnly, updErr);
        std::ifstream roBeforeIn(targetRoExe, std::ios::binary);
        const std::string roBeforeBytes((std::istreambuf_iterator<char>(roBeforeIn)),
                                        std::istreambuf_iterator<char>());
        roBeforeIn.close();
        check(okStaged && stagedOnly.has_value() && stagedOnly->needsElevation && roBeforeBytes == oldBinary &&
                  std::filesystem::exists(stagedOnly->stagedExe, error),
              "updater stages verified binary without touching read-only install directory until user authorizes elevation");

        const bool appliedElevated =
            stagedOnly.has_value() && ApplyStagedExecutable(stagedOnly->stagedExe, targetRoExe, updErr);
        std::ifstream roAfterIn(targetRoExe, std::ios::binary);
        const std::string roAfterBytes((std::istreambuf_iterator<char>(roAfterIn)),
                                       std::istreambuf_iterator<char>());
        roAfterIn.close();
        check(appliedElevated && roAfterBytes == newBinary,
              "elevated helper replaces read-only target executable from staged payload");

        // Tampered binary & empty SHA-256 must be rejected without touching existing executable.
        std::optional<PreparedUpdate> badPrepared;
        const bool tamperedOk =
            serverBound && CheckAndPrepareUpdate(L"1.0.2", L"http://github.winpplus-test.invalid/tampered.json",
                                                 proxyUrl, updScratch / L"data", targetRoExe, true, nullptr,
                                                 [](const DownloadProgress&) {}, badPrepared, updErr);
        const bool emptyShaOk =
            serverBound && CheckAndPrepareUpdate(L"1.0.2", L"http://github.winpplus-test.invalid/emptysha.json",
                                                 proxyUrl, updScratch / L"data", targetRoExe, true, nullptr,
                                                 [](const DownloadProgress&) {}, badPrepared, updErr);
        check(!tamperedOk && !emptyShaOk && !badPrepared.has_value(),
              "updater rejects tampered payloads and manifests without valid SHA-256");

        // Up-to-date version returns success with nullopt (no download).
        std::optional<PreparedUpdate> upToDatePrepared;
        const bool upToDateOk =
            serverBound && CheckAndPrepareUpdate(L"99.0.0", remoteManifestUrl, proxyUrl, updScratch / L"data",
                                                 targetRoExe, true, nullptr, [](const DownloadProgress&) {},
                                                 upToDatePrepared, updErr);
        check(upToDateOk && !upToDatePrepared.has_value(),
              "updater stays idle when current version is already up to date");

        // UpdateCoordinator automatically checks on first startup via env proxy + manifest URL,
        // pre-replaces binary in background, and posts kUpdateChanged to transition UI to ReadyToRestart.
        const auto coordDir = updScratch / L"coord-install";
        std::filesystem::create_directories(coordDir, error);
        const auto coordExe = coordDir / L"WinPPlus.exe";
        {
            std::ofstream cf(coordExe, std::ios::binary);
            cf.write(oldBinary.data(), static_cast<std::streamsize>(oldBinary.size()));
        }
        SetEnvironmentVariableW(L"WINPPLUS_UPDATE_MANIFEST_URL", remoteManifestUrl.c_str());
        SetEnvironmentVariableW(L"HTTPS_PROXY", proxyUrl.c_str());
        {
            UpdateCoordinator coord(updScratch / L"coord-data", coordExe, trayWindow, kUpdateChanged);
            coord.Start();
            for (int waitIdx = 0; waitIdx < 100 && coord.Snapshot().phase != UpdatePhase::ReadyToRestart; ++waitIdx) {
                Sleep(25);
            }
            const auto snap = coord.Snapshot();
            coord.Stop();
            std::ifstream coordIn(coordExe, std::ios::binary);
            const std::string coordBytes((std::istreambuf_iterator<char>(coordIn)),
                                         std::istreambuf_iterator<char>());
            coordIn.close();
            check(snap.phase == UpdatePhase::ReadyToRestart && snap.version == L"99.0.0" && coordBytes == newBinary,
                  "UpdateCoordinator checks automatically on startup and silently pre-replaces binary");
        }
        SetEnvironmentVariableW(L"WINPPLUS_UPDATE_MANIFEST_URL", nullptr);
        SetEnvironmentVariableW(L"HTTPS_PROXY", nullptr);
        pump();

        stopServer.store(true);
        if (listenSock != INVALID_SOCKET)
            closesocket(listenSock);
        if (mockProxy.joinable())
            mockProxy.join();
        if (wsaStarted)
            WSACleanup();
        std::filesystem::remove_all(updScratch, error);

        const ULONGLONG waitStart = GetTickCount64();
        WaitForProcessExit(0, 2000);
        WaitForProcessExit(GetCurrentProcessId(), 2000);
        check(GetTickCount64() - waitStart < 1000,
              "WaitForProcessExit returns immediately for zero or self PID");

        // 5. UI visibility rules: NO update button in normal Idle state; visible disabled progress pill
        //    during Downloading; visible enabled restart button when ReadyToRestart.
        ShowSettings();
        SetUpdateViewForTest(UpdateStatusView{});
        pump();
        HWND updateBtn = GetDlgItem(settingsWindow, 108);
        check(!updateBtn || !IsWindowVisible(updateBtn),
              "settings hides update button completely in normal idle state (no manual check button)");

        UpdateStatusView dlView;
        dlView.phase = UpdatePhase::Downloading;
        dlView.version = L"1.0.3";
        dlView.progress = 45;
        dlView.downloadedBytes = 300 * 1024;
        dlView.totalBytes = 660 * 1024;
        dlView.speedBps = 1200 * 1024;
        SetUpdateViewForTest(dlView);
        pump();
        updateBtn = GetDlgItem(settingsWindow, 108);
        check(updateBtn && IsWindowVisible(updateBtn) && !IsWindowEnabled(updateBtn),
              "settings shows non-clickable downloading progress pill while update downloads in background");

        UpdateStatusView readyView;
        readyView.phase = UpdatePhase::ReadyToRestart;
        readyView.version = L"1.0.3";
        SetUpdateViewForTest(readyView);
        pump();
        updateBtn = GetDlgItem(settingsWindow, 108);
        wchar_t btnLabel[128]{};
        if (updateBtn)
            GetWindowTextW(updateBtn, btnLabel, ARRAYSIZE(btnLabel));
        check(updateBtn && IsWindowVisible(updateBtn) && IsWindowEnabled(updateBtn) &&
                  std::wstring(btnLabel).find(L"1.0.3") != std::wstring::npos,
              "settings shows clickable Update v1.0.3 restart button once new version is prepared");

        SetUpdateViewForTest(UpdateStatusView{});
        pump();
    }
    SendMessageW(settingsWindow, WM_CLOSE, 0, 0);
    check(!IsWindowVisible(settingsWindow) && IsWindow(trayWindow),
          "settings close hides without quitting tray");
    if (settingsWindow)
        DestroyWindow(settingsWindow);
    settingsWindow = nullptr;
    DestroyWindow(trayWindow);
    trayWindow = nullptr;
    failures += RunStartupTests(report);
    report << "FAILURES " << failures << "\n";
    return failures ? 3 : 0;
}
