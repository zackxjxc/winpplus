#include "application.h"
#include "modern_ui.h"

#include <shellapi.h>
#include <algorithm>

bool Application::AddTrayIcon() {
    if (!showTrayIcon) {
        if (trayIconAdded) {
            NOTIFYICONDATAW icon{sizeof(icon)};
            icon.hWnd = trayWindow;
            icon.uID = 1;
            if (!notifyIconFn(NIM_DELETE, &icon)) {
                SetStatus(Tr(L"无法隐藏托盘图标", L"Could not hide the tray icon"));
                return false;
            }
            trayIconAdded = false;
        }
        if (trayIcon) {
            DestroyIcon(trayIcon);
            trayIcon = nullptr;
        }
        return true;
    }
    DWORD lightTheme{}, size = sizeof(lightTheme);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &lightTheme, &size);
    HICON next = modern_ui::CreateAppIcon(GetSystemMetrics(SM_CXSMICON), lightTheme == 0);
    if (!next)
        return false;
    NOTIFYICONDATAW icon{sizeof(icon)};
    icon.hWnd = trayWindow;
    icon.uID = 1;
    icon.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    icon.uCallbackMessage = kTrayEvent;
    icon.hIcon = next;
    wcscpy_s(icon.szTip, winpplus::kTrayTip);
    if (notifyIconFn(trayIconAdded ? NIM_MODIFY : NIM_ADD, &icon)) {
        if (trayIcon)
            DestroyIcon(trayIcon);
        trayIcon = next;
        trayIconAdded = true;
        return true;
    }
    DestroyIcon(next);
    SetStatus(Tr(L"无法显示托盘图标", L"Could not show the tray icon"));
    return false;
}

LRESULT Application::TrayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    static const UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (msg == taskbarCreated) {
        trayIconAdded = false;
        AddTrayIcon();
        return 0;
    }
    if (msg == WM_SETTINGCHANGE || msg == WM_THEMECHANGED) {
        AddTrayIcon();
        return 0;
    }
    if (msg == kShowSettings) {
        ShowSettings();
        return 0;
    }
    if (msg == kUpdateChanged) {
        SyncUpdateStatus();
        return 0;
    }
    if (msg == kMaskStart) {
        maskStartFn();
        return 0;
    }
    if (msg == kResetKeys || msg == WM_WTSSESSION_CHANGE) {
        ResetKeyboardState();
        return 0;
    }
    if (msg == WM_POWERBROADCAST) {
        if (wp == PBT_APMSUSPEND || wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND)
            ResetKeyboardState();
        return TRUE;
    }
    if (msg == kKeyAction) {
        switch (static_cast<KeyAction>(wp)) {
        case KeyAction::Open:
            ShowMenu();
            break;
        case KeyAction::Cycle:
            if (menuWindow)
                ChangeSelection(1);
            else
                ShowMenu();
            break;
        case KeyAction::CycleReverse:
            if (menuWindow)
                ChangeSelection(-1);
            else
                ShowMenu();
            break;
        case KeyAction::Commit:
            if (menuWindow)
                CommitSelection(true);
            break;
        case KeyAction::Confirm:
            if (menuWindow)
                CommitSelection(false);
            break;
        case KeyAction::Dismiss:
            if (menuWindow)
                CloseMenu(true);
            break;
        default:
            break;
        }
        return 0;
    }
    if (msg == kFocusCheck) {
        HWND focus = GetForegroundWindow();
        if (menuWindow && std::find(menus.begin(), menus.end(), focus) == menus.end())
            CloseMenu();
        return 0;
    }
    if (msg == WM_TIMER) {
        if (wp == 2) {
            if (nativeHook && optimizeMode && GetTickCount64() < nativeFastUntil)
                nativeHook->Tick();
            else
                KillTimer(hwnd, 2);
        } else {
            Tick();
        }
        return 0;
    }
    if (msg == WM_DISPLAYCHANGE) {
        if (menuWindow)
            CloseMenu();
        RefreshSettings();
        return 0;
    }
    if (msg == WM_COMMAND) {
        if (LOWORD(wp) == 1)
            ShowSettings();
        if (LOWORD(wp) == 2)
            PostQuitMessage(0);
        if (LOWORD(wp) == 3)
            TriggerUpdateRestart(settingsWindow && IsWindowVisible(settingsWindow));
        return 0;
    }
    if (msg == kTrayEvent) {
        if (lp == WM_LBUTTONDBLCLK)
            ShowSettings();
        else if (lp == WM_RBUTTONUP) {
            HMENU menu = CreatePopupMenu();
            if (updateView.ReadyToApply()) {
                const std::wstring updText =
                    chinese ? (L"升级到 v" + updateView.version) : (L"Update to v" + updateView.version);
                AppendMenuW(menu, MF_STRING, 3, updText.c_str());
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            }
            AppendMenuW(menu, MF_STRING, 1, Tr(L"显示窗口", L"Show window"));
            AppendMenuW(menu, MF_STRING, 2, Tr(L"退出", L"Exit"));
            POINT p{};
            GetCursorPos(&p);
            SetForegroundWindow(hwnd);
            TrackPopupMenu(menu, TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);
            DestroyMenu(menu);
            PostMessageW(hwnd, WM_NULL, 0, 0);
        }
        return 0;
    }
    if (msg == WM_CLOSE) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
