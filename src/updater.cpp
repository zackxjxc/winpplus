#include "updater.h"
#include "app_version.h"

#include <bcrypt.h>
#include <shellapi.h>
#include <winhttp.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

namespace winpplus::updater {
namespace {

std::wstring TrimWide(std::wstring_view input) {
    std::size_t start = 0;
    while (start < input.size() && std::iswspace(input[start]))
        ++start;
    std::size_t end = input.size();
    while (end > start && std::iswspace(input[end - 1]))
        --end;
    return std::wstring(input.substr(start, end - start));
}

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty())
        return {};
    const int chars =
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (chars <= 0)
        return {};
    std::wstring wide(static_cast<std::size_t>(chars), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), chars))
        return {};
    return wide;
}

std::wstring LowerAsciiWide(std::wstring_view input) {
    std::wstring out;
    out.reserve(input.size());
    for (wchar_t ch : input) {
        if (ch >= L'A' && ch <= L'Z')
            out.push_back(static_cast<wchar_t>(ch - L'A' + L'a'));
        else
            out.push_back(ch);
    }
    return out;
}

bool StartsWithIgnoreCase(std::wstring_view value, std::wstring_view prefix) {
    if (value.size() < prefix.size())
        return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        wchar_t a = value[i];
        wchar_t b = prefix[i];
        if (a >= L'A' && a <= L'Z')
            a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z')
            b = static_cast<wchar_t>(b - L'A' + L'a');
        if (a != b)
            return false;
    }
    return true;
}

bool IsValidSha256Hex(std::wstring_view hex) {
    if (hex.size() != 64)
        return false;
    for (wchar_t ch : hex) {
        const bool digit = (ch >= L'0' && ch <= L'9');
        const bool lower = (ch >= L'a' && ch <= L'f');
        const bool upper = (ch >= L'A' && ch <= L'F');
        if (!digit && !lower && !upper)
            return false;
    }
    return true;
}

std::uint64_t NowUnixSeconds() {
    const auto now = std::chrono::system_clock::now();
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    return secs > 0 ? static_cast<std::uint64_t>(secs) : 0;
}

std::wstring ReadEnvVar(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed <= 1)
        return {};
    std::wstring buf(static_cast<std::size_t>(needed - 1), L'\0');
    const DWORD copied = GetEnvironmentVariableW(name, buf.data(), needed);
    if (copied == 0 || copied >= needed)
        return {};
    buf.resize(copied);
    return TrimWide(buf);
}

std::wstring QuoteWindowsArg(std::wstring_view arg) {
    const bool needsQuotes = arg.empty() || arg.find_first_of(L" \t\"") != std::wstring_view::npos;
    if (!needsQuotes)
        return std::wstring(arg);
    std::wstring out = L"\"";
    std::size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            out.append(backslashes, L'\\');
            backslashes = 0;
            out.push_back(ch);
        }
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

struct CrackedUrl {
    bool https{};
    INTERNET_PORT port{};
    std::wstring host;
    std::wstring pathAndQuery;
};

bool CrackHttpUrl(std::wstring_view url, CrackedUrl& out) {
    URL_COMPONENTS comp{};
    comp.dwStructSize = sizeof(comp);
    comp.dwHostNameLength = static_cast<DWORD>(-1);
    comp.dwUrlPathLength = static_cast<DWORD>(-1);
    comp.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.data(), static_cast<DWORD>(url.size()), 0, &comp))
        return false;
    if (comp.nScheme != INTERNET_SCHEME_HTTP && comp.nScheme != INTERNET_SCHEME_HTTPS)
        return false;
    if (!comp.lpszHostName || comp.dwHostNameLength == 0)
        return false;
    out.https = comp.nScheme == INTERNET_SCHEME_HTTPS;
    out.port = comp.nPort;
    out.host.assign(comp.lpszHostName, comp.dwHostNameLength);
    out.pathAndQuery.clear();
    if (comp.lpszUrlPath && comp.dwUrlPathLength > 0)
        out.pathAndQuery.append(comp.lpszUrlPath, comp.dwUrlPathLength);
    else
        out.pathAndQuery = L"/";
    if (comp.lpszExtraInfo && comp.dwExtraInfoLength > 0)
        out.pathAndQuery.append(comp.lpszExtraInfo, comp.dwExtraInfoLength);
    return true;
}

std::wstring ResolveAssetUrl(std::wstring_view manifestUrl, std::wstring_view assetUrl) {
    if (StartsWithIgnoreCase(assetUrl, L"http://") || StartsWithIgnoreCase(assetUrl, L"https://"))
        return std::wstring(assetUrl);
    CrackedUrl base{};
    if (!CrackHttpUrl(manifestUrl, base))
        return std::wstring(assetUrl);
    std::wstring origin = (base.https ? L"https://" : L"http://") + base.host;
    if ((base.https && base.port != INTERNET_DEFAULT_HTTPS_PORT) ||
        (!base.https && base.port != INTERNET_DEFAULT_HTTP_PORT)) {
        origin += L":" + std::to_wstring(base.port);
    }
    if (!assetUrl.empty() && assetUrl.front() == L'/')
        return origin + std::wstring(assetUrl);
    const auto slash = base.pathAndQuery.find_last_of(L'/');
    const std::wstring dir = slash == std::wstring::npos ? L"/" : base.pathAndQuery.substr(0, slash + 1);
    return origin + dir + std::wstring(assetUrl);
}

struct WinHttpHandle {
    HINTERNET h{};
    explicit WinHttpHandle(HINTERNET handle = nullptr) : h(handle) {}
    ~WinHttpHandle() {
        if (h)
            WinHttpCloseHandle(h);
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    explicit operator bool() const { return h != nullptr; }
};

bool HttpGetStream(std::wstring_view url, std::wstring_view proxyUrl, int timeoutMs,
                   const std::atomic<bool>* cancelFlag,
                   const std::function<bool(std::optional<std::uint64_t> totalBytes, const BYTE* chunk,
                                            std::size_t chunkLen)>& onChunk,
                   std::wstring& errorOut) {
    CrackedUrl parsed{};
    if (!CrackHttpUrl(url, parsed)) {
        errorOut = L"Invalid update URL";
        return false;
    }
    const bool isLoopbackTarget =
        _wcsicmp(parsed.host.c_str(), L"127.0.0.1") == 0 || _wcsicmp(parsed.host.c_str(), L"localhost") == 0;
    const bool useProxy = !proxyUrl.empty() && !isLoopbackTarget;
    const std::wstring userAgent = std::wstring(L"WinPPlus/") + kAppVersion;
    const std::wstring proxyStr(proxyUrl);

    WinHttpHandle session(WinHttpOpen(
        userAgent.c_str(), useProxy ? WINHTTP_ACCESS_TYPE_NAMED_PROXY : WINHTTP_ACCESS_TYPE_NO_PROXY,
        useProxy ? proxyStr.c_str() : WINHTTP_NO_PROXY_NAME,
        useProxy ? L"<local>;127.0.0.1;localhost" : WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) {
        errorOut = L"WinHttpOpen failed: " + std::to_wstring(GetLastError());
        return false;
    }
    WinHttpSetTimeouts(session.h, 15000, 15000, 30000, timeoutMs);

    WinHttpHandle connect(WinHttpConnect(session.h, parsed.host.c_str(), parsed.port, 0));
    if (!connect) {
        errorOut = L"WinHttpConnect failed: " + std::to_wstring(GetLastError());
        return false;
    }

    const DWORD reqFlags = (parsed.https ? WINHTTP_FLAG_SECURE : 0) | WINHTTP_FLAG_REFRESH;
    WinHttpHandle request(WinHttpOpenRequest(connect.h, L"GET", parsed.pathAndQuery.c_str(), nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags));
    if (!request) {
        errorOut = L"WinHttpOpenRequest failed: " + std::to_wstring(GetLastError());
        return false;
    }

    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) {
        errorOut = L"HTTP request failed: " + std::to_wstring(GetLastError());
        return false;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX) ||
        statusCode < 200 || statusCode >= 300) {
        errorOut = L"HTTP status " + std::to_wstring(statusCode);
        return false;
    }

    std::optional<std::uint64_t> contentLength;
    wchar_t lenBuf[64]{};
    DWORD lenBufBytes = sizeof(lenBuf);
    if (WinHttpQueryHeaders(request.h, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, lenBuf,
                            &lenBufBytes, WINHTTP_NO_HEADER_INDEX)) {
        wchar_t* endPtr = nullptr;
        const unsigned long long parsedLen = std::wcstoull(lenBuf, &endPtr, 10);
        if (endPtr != lenBuf)
            contentLength = static_cast<std::uint64_t>(parsedLen);
    }

    std::vector<BYTE> buffer(32 * 1024);
    for (;;) {
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
            errorOut = L"cancelled";
            return false;
        }
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.h, &available)) {
            errorOut = L"WinHttpQueryDataAvailable failed: " + std::to_wstring(GetLastError());
            return false;
        }
        if (available == 0)
            break;
        while (available > 0) {
            if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) {
                errorOut = L"cancelled";
                return false;
            }
            const DWORD toRead = std::min<DWORD>(available, static_cast<DWORD>(buffer.size()));
            DWORD bytesRead = 0;
            if (!WinHttpReadData(request.h, buffer.data(), toRead, &bytesRead)) {
                errorOut = L"WinHttpReadData failed: " + std::to_wstring(GetLastError());
                return false;
            }
            if (bytesRead == 0) {
                available = 0;
                break;
            }
            if (!onChunk(contentLength, buffer.data(), bytesRead)) {
                errorOut = L"aborted";
                return false;
            }
            available -= bytesRead;
        }
    }
    return true;
}

std::wstring FormatBytesCount(std::uint64_t bytes) {
    wchar_t buf[64]{};
    if (bytes >= 1024ull * 1024ull) {
        const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
        swprintf_s(buf, L"%.1f MB", mb);
    } else {
        const std::uint64_t kb = std::max<std::uint64_t>(1, (bytes + 512) / 1024);
        swprintf_s(buf, L"%llu KB", static_cast<unsigned long long>(kb));
    }
    return buf;
}

} // namespace

bool ParseSemverTriple(std::wstring_view raw, std::array<std::uint64_t, 3>& out) {
    std::wstring trimmed = TrimWide(raw);
    std::wstring_view view(trimmed);
    if (!view.empty() && (view.front() == L'v' || view.front() == L'V'))
        view.remove_prefix(1);
    if (view.empty())
        return false;

    for (std::size_t partIdx = 0; partIdx < 3; ++partIdx) {
        const std::size_t dot = view.find(L'.');
        if (partIdx < 2 && dot == std::wstring_view::npos)
            return false;
        if (partIdx == 2 && dot != std::wstring_view::npos)
            return false;
        const std::wstring_view token = partIdx < 2 ? view.substr(0, dot) : view;
        if (token.empty())
            return false;
        std::uint64_t value = 0;
        for (wchar_t ch : token) {
            if (ch < L'0' || ch > L'9')
                return false;
            const std::uint64_t digit = static_cast<std::uint64_t>(ch - L'0');
            if (value > (UINT64_MAX - digit) / 10)
                return false;
            value = value * 10 + digit;
        }
        out[partIdx] = value;
        if (partIdx < 2)
            view.remove_prefix(dot + 1);
    }
    return true;
}

bool IsNewerVersion(std::wstring_view currentVersion, std::wstring_view candidateVersion) {
    std::array<std::uint64_t, 3> cur{}, next{};
    if (!ParseSemverTriple(currentVersion, cur) || !ParseSemverTriple(candidateVersion, next))
        return false;
    return next > cur;
}

bool ParseUpdateManifestJson(std::string_view jsonUtf8, UpdateManifest& out) {
    out = UpdateManifest{};
    const auto root = nlohmann::json::parse(jsonUtf8.begin(), jsonUtf8.end(), nullptr, false);
    if (root.is_discarded() || !root.is_object())
        return false;

    const auto verIt = root.find("version");
    if (verIt == root.end() || !verIt->is_string())
        return false;
    out.version = TrimWide(Utf8ToWide(verIt->get_ref<const std::string&>()));
    if (out.version.empty())
        return false;

    if (const auto pubIt = root.find("published_at"); pubIt != root.end() && pubIt->is_string())
        out.publishedAt = Utf8ToWide(pubIt->get_ref<const std::string&>());
    if (const auto notesIt = root.find("notes"); notesIt != root.end() && notesIt->is_string())
        out.notes = Utf8ToWide(notesIt->get_ref<const std::string&>());

    const auto platIt = root.find("platforms");
    if (platIt == root.end() || !platIt->is_object())
        return false;

    const auto winIt = platIt->find("windows-x86_64");
    if (winIt != platIt->end() && winIt->is_object()) {
        const auto& assetObj = *winIt;
        if (const auto urlIt = assetObj.find("url"); urlIt != assetObj.end() && urlIt->is_string()) {
            out.windowsX64.url = TrimWide(Utf8ToWide(urlIt->get_ref<const std::string&>()));
            if (const auto fnIt = assetObj.find("filename"); fnIt != assetObj.end() && fnIt->is_string())
                out.windowsX64.filename = TrimWide(Utf8ToWide(fnIt->get_ref<const std::string&>()));
            if (const auto shaIt = assetObj.find("sha256"); shaIt != assetObj.end() && shaIt->is_string())
                out.windowsX64.sha256 = LowerAsciiWide(TrimWide(Utf8ToWide(shaIt->get_ref<const std::string&>())));
            if (const auto sizeIt = assetObj.find("size");
                sizeIt != assetObj.end() && (sizeIt->is_number_unsigned() || (sizeIt->is_number_integer() && sizeIt->get<std::int64_t>() >= 0))) {
                out.windowsX64.size = sizeIt->get<std::uint64_t>();
            }
            out.hasWindowsX64 = !out.windowsX64.url.empty();
        }
    }
    return true;
}

std::wstring NormalizeHttpProxyUrl(std::wstring_view raw) {
    const std::wstring trimmed = TrimWide(raw);
    if (trimmed.empty())
        return {};
    if (StartsWithIgnoreCase(trimmed, L"http://") || StartsWithIgnoreCase(trimmed, L"https://"))
        return trimmed;
    if (trimmed.find(L"://") != std::wstring::npos)
        return {};
    return L"http://" + trimmed;
}

std::wstring ParseWindowsProxyServer(std::wstring_view raw) {
    const std::wstring trimmed = TrimWide(raw);
    if (trimmed.empty())
        return {};
    if (trimmed.find(L'=') != std::wstring::npos) {
        std::wstring httpsVal;
        std::wstring httpVal;
        std::size_t start = 0;
        while (start < trimmed.size()) {
            const std::size_t semi = trimmed.find(L';', start);
            const std::wstring_view part =
                semi == std::wstring::npos ? std::wstring_view(trimmed).substr(start)
                                           : std::wstring_view(trimmed).substr(start, semi - start);
            start = semi == std::wstring::npos ? trimmed.size() : semi + 1;
            const std::size_t eq = part.find(L'=');
            if (eq == std::wstring_view::npos)
                continue;
            const std::wstring key = LowerAsciiWide(TrimWide(part.substr(0, eq)));
            const std::wstring val = TrimWide(part.substr(eq + 1));
            if (val.empty())
                continue;
            if (key == L"https")
                httpsVal = val;
            else if (key == L"http")
                httpVal = val;
        }
        const std::wstring& chosen = !httpsVal.empty() ? httpsVal : httpVal;
        return chosen.empty() ? std::wstring{} : NormalizeHttpProxyUrl(chosen);
    }
    return NormalizeHttpProxyUrl(trimmed);
}

std::wstring DetectSystemProxyUrl() {
    for (const wchar_t* envName :
         {L"HTTPS_PROXY", L"https_proxy", L"HTTP_PROXY", L"http_proxy", L"ALL_PROXY", L"all_proxy"}) {
        const std::wstring val = ReadEnvVar(envName);
        if (!val.empty()) {
            const std::wstring normalized = NormalizeHttpProxyUrl(val);
            if (!normalized.empty())
                return normalized;
        }
    }

    constexpr const wchar_t* kInternetSettings =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings";
    DWORD enabled = 0;
    DWORD enabledBytes = sizeof(enabled);
    if (RegGetValueW(HKEY_CURRENT_USER, kInternetSettings, L"ProxyEnable", RRF_RT_REG_DWORD, nullptr, &enabled,
                     &enabledBytes) != ERROR_SUCCESS ||
        enabled == 0) {
        return {};
    }

    wchar_t serverBuf[2048]{};
    DWORD serverBytes = sizeof(serverBuf);
    if (RegGetValueW(HKEY_CURRENT_USER, kInternetSettings, L"ProxyServer", RRF_RT_REG_SZ, nullptr, serverBuf,
                     &serverBytes) != ERROR_SUCCESS) {
        return {};
    }
    return ParseWindowsProxyServer(serverBuf);
}

std::wstring ResolveManifestUrl() {
    const std::wstring overrideUrl = ReadEnvVar(L"WINPPLUS_UPDATE_MANIFEST_URL");
    return overrideUrl.empty() ? std::wstring(kDefaultManifestUrl) : overrideUrl;
}

std::wstring Sha256Bytes(const void* data, std::size_t size) {
    BCRYPT_ALG_HANDLE alg{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        return {};
    BCRYPT_HASH_HANDLE hash{};
    std::array<BYTE, 32> digest{};
    bool ok = false;
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
        ok = true;
        const auto* ptr = static_cast<const BYTE*>(data);
        std::size_t remaining = size;
        while (remaining > 0) {
            const ULONG chunk = static_cast<ULONG>(std::min<std::size_t>(remaining, 64 * 1024 * 1024));
            if (BCryptHashData(hash, const_cast<BYTE*>(ptr), chunk, 0) < 0) {
                ok = false;
                break;
            }
            ptr += chunk;
            remaining -= chunk;
        }
        if (ok && BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0)
            ok = false;
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok)
        return {};
    static constexpr wchar_t kHex[] = L"0123456789abcdef";
    std::wstring hex;
    hex.reserve(64);
    for (BYTE b : digest) {
        hex.push_back(kHex[b >> 4]);
        hex.push_back(kHex[b & 0x0Fu]);
    }
    return hex;
}

std::wstring Sha256File(const std::filesystem::path& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return {};
    BCRYPT_ALG_HANDLE alg{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        CloseHandle(file);
        return {};
    }
    BCRYPT_HASH_HANDLE hash{};
    std::array<BYTE, 32> digest{};
    bool ok = false;
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
        ok = true;
        std::vector<BYTE> buf(64 * 1024);
        for (;;) {
            DWORD read = 0;
            if (!ReadFile(file, buf.data(), static_cast<DWORD>(buf.size()), &read, nullptr)) {
                ok = false;
                break;
            }
            if (read == 0)
                break;
            if (BCryptHashData(hash, buf.data(), read, 0) < 0) {
                ok = false;
                break;
            }
        }
        if (ok && BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0)
            ok = false;
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(file);
    if (!ok)
        return {};
    static constexpr wchar_t kHex[] = L"0123456789abcdef";
    std::wstring hex;
    hex.reserve(64);
    for (BYTE b : digest) {
        hex.push_back(kHex[b >> 4]);
        hex.push_back(kHex[b & 0x0Fu]);
    }
    return hex;
}

bool CanWriteDirectory(const std::filesystem::path& directory) {
    if (directory.empty())
        return false;
    const auto probe = directory / (L".winpplus-update-probe-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                    std::to_wstring(GetTickCount64()));
    HANDLE file = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    CloseHandle(file);
    DeleteFileW(probe.c_str());
    return true;
}

void CleanupOldUpdateFiles(const std::filesystem::path& installDir, std::wstring_view keepSuffix) {
    std::error_code ec;
    if (installDir.empty() || !std::filesystem::exists(installDir, ec))
        return;
    for (const auto& entry : std::filesystem::directory_iterator(installDir, ec)) {
        const std::wstring name = entry.path().filename().wstring();
        const bool isOldBackup = name.find(L".old.") != std::wstring::npos;
        const bool isProbe = name.starts_with(L".winpplus-update-probe-");
        if (!isOldBackup && !isProbe)
            continue;
        if (!keepSuffix.empty() && name.ends_with(keepSuffix))
            continue;
        std::error_code rmEc;
        if (entry.is_directory(rmEc))
            std::filesystem::remove_all(entry.path(), rmEc);
        else
            std::filesystem::remove(entry.path(), rmEc);
    }
}

bool ApplyStagedExecutable(const std::filesystem::path& stagedExe, const std::filesystem::path& targetExe,
                           std::wstring& errorOut) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(stagedExe, ec) || std::filesystem::file_size(stagedExe, ec) == 0) {
        errorOut = L"Staged update executable is missing or empty";
        return false;
    }
    const auto installDir = targetExe.parent_path();
    if (!installDir.empty())
        std::filesystem::create_directories(installDir, ec);

    const std::wstring stagedSha = Sha256File(stagedExe);
    if (stagedSha.empty()) {
        errorOut = L"Could not hash staged executable";
        return false;
    }
    if (std::filesystem::is_regular_file(targetExe, ec)) {
        const std::wstring existingSha = Sha256File(targetExe);
        if (!existingSha.empty() && _wcsicmp(stagedSha.c_str(), existingSha.c_str()) == 0)
            return true;
    }

    const std::wstring suffix = L".old." + std::to_wstring(NowUnixSeconds()) + L"." +
                                std::to_wstring(GetTickCount64() & 0xFFFFu);
    std::filesystem::path backupPath;
    if (std::filesystem::exists(targetExe, ec)) {
        backupPath = targetExe;
        backupPath += suffix;
        if (!MoveFileExW(targetExe.c_str(), backupPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            errorOut = L"MoveFileExW backup failed: " + std::to_wstring(GetLastError());
            return false;
        }
    }

    if (!CopyFileW(stagedExe.c_str(), targetExe.c_str(), FALSE)) {
        const DWORD copyErr = GetLastError();
        if (!backupPath.empty())
            MoveFileExW(backupPath.c_str(), targetExe.c_str(), MOVEFILE_REPLACE_EXISTING);
        errorOut = L"CopyFileW update failed: " + std::to_wstring(copyErr);
        return false;
    }

    if (!installDir.empty())
        CleanupOldUpdateFiles(installDir, suffix);
    return true;
}

bool CheckAndPrepareUpdate(std::wstring_view currentVersion, std::wstring_view manifestUrl,
                           std::wstring_view proxyUrl, const std::filesystem::path& dataRoot,
                           const std::filesystem::path& targetExe, bool canWriteInstall,
                           const std::atomic<bool>* cancelFlag,
                           const std::function<void(const DownloadProgress&)>& onProgress,
                           std::optional<PreparedUpdate>& preparedOut, std::wstring& errorOut) {
    preparedOut.reset();
    errorOut.clear();
    const std::wstring trimmedManifestUrl = TrimWide(manifestUrl);
    if (trimmedManifestUrl.empty())
        return true;

    std::string manifestBytes;
    if (!HttpGetStream(
            trimmedManifestUrl, proxyUrl, 15000, cancelFlag,
            [&](std::optional<std::uint64_t>, const BYTE* chunk, std::size_t len) {
                if (manifestBytes.size() + len > 1024 * 1024)
                    return false;
                manifestBytes.append(reinterpret_cast<const char*>(chunk), len);
                return true;
            },
            errorOut)) {
        return false;
    }

    UpdateManifest manifest{};
    if (!ParseUpdateManifestJson(manifestBytes, manifest)) {
        errorOut = L"Invalid latest.json manifest";
        return false;
    }
    if (!IsNewerVersion(currentVersion, manifest.version))
        return true;
    if (!manifest.hasWindowsX64)
        return true;

    const auto& asset = manifest.windowsX64;
    if (!IsValidSha256Hex(asset.sha256)) {
        errorOut = L"Update manifest is missing a valid 64-character SHA-256 digest";
        return false;
    }

    const std::wstring downloadUrl = ResolveAssetUrl(trimmedManifestUrl, asset.url);
    const auto updatesDir = dataRoot / L"updates";
    std::error_code ec;
    std::filesystem::create_directories(updatesDir, ec);
    if (ec) {
        errorOut = L"Could not create updates directory";
        return false;
    }

    const std::optional<std::uint64_t> expectedTotal =
        asset.size > 0 ? std::optional<std::uint64_t>(asset.size) : std::nullopt;
    if (onProgress) {
        DownloadProgress initial{};
        initial.version = manifest.version;
        initial.downloadedBytes = 0;
        initial.totalBytes = expectedTotal;
        if (expectedTotal.has_value())
            initial.progress = 0;
        onProgress(initial);
    }

    std::vector<BYTE> payload;
    if (expectedTotal.has_value() && *expectedTotal <= 64ull * 1024ull * 1024ull)
        payload.reserve(static_cast<std::size_t>(*expectedTotal));

    const ULONGLONG startedTick = GetTickCount64();
    ULONGLONG lastReportTick = startedTick;
    int lastReportedPct = 0;
    std::optional<std::uint64_t> resolvedTotal = expectedTotal;

    if (!HttpGetStream(
            downloadUrl, proxyUrl, 60000, cancelFlag,
            [&](std::optional<std::uint64_t> headerLen, const BYTE* chunk, std::size_t len) {
                if (payload.size() + len > 128ull * 1024ull * 1024ull)
                    return false;
                if (headerLen.has_value() && *headerLen > 0)
                    resolvedTotal = headerLen;
                payload.insert(payload.end(), chunk, chunk + len);

                if (onProgress) {
                    const ULONGLONG nowTick = GetTickCount64();
                    const std::uint64_t downloaded = payload.size();
                    std::optional<int> pct;
                    if (resolvedTotal.has_value() && *resolvedTotal > 0) {
                        const std::uint64_t rawPct = (downloaded * 100ull) / *resolvedTotal;
                        pct = static_cast<int>(std::min<std::uint64_t>(99, rawPct));
                    }
                    const bool pctChanged = pct.has_value() && *pct != lastReportedPct;
                    if (nowTick - lastReportTick >= 250 || pctChanged) {
                        DownloadProgress prog{};
                        prog.version = manifest.version;
                        prog.downloadedBytes = downloaded;
                        prog.totalBytes = resolvedTotal;
                        prog.progress = pct;
                        const ULONGLONG elapsedMs = nowTick - startedTick;
                        if (elapsedMs >= 80)
                            prog.speedBps = (downloaded * 1000ull) / elapsedMs;
                        onProgress(prog);
                        lastReportTick = nowTick;
                        if (pct.has_value())
                            lastReportedPct = *pct;
                    }
                }
                return true;
            },
            errorOut)) {
        return false;
    }

    if (onProgress) {
        DownloadProgress done{};
        done.version = manifest.version;
        done.downloadedBytes = payload.size();
        done.totalBytes = resolvedTotal.has_value() ? resolvedTotal : std::optional<std::uint64_t>(payload.size());
        done.progress = 100;
        const ULONGLONG elapsedMs = std::max<ULONGLONG>(1, GetTickCount64() - startedTick);
        done.speedBps = (payload.size() * 1000ull) / elapsedMs;
        onProgress(done);
    }

    const std::wstring actualSha = Sha256Bytes(payload.data(), payload.size());
    if (actualSha.empty() || _wcsicmp(actualSha.c_str(), asset.sha256.c_str()) != 0) {
        errorOut = L"Update SHA-256 verification failed";
        return false;
    }

    const auto stagingDir = updatesDir / (L"staging-" + manifest.version);
    std::filesystem::remove_all(stagingDir, ec);
    std::filesystem::create_directories(stagingDir, ec);
    const auto stagedExe = stagingDir / L"WinPPlus.exe";
    {
        std::ofstream out(stagedExe, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
        out.close();
        if (!out) {
            errorOut = L"Could not write staged update executable";
            return false;
        }
    }

    if (canWriteInstall) {
        if (!ApplyStagedExecutable(stagedExe, targetExe, errorOut))
            return false;
        std::filesystem::remove_all(stagingDir, ec);
        PreparedUpdate ready{};
        ready.version = manifest.version;
        ready.needsElevation = false;
        ready.targetExe = targetExe;
        preparedOut = std::move(ready);
        return true;
    }

    PreparedUpdate staged{};
    staged.version = manifest.version;
    staged.needsElevation = true;
    staged.targetExe = targetExe;
    staged.stagedExe = stagedExe;
    staged.cleanupDir = stagingDir;
    preparedOut = std::move(staged);
    return true;
}

bool RunElevatedApply(const std::filesystem::path& currentExe, const std::filesystem::path& stagedExe,
                      const std::filesystem::path& targetExe, std::wstring& errorOut) {
    const std::wstring params = L"--apply-update-from " + QuoteWindowsArg(stagedExe.wstring()) +
                                L" --apply-update-to " + QuoteWindowsArg(targetExe.wstring());
    SHELLEXECUTEINFOW info{sizeof(info)};
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"runas";
    info.lpFile = currentExe.c_str();
    info.lpParameters = params.c_str();
    info.nShow = SW_HIDE;

    if (!ShellExecuteExW(&info)) {
        const DWORD err = GetLastError();
        if (err == ERROR_CANCELLED)
            errorOut = L"CANCELLED";
        else
            errorOut = L"ShellExecuteExW failed: " + std::to_wstring(err);
        return false;
    }

    DWORD exitCode = 1;
    if (info.hProcess) {
        WaitForSingleObject(info.hProcess, INFINITE);
        GetExitCodeProcess(info.hProcess, &exitCode);
        CloseHandle(info.hProcess);
    }
    if (exitCode != 0) {
        errorOut = L"Elevated updater exited with code " + std::to_wstring(exitCode);
        return false;
    }
    return true;
}

void WaitForProcessExit(DWORD pid, DWORD maxWaitMs) {
    if (pid == 0 || pid == GetCurrentProcessId())
        return;
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process)
        return;
    WaitForSingleObject(process, maxWaitMs);
    CloseHandle(process);
}

bool RelaunchUpdatedApp(const std::filesystem::path& targetExe, bool background, std::wstring& errorOut) {
    std::wstring cmdLine =
        QuoteWindowsArg(targetExe.wstring()) + L" --wait-pid " + std::to_wstring(GetCurrentProcessId());
    if (background)
        cmdLine += L" --background";

    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    const std::filesystem::path workDir = targetExe.parent_path();
    const BOOL created = CreateProcessW(targetExe.c_str(), cmdLine.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                        workDir.empty() ? nullptr : workDir.c_str(), &si, &pi);
    if (!created) {
        errorOut = L"CreateProcessW failed: " + std::to_wstring(GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

std::wstring FormatDownloadDetail(const UpdateStatusView& view, bool chinese) {
    if (view.phase != UpdatePhase::Downloading)
        return {};
    std::wstring text = chinese ? (L"正在后台下载 v" + view.version) : (L"Downloading v" + view.version);
    if (view.downloadedBytes.has_value()) {
        text += L" · " + FormatBytesCount(*view.downloadedBytes);
        if (view.totalBytes.has_value() && *view.totalBytes > 0)
            text += L" / " + FormatBytesCount(*view.totalBytes);
    }
    if (view.speedBps.has_value() && *view.speedBps > 0)
        text += L" · " + FormatBytesCount(*view.speedBps) + L"/s";
    return text;
}

struct UpdateCoordinator::Impl {
    std::filesystem::path dataRoot;
    std::filesystem::path currentExe;
    HWND notifyWindow{};
    UINT notifyMessage{};

    mutable std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> stopping{false};
    bool applying{};
    std::optional<PreparedUpdate> prepared;
    UpdateStatusView status;
    std::thread worker;

    Impl(std::filesystem::path root, std::filesystem::path exe, HWND hwnd, UINT msg)
        : dataRoot(std::move(root)), currentExe(std::move(exe)), notifyWindow(hwnd), notifyMessage(msg) {}

    void NotifyUi() const {
        if (notifyWindow && notifyMessage)
            PostMessageW(notifyWindow, notifyMessage, 0, 0);
    }

    void RunLoop() {
        const auto installDir = currentExe.parent_path();
        if (!installDir.empty())
            CleanupOldUpdateFiles(installDir);

        const std::wstring delayEnv = ReadEnvVar(L"WINPPLUS_UPDATE_INITIAL_DELAY_SECS");
        if (!delayEnv.empty()) {
            const unsigned long long delaySecs = std::wcstoull(delayEnv.c_str(), nullptr, 10);
            if (delaySecs > 0) {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait_for(lock, std::chrono::seconds(delaySecs),
                            [&] { return stopping.load(std::memory_order_acquire); });
            }
        }

        std::uint32_t consecutiveFailures = 0;
        while (!stopping.load(std::memory_order_acquire)) {
            std::wstring baselineVersion = kAppVersion;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (prepared.has_value() && !prepared->version.empty())
                    baselineVersion = prepared->version;
            }

            const bool canWrite = !installDir.empty() && CanWriteDirectory(installDir);
            const std::wstring manifestUrl = ResolveManifestUrl();
            const std::wstring proxyUrl = DetectSystemProxyUrl();
            std::optional<PreparedUpdate> roundPrepared;
            std::wstring roundError;

            const bool ok = CheckAndPrepareUpdate(
                baselineVersion, manifestUrl, proxyUrl, dataRoot, currentExe, canWrite, &stopping,
                [this](const DownloadProgress& prog) {
                    bool changed = false;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (!prepared.has_value() && !applying) {
                            status.phase = UpdatePhase::Downloading;
                            status.version = prog.version;
                            status.needsElevation = false;
                            status.progress = prog.progress;
                            status.downloadedBytes = prog.downloadedBytes;
                            status.totalBytes = prog.totalBytes;
                            status.speedBps = prog.speedBps;
                            changed = true;
                        }
                    }
                    if (changed)
                        NotifyUi();
                },
                roundPrepared, roundError);

            if (stopping.load(std::memory_order_acquire))
                return;

            bool uiChanged = false;
            if (ok && roundPrepared.has_value()) {
                consecutiveFailures = 0;
                std::lock_guard<std::mutex> lock(mutex);
                status = roundPrepared->ToView();
                prepared = std::move(roundPrepared);
                uiChanged = true;
            } else if (ok) {
                consecutiveFailures = 0;
                std::lock_guard<std::mutex> lock(mutex);
                if (!prepared.has_value() && status.phase == UpdatePhase::Downloading) {
                    status = UpdateStatusView{};
                    uiChanged = true;
                }
            } else {
                consecutiveFailures = std::min<std::uint32_t>(consecutiveFailures + 1, 10);
                std::lock_guard<std::mutex> lock(mutex);
                if (!prepared.has_value() && status.phase == UpdatePhase::Downloading) {
                    status = UpdateStatusView{};
                    uiChanged = true;
                }
            }
            if (uiChanged)
                NotifyUi();

            const std::chrono::seconds sleepDuration =
                !ok ? (consecutiveFailures == 1   ? std::chrono::seconds(60)
                       : consecutiveFailures == 2 ? std::chrono::seconds(300)
                                                  : std::chrono::seconds(1800))
                    : std::chrono::seconds(4 * 3600);

            std::unique_lock<std::mutex> lock(mutex);
            cv.wait_for(lock, sleepDuration, [&] { return stopping.load(std::memory_order_acquire); });
        }
    }
};

UpdateCoordinator::UpdateCoordinator(std::filesystem::path dataRoot, std::filesystem::path currentExe,
                                     HWND notifyWindow, UINT notifyMessage)
    : impl_(std::make_unique<Impl>(std::move(dataRoot), std::move(currentExe), notifyWindow, notifyMessage)) {}

UpdateCoordinator::~UpdateCoordinator() {
    Stop();
}

void UpdateCoordinator::Start() {
    if (impl_->worker.joinable() || impl_->currentExe.empty())
        return;
    impl_->stopping.store(false, std::memory_order_release);
    impl_->worker = std::thread([this] { impl_->RunLoop(); });
}

void UpdateCoordinator::Stop() {
    impl_->stopping.store(true, std::memory_order_release);
    impl_->cv.notify_all();
    if (impl_->worker.joinable())
        impl_->worker.join();
}

UpdateStatusView UpdateCoordinator::Snapshot() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->status;
}

bool UpdateCoordinator::ApplyAndRelaunch(bool reopenSettings, std::wstring& errorOut) {
    PreparedUpdate ready{};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->applying || !impl_->prepared.has_value()) {
            errorOut = L"No prepared update available";
            return false;
        }
        impl_->applying = true;
        ready = *impl_->prepared;
        impl_->status.phase = UpdatePhase::Applying;
    }
    impl_->NotifyUi();

    if (ready.needsElevation) {
        if (!RunElevatedApply(impl_->currentExe, ready.stagedExe, ready.targetExe, errorOut)) {
            {
                std::lock_guard<std::mutex> lock(impl_->mutex);
                impl_->applying = false;
                if (impl_->prepared.has_value())
                    impl_->status = impl_->prepared->ToView();
            }
            impl_->NotifyUi();
            return false;
        }
        if (!ready.cleanupDir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(ready.cleanupDir, ec);
        }
    }

    if (!RelaunchUpdatedApp(ready.targetExe, !reopenSettings, errorOut)) {
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->applying = false;
            if (impl_->prepared.has_value())
                impl_->status = impl_->prepared->ToView();
        }
        impl_->NotifyUi();
        return false;
    }
    return true;
}

} // namespace winpplus::updater
