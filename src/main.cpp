#include "application.h"
#include "platform_support.h"
#include "updater.h"
#include <shellapi.h>

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    if (!RequireWindows10())
        return ERROR_OLD_WIN_VERSION;
    int count{};
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments)
        return 1;
    AppOptions options;
    std::filesystem::path applyFrom;
    std::filesystem::path applyTo;
    for (int i = 1; i < count; ++i) {
        if (wcscmp(arguments[i], L"--background") == 0)
            options.background = true;
        else if (wcscmp(arguments[i], L"--preview-menu") == 0)
            options.preview = true;
        else if (wcscmp(arguments[i], L"--dry-run") == 0)
            options.dryRun = true;
        else if (wcscmp(arguments[i], L"--self-test") == 0)
            options.selfTest = true;
        else if (wcscmp(arguments[i], L"--report-path") == 0 && i + 1 < count)
            options.reportPath = arguments[++i];
        else if (wcscmp(arguments[i], L"--wait-pid") == 0 && i + 1 < count)
            options.waitPid = static_cast<DWORD>(std::wcstoul(arguments[++i], nullptr, 10));
        else if (wcscmp(arguments[i], L"--apply-update-from") == 0 && i + 1 < count)
            applyFrom = arguments[++i];
        else if (wcscmp(arguments[i], L"--apply-update-to") == 0 && i + 1 < count)
            applyTo = arguments[++i];
    }
    LocalFree(arguments);
    if (!applyFrom.empty() && !applyTo.empty()) {
        std::wstring applyError;
        return winpplus::updater::ApplyStagedExecutable(applyFrom, applyTo, applyError) ? 0 : 2;
    }
    Application app(options);
    return app.Run(instance);
}
