// KeyboardSwitcher - C++ Win32 implementation
// Equivalent of the Python main.py

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <shellapi.h>
#include <mutex>
#include <shlobj.h>
#include <commctrl.h>
#include <strsafe.h>

#include <string>
#include <vector>
#include <set>
#include <map>
#include <algorithm>
#include <functional>
#include <atomic>
#include <fstream>
#include <sstream>
#include <cstdarg>
#include <thread>
#include <cmath>

#include <winhttp.h>
#include <nlohmann/json.hpp>

#include "Config.h"
#include "Languages.h"
#include "InputCache.h"
#include "WindowTracker.h"
#include "TrayIcon.h"
#include "FeedbackLogger.h"
#include "Triage.h"
#include "Security.h"
#include "LangAvail.h"
#include "SettingsFlyout.h"
#include "../resources/resource.h"

// ============================================================
// Debug log — writes to ks_debug.log next to the exe
// ============================================================
// Disabled by default.  Toggle from the tray context menu.
// Entries are timestamped.  When a file exceeds its size cap the
// oldest half is discarded (roll).
//
// Two files, same folder, same on/off switch:
//   ks_debug.log   everything (focus changes, guard stats, ...): rolls fast
//   ks_events.log  decisions only (detection, correction, undo, rejection,
//                  manual switch, calibration, startup flags): small, so it
//                  keeps weeks of history for reviewing false switches.
// ============================================================
static std::wstring g_debugLogPath;
static std::wstring g_eventsLogPath;
static std::ofstream g_debugLog;
static std::ofstream g_eventsLog;
// Dbg() is also called from the updater's background threads.
static std::recursive_mutex g_dbgMutex;
static bool          g_debugLogEnabled = false;
static constexpr size_t MAX_LOG_BYTES    = 512 * 1024;       // 512 KB
static constexpr size_t MAX_EVENTS_BYTES = 2 * 1024 * 1024;  // 2 MB

// Lines whose tag starts with one of these also go to ks_events.log.
static bool IsEventLine(const char* msg) {
    static const char* const kTags[] = {
        "===", "DETECTION:", "CORRECT:", "SENDING(", "UNDO:", "REJECT:",
        "PENDING-REJECTION:", "FEEDBACK:", "OVERRIDE:", "EXCEPTION-FALLBACK:",
        "MANUAL-SWITCH:", "EXCL:", "FN-CONTEXT:", "CALIB:", "SKIP:",
        "PRIVACY:",
    };
    for (const char* t : kTags)
        if (strncmp(msg, t, strlen(t)) == 0) return true;
    return false;
}

static std::wstring SiblingPath(const std::wstring& path, const wchar_t* name) {
    size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos ? std::wstring() : path.substr(0, pos + 1)) + name;
}

static void DbgInit() {
    // Build the path once; the file is only opened when enabled.
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring dir(path);
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) dir = dir.substr(0, pos);
    g_debugLogPath = dir + L"\\ks_debug.log";
}

static void DbgOpen() {
    if (g_debugLog.is_open()) return;
    // Open in append mode so we keep prior entries from this session
    g_debugLog.open(g_debugLogPath.c_str(), std::ios::app);
    if (!g_debugLog.is_open()) {
        // Exe folder not writable (e.g. installed under Program Files):
        // fall back to %APPDATA%\KeyboardSwitcher\ks_debug.log
        wchar_t appData[MAX_PATH];
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appData))) {
            std::wstring dir = std::wstring(appData) + L"\\KeyboardSwitcher";
            CreateDirectoryW(dir.c_str(), nullptr);
            std::wstring p = dir + L"\\ks_debug.log";
            g_debugLog.open(p.c_str(), std::ios::app);
            if (g_debugLog.is_open())
                g_debugLogPath = p;   // so rolling uses the same file
        }
    }
    // The events log lives next to whichever debug log opened.
    if (g_debugLog.is_open() && !g_eventsLog.is_open()) {
        g_eventsLogPath = SiblingPath(g_debugLogPath, L"ks_events.log");
        g_eventsLog.open(g_eventsLogPath.c_str(), std::ios::app);
    }
}

static void DbgClose() {
    if (g_debugLog.is_open()) g_debugLog.close();
    if (g_eventsLog.is_open()) g_eventsLog.close();
}

// Roll one log file: keep the newest half, discard the oldest.
static void RollFileIfNeeded(std::ofstream& f, const std::wstring& path, size_t maxBytes) {
    if (!f.is_open()) return;
    f.flush();

    // Check current file size
    std::ifstream in(path.c_str(), std::ios::ate | std::ios::binary);
    if (!in) return;
    auto fileSize = static_cast<size_t>(in.tellg());
    if (fileSize <= maxBytes) return;

    // Read entire file, keep the newest half starting at a newline
    in.seekg(0);
    std::string content(fileSize, '\0');
    in.read(&content[0], fileSize);
    in.close();

    size_t cutPos = fileSize / 2;
    // Advance to the next newline so we don't cut mid-line
    size_t nl = content.find('\n', cutPos);
    if (nl != std::string::npos) cutPos = nl + 1;

    std::string kept = content.substr(cutPos);

    // Re-open in truncate mode and write the kept portion
    f.close();
    {
        std::ofstream out(path.c_str(), std::ios::trunc);
        out << "[LOG ROLLED — older entries discarded]\n";
        out << kept;
    }
    f.open(path.c_str(), std::ios::app);
}

static void DbgSetEnabled(bool enabled) {
    std::lock_guard<std::recursive_mutex> lk(g_dbgMutex);
    g_debugLogEnabled = enabled;
    if (enabled) {
        DbgOpen();
    } else {
        DbgClose();
    }
}

// Get current local time as "YYYY-MM-DD HH:MM:SS"
static std::string DbgTimestamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[32];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
             st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    return buf;
}

// Text + case-exclusion flag of the latest detection pass (FN-CONTEXT log).
static std::wstring g_lastDetectText;
static bool         g_lastCaseExcluded = false;

static std::string ws2s(const std::wstring& w) {
    // Typed text for the logs, UTF-8.
    // Privacy: unless the user opted out of redaction, never write the
    // typed text itself — only its length.  Text containing a digit is
    // never written even when redaction is off: digits are where card
    // numbers, IDs, phone numbers and PINs live, and no language decision
    // needs them.
    if (Security::RedactDebugLog.load()) {
        return "<len=" + std::to_string(w.size()) + ">";
    }
    for (wchar_t c : w) {
        if (c >= L'0' && c <= L'9')
            return "<len=" + std::to_string(w.size()) + " digits-hidden>";
    }
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                            &s[0], n, nullptr, nullptr);
    return "\"" + s + "\"";
}

static void Dbg(const char* fmt, ...) {
    std::lock_guard<std::recursive_mutex> lk(g_dbgMutex);
    if (!g_debugLogEnabled || !g_debugLog.is_open()) return;
    va_list ap;
    va_start(ap, fmt);
    char buf[1024];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::string ts = DbgTimestamp();
    g_debugLog << "[" << ts << "] " << buf << std::endl;
    RollFileIfNeeded(g_debugLog, g_debugLogPath, MAX_LOG_BYTES);
    if (g_eventsLog.is_open() && IsEventLine(buf)) {
        g_eventsLog << "[" << ts << "] " << buf << std::endl;
        RollFileIfNeeded(g_eventsLog, g_eventsLogPath, MAX_EVENTS_BYTES);
    }
}

// Startup / enable line: which privacy switches are actually in effect.
// (2026-12-17: settings.json said redact_debug_log=false yet the log was
// redacted; this line makes the live value visible instead of guessed.)
static void DbgPrivacyFlags() {
    Dbg("PRIVACY: redact_debug_log=%d collect_feedback=%d protect_secure_fields=%d",
        (int)Security::RedactDebugLog.load(), (int)Security::CollectFeedback.load(),
        (int)Security::ProtectSecureFields.load());
}

// ============================================================
// Update checker — queries GitHub for the latest release,
//                  downloads the installer, and runs it.
// ============================================================
#define WM_UPDATE_CHECK_RESULT  (WM_APP + 2)
#define WM_UPDATE_DOWNLOAD_DONE (WM_APP + 3)
#define WM_SECURE_CHECK_DONE    (WM_APP + 6)
#define WM_ASK_AUTOSTART        (WM_APP + 7)

// Result of the version check (set by bg thread, read by UI thread)
struct UpdateInfo {
    std::string version;      // latest version string (e.g. "1.3.0")
    std::string downloadUrl;  // browser_download_url for the .exe asset
    std::string sha256;       // lowercase hex from the asset's "digest" field
};
static UpdateInfo  g_updateInfo;
static bool        g_updateCheckManual = false;
static std::wstring g_downloadedInstallerPath;  // path to the downloaded file
static HANDLE       g_installerLock = nullptr;     // share-read handle held until launch

// Compare semver strings "X.Y.Z". Returns >0 if a > b, 0 if equal, <0 if a < b.
static int CompareVersions(const std::string& a, const std::string& b) {
    int a1 = 0, a2 = 0, a3 = 0, b1 = 0, b2 = 0, b3 = 0;
    sscanf(a.c_str(), "%d.%d.%d", &a1, &a2, &a3);
    sscanf(b.c_str(), "%d.%d.%d", &b1, &b2, &b3);
    if (a1 != b1) return a1 - b1;
    if (a2 != b2) return a2 - b2;
    return a3 - b3;
}

// ── Generic WinHTTP helpers ─────────────────────────────────

// Perform a WinHTTP GET and collect the full response body.
// |host|, |path| are the URL components; |secure| → HTTPS.
// Returns true on success (HTTP 200), body in |outBody|.
static bool WinHttpGet(const std::wstring& host,
                       const std::wstring& path,
                       bool secure,
                       std::string& outBody)
{
    HINTERNET hSession = WinHttpOpen(
        L"KeyboardSwitcher-UpdateCheck/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    HINTERNET hConnect = WinHttpConnect(
        hSession, host.c_str(),
        secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return false; }

    DWORD flags = secure ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect, L"GET", path.c_str(),
        nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    // Allow automatic redirects (WinHTTP follows them by default)
    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY,
                     &redirectPolicy, sizeof(redirectPolicy));

    BOOL ok = WinHttpSendRequest(hRequest,
        WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (!ok) {
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    ok = WinHttpReceiveResponse(hRequest, nullptr);
    if (!ok) {
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    // Check HTTP status
    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(hRequest,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize,
        WINHTTP_NO_HEADER_INDEX);
    if (statusCode != 200) {
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    // Read body
    outBody.clear();
    DWORD bytesAvailable = 0;
    do {
        bytesAvailable = 0;
        WinHttpQueryDataAvailable(hRequest, &bytesAvailable);
        if (bytesAvailable > 0) {
            std::vector<char> buf(bytesAvailable);
            DWORD bytesRead = 0;
            WinHttpReadData(hRequest, buf.data(), bytesAvailable, &bytesRead);
            outBody.append(buf.data(), bytesRead);
        }
    } while (bytesAvailable > 0);

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return true;
}

// ── Fetch latest release info from GitHub API ───────────────

// Queries api.github.com and fills |info| with version + download URL.
// Returns true on success.
static bool FetchLatestReleaseInfo(UpdateInfo& info) {
    std::string body;
    if (!WinHttpGet(L"api.github.com",
                    L"/repos/kertser/KeyboardSwitcher/releases/latest",
                    true, body))
        return false;

    try {
        auto j = nlohmann::json::parse(body);

        // Extract version from tag_name (strip leading 'v')
        std::string tag = j.value("tag_name", "");
        if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V'))
            tag = tag.substr(1);
        if (tag.empty() || tag.size() > 32) return false;
        // The tag becomes part of a file name: allow version characters only.
        for (char c : tag)
            if (!isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-') return false;
        info.version = tag;

        // Find the NSIS installer asset (*.exe)
        info.downloadUrl.clear();
        if (j.contains("assets") && j["assets"].is_array()) {
            for (auto& asset : j["assets"]) {
                std::string name = asset.value("name", "");
                if (name.size() > 4 &&
                    name.substr(name.size() - 4) == ".exe") {
                    info.downloadUrl = asset.value(
                        "browser_download_url", "");
                    // Only this project's release assets (the host
                    // allowlist alone would accept any GitHub repo).
                    static const char kPrefix[] =
                        "https://github.com/kertser/KeyboardSwitcher/releases/download/";
                    if (info.downloadUrl.rfind(kPrefix, 0) != 0)
                        info.downloadUrl.clear();
                    // GitHub publishes "digest": "sha256:<hex>" per asset.
                    std::string digest = asset.value("digest", "");
                    if (digest.rfind("sha256:", 0) == 0) {
                        info.sha256 = digest.substr(7);
                        std::transform(info.sha256.begin(), info.sha256.end(),
                                       info.sha256.begin(), ::tolower);
                    }
                    break;
                }
            }
        }
        // Fallback: construct URL from the tag
        if (info.downloadUrl.empty()) {
            info.downloadUrl =
                "https://github.com/kertser/KeyboardSwitcher/releases/download/v"
                + info.version + "/KeyboardSwitcher-" + info.version
                + "-win64.exe";
        }
        return true;
    } catch (...) {
        return false;
    }
}

// ── Download a file from a URL to a local path ──────────────

// Crack a full URL into host + path components.
static bool CrackUrl(const std::string& url,
                     std::wstring& host, std::wstring& path, bool& secure)
{
    std::wstring wUrl(url.begin(), url.end());
    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof(uc);

    wchar_t hostBuf[256] = {};
    wchar_t pathBuf[2048] = {};
    uc.lpszHostName    = hostBuf;
    uc.dwHostNameLength = _countof(hostBuf);
    uc.lpszUrlPath     = pathBuf;
    uc.dwUrlPathLength = _countof(pathBuf);

    if (!WinHttpCrackUrl(wUrl.c_str(), 0, 0, &uc))
        return false;

    host = hostBuf;
    path = pathBuf;
    secure = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    return true;
}

// Download |url| to |destPath|.  Follows redirects.
// Returns true on success.
static bool DownloadFileTo(const std::string& url,
                           const std::wstring& destPath)
{
    std::wstring host, path;
    bool secure = true;
    if (!CrackUrl(url, host, path, secure))
        return false;
    // Hardening: HTTPS only, and only to known GitHub hosts.
    if (!secure || !Security::IsAllowedUpdateHost(host)) {
        Dbg("UPDATE: refused download URL (host not allowed or not HTTPS)");
        return false;
    }

    HINTERNET hSession = WinHttpOpen(
        L"KeyboardSwitcher-UpdateCheck/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    HINTERNET hConnect = WinHttpConnect(
        hSession, host.c_str(),
        secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return false; }

    DWORD flags = secure ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect, L"GET", path.c_str(),
        nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY,
                     &redirectPolicy, sizeof(redirectPolicy));

    BOOL ok = WinHttpSendRequest(hRequest,
        WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (!ok) {
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    ok = WinHttpReceiveResponse(hRequest, nullptr);
    if (!ok) {
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    // Hardening: require HTTP 200 and verify the post-redirect host is
    // still a GitHub download host (blocks redirects to arbitrary sites).
    {
        DWORD statusCode = 0, statusSize = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize,
            WINHTTP_NO_HEADER_INDEX);

        bool finalOk = false;
        DWORD urlLen = 0;
        WinHttpQueryOption(hRequest, WINHTTP_OPTION_URL, nullptr, &urlLen);
        if (urlLen > 0) {
            std::vector<wchar_t> urlBuf(urlLen / sizeof(wchar_t) + 1, 0);
            if (WinHttpQueryOption(hRequest, WINHTTP_OPTION_URL,
                                   urlBuf.data(), &urlLen)) {
                // Host-only crack (signed asset URLs can have very long
                // paths/queries, so don't copy them into fixed buffers).
                URL_COMPONENTS fu = {};
                fu.dwStructSize     = sizeof(fu);
                fu.dwHostNameLength = (DWORD)-1;
                if (WinHttpCrackUrl(urlBuf.data(), 0, 0, &fu) &&
                    fu.lpszHostName && fu.nScheme == INTERNET_SCHEME_HTTPS) {
                    std::wstring fHost(fu.lpszHostName, fu.dwHostNameLength);
                    finalOk = Security::IsAllowedUpdateHost(fHost);
                }
            }
        }
        if (statusCode != 200 || !finalOk) {
            Dbg("UPDATE: refused download (status=%lu finalHostOk=%d)",
                statusCode, finalOk ? 1 : 0);
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return false;
        }
    }

    // Open local file
    HANDLE hFile = CreateFileW(destPath.c_str(), GENERIC_WRITE, 0,
                               nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    // Stream response to disk
    bool success = true;
    DWORD bytesAvailable = 0;
    do {
        bytesAvailable = 0;
        WinHttpQueryDataAvailable(hRequest, &bytesAvailable);
        if (bytesAvailable > 0) {
            std::vector<char> buf(bytesAvailable);
            DWORD bytesRead = 0;
            if (WinHttpReadData(hRequest, buf.data(),
                                bytesAvailable, &bytesRead)) {
                DWORD written = 0;
                if (!WriteFile(hFile, buf.data(), bytesRead,
                               &written, nullptr) ||
                    written != bytesRead) {
                    success = false;
                    break;
                }
            } else {
                success = false;
                break;
            }
        }
    } while (bytesAvailable > 0);

    CloseHandle(hFile);
    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    if (!success) DeleteFileW(destPath.c_str());
    return success;
}

// Forward declarations (used by update checker, defined here early)
static HWND g_hwndHidden = nullptr;
static TrayIcon g_trayIcon;



// Run the update check in a background thread.
// |manual| = true when the user clicked "Check for Updates".
// |delaySec| = seconds to wait before checking (used for startup delay).
static void CheckForUpdatesAsync(bool manual, int delaySec = 0) {
    g_updateCheckManual = manual;
    std::thread([delaySec]() {
        if (delaySec > 0) Sleep(delaySec * 1000);
        UpdateInfo info;
        if (FetchLatestReleaseInfo(info))
            g_updateInfo = info;
        else
            g_updateInfo = {};  // clear on failure
        if (g_hwndHidden)
            PostMessage(g_hwndHidden, WM_UPDATE_CHECK_RESULT, 0, 0);
    }).detach();
}

// Start downloading the installer in a background thread.
static void DownloadUpdateAsync() {
    std::thread([]() {
        // Destination: a fresh, randomly named directory under %TEMP%
        // (not a predictable path other processes could pre-create or
        // plant DLLs next to).
        wchar_t tempDir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempDir);
        GUID g;
        wchar_t gs[64] = {};
        if (FAILED(CoCreateGuid(&g)) || !StringFromGUID2(g, gs, 64)) {
            g_downloadedInstallerPath.clear();
            if (g_hwndHidden) PostMessage(g_hwndHidden, WM_UPDATE_DOWNLOAD_DONE, 0, 0);
            return;
        }
        std::wstring dir = std::wstring(tempDir) + L"KeyboardSwitcher-update-" + gs;
        CreateDirectoryW(dir.c_str(), nullptr);
        std::wstring dest = dir + L"\\KeyboardSwitcher-";
        dest += std::wstring(g_updateInfo.version.begin(),
                             g_updateInfo.version.end());
        dest += L"-win64.exe";

        bool ok = DownloadFileTo(g_updateInfo.downloadUrl, dest);

        // Hardening: verify SHA-256 against the digest GitHub publishes
        // for the release asset.  A missing digest is treated as a
        // failure unless the user explicitly disabled verification in
        // settings.json ("require_verified_updates": false).
        // Lock the file against modification before hashing it, and keep
        // the lock until the installer has been launched (no swap between
        // verification and execution).
        if (ok) {
            g_installerLock = CreateFileW(dest.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (g_installerLock == INVALID_HANDLE_VALUE) { g_installerLock = nullptr; ok = false; }
        }
        if (ok) {
            const std::string& expected = g_updateInfo.sha256;
            if (!expected.empty()) {
                std::string actual = Security::Sha256File(dest);
                if (actual != expected) {
                    Dbg("UPDATE: SHA-256 mismatch — installer discarded");
                    ok = false;
                }
            } else if (Security::RequireVerifiedUpdates.load()) {
                Dbg("UPDATE: no SHA-256 digest published — installer discarded");
                ok = false;
            }
        }
        if (!ok) {
            if (g_installerLock) { CloseHandle(g_installerLock); g_installerLock = nullptr; }
            DeleteFileW(dest.c_str());
        }
        g_downloadedInstallerPath = ok ? dest : L"";
        if (g_hwndHidden)
            PostMessage(g_hwndHidden, WM_UPDATE_DOWNLOAD_DONE, 0, 0);
    }).detach();
}

// Show the update-check result dialog on the UI thread.
static void HandleUpdateCheckResult() {
    // Narrow wchar_t version to std::string (ASCII digits + dots only)
    std::string current;
    for (const wchar_t* p = Config::VERSION; *p; ++p)
        current += static_cast<char>(*p);
    const std::string& latest = g_updateInfo.version;

    if (latest.empty()) {
        // Network failure — only report if the user asked explicitly
        if (g_updateCheckManual) {
            MessageBoxW(nullptr,
                L"Could not check for updates.\n"
                L"Please verify your internet connection.",
                L"Keyboard Switcher \x2014 Update Check",
                MB_OK | MB_ICONWARNING);
        }
        return;
    }

    if (CompareVersions(latest, current) > 0) {
        // Newer version available
        std::wstring msg =
            L"A new version is available!\n\n"
            L"Current version: v" + std::wstring(Config::VERSION) + L"\n"
            L"Latest version:  v" + std::wstring(latest.begin(), latest.end()) + L"\n\n"
            L"Download and install now?";
        int res = MessageBoxW(nullptr, msg.c_str(),
            L"Keyboard Switcher \x2014 Update Available",
            MB_YESNO | MB_ICONINFORMATION);
        if (res == IDYES) {
            // Start downloading — the result arrives via
            // WM_UPDATE_DOWNLOAD_DONE on the UI thread.
            DownloadUpdateAsync();
        }
    } else {
        // Up to date — only show if the user asked explicitly
        if (g_updateCheckManual) {
            MessageBoxW(nullptr,
                (L"You are running the latest version (v" +
                 std::wstring(Config::VERSION) + L").").c_str(),
                L"Keyboard Switcher \x2014 Update Check",
                MB_OK | MB_ICONINFORMATION);
        }
    }
}

// Handle the completed download: launch the installer and exit.
static void HandleUpdateDownloadDone() {
    if (g_downloadedInstallerPath.empty()) {
        MessageBoxW(nullptr,
            L"Download failed or the installer could not be verified\n"
            L"(SHA-256 / host check).\n"
            L"Please download the update manually from:\n"
            L"https://github.com/kertser/KeyboardSwitcher/releases/latest",
            L"Keyboard Switcher \x2014 Update",
            MB_OK | MB_ICONERROR);
        return;
    }

    // Launch the installer — the NSIS installer handles closing
    // the running instance and replacing the exe.
    HINSTANCE hInst = ShellExecuteW(
        nullptr, L"open",
        g_downloadedInstallerPath.c_str(),
        nullptr, nullptr, SW_SHOWNORMAL);
    if (g_installerLock) { CloseHandle(g_installerLock); g_installerLock = nullptr; }

    if ((INT_PTR)hInst > 32) {
        // Installer launched successfully — exit so it can replace us
        g_trayIcon.Remove();
        PostQuitMessage(0);
    } else {
        MessageBoxW(nullptr,
            L"Failed to launch the installer.\n"
            L"The downloaded file is in your temp folder.",
            L"Keyboard Switcher \x2014 Update",
            MB_OK | MB_ICONERROR);
    }
}

// ============================================================
// Globals
// ============================================================
static HHOOK g_keyboardHook = nullptr;
static HHOOK g_mouseHook = nullptr;
// g_hwndHidden is forward-declared above the update checker

static InputCache          g_cache;
static DetectionHistory    g_history;
static WindowTracker*      g_windows = nullptr;
static LanguageDetector*   g_detector = nullptr;
// g_trayIcon is forward-declared above the update checker
static std::atomic<bool>   g_isSendingInput{false}; // re-entrancy guard

// Focus tracking — updated by HandleFocusChange(), read by hooks.
// All accesses are on the main (message-loop) thread — no mutex needed.
static HWND          g_lastForegroundHwnd = nullptr;
static size_t        g_lastContextHash    = 0;
static HWINEVENTHOOK g_winEventHook       = nullptr;
static HWINEVENTHOOK g_focusEventHook     = nullptr;

// Post-correction grace period: suppress false manual-switch detection
// when the target window (e.g. a file dialog) reverts our layout change.
static DWORD         g_lastCorrectionTick = 0;       // GetTickCount() at correction time
static std::string   g_lastCorrectionLang;            // language we switched TO
static constexpr DWORD CORRECTION_GRACE_MS = 1000;    // 1 second grace period

// Release time of the last modifier key (Shift/Alt/Ctrl/Win), reset by any
// non-modifier keydown.  A manual layout switch (Alt+Shift, Win+Space, ...)
// is only noticed on the NEXT keydown, possibly seconds later; a modifier
// release with no ordinary key after it is the switch chord itself, so it
// tells when the switch really happened.  Because ordinary keys reset it,
// an unrelated earlier Shift (capital letter) or Ctrl (Ctrl+V) can never
// back-date a later switch made with the mouse.
static DWORD         g_lastModifierUpTick = 0;
static bool          g_lastKeyWasBackspace = false;  // last ordinary keydown

static bool IsModifierVk(DWORD vk) {
    switch (vk) {
        case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:
        case VK_MENU:  case VK_LMENU:  case VK_RMENU:
        case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
        case VK_LWIN:  case VK_RWIN:
            return true;
        default:
            return false;
    }
}

// When the pending correction's layout switch-back actually happened:
// the switch chord's release if it came after the correction, else `now`.
static DWORD ManualSwitchTick(DWORD chordUpTick, DWORD now) {
    if (g_lastCorrectionTick != 0 && chordUpTick != 0 &&
        (chordUpTick - g_lastCorrectionTick) <= (now - g_lastCorrectionTick))
        return chordUpTick;
    return now;
}

// Rejection strikes for implicit (weak) rejections, keyed by
// (corrected language, corrected text).  One weak rejection only nudges
// calibration; the second for the same text makes it a permanent
// exception.  In memory only: strikes reset on restart.
static std::map<std::pair<std::string, std::wstring>, int> g_rejectionStrikes;
static constexpr int REJECTION_STRIKES_FOR_EXCEPTION = 2;

// ============================================================
// Last correction state for Esc-to-undo
// ============================================================
struct LastCorrectionInfo {
    std::wstring originalText;      // mistyped chars (what was on screen)
    std::wstring correctedText;     // what was pasted as replacement
    std::string  originalLang;      // keyboard layout before correction
    std::string  correctedLang;     // keyboard layout after correction
    float        confidence = 0.0f; // model softmax score at detection time
    int          numChars   = 0;    // cache size when detection fired
    HWND         hwnd = nullptr;    // window where correction happened
    size_t       ctxHash = 0;       // context hash
    std::vector<wchar_t> postChars; // chars typed after correction (for buffered undo)
    bool         valid = false;     // is undo available?
};
static LastCorrectionInfo g_lastCorrection;
static constexpr size_t MAX_UNDO_POST_CHARS = 100;

// Pending rejection state for Pattern B feedback
// (backspace past corrected text → manual language switch = rejected correction)
static Feedback::PendingRejection g_pendingRejection;


// ============================================================
// Helper: get the executable directory
// ============================================================
static std::wstring GetExeDirectory() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring dir(path);
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) dir = dir.substr(0, pos);
    return dir;
}

// ============================================================
// Helper: get current keyboard layout language string
// ============================================================
static std::string GetCurrentKeyboardLayout() {
    HWND hwnd = GetForegroundWindow();
    DWORD threadId = GetWindowThreadProcessId(hwnd, nullptr);
    HKL hkl = ::GetKeyboardLayout(threadId);
    LANGID langId = LOWORD((DWORD_PTR)hkl);
    return Config::GetLanguageFromId(langId);
}

// ============================================================
// Helper: human-readable language name for tooltip display
// ============================================================
static std::wstring GetLanguageDisplayName(const std::string& lang) {
    if (lang == "en") return L"English";
    if (lang == "ru") return L"\x0420\x0443\x0441\x0441\x043A\x0438\x0439";  // Русский
    if (lang == "he") return L"\x05E2\x05D1\x05E8\x05D9\x05EA";              // עברית
    return L"Unknown";
}

// ============================================================
// Helper: update tray tooltip to reflect current layout
// ============================================================
static void UpdateTrayTooltip() {
    std::string lang = GetCurrentKeyboardLayout();
    g_trayIcon.UpdateTooltip(L"Keyboard Switcher \x2014 " + GetLanguageDisplayName(lang));
}

// ============================================================
// LED overlay icons for detection state indication
// ============================================================
// Red   = language undetected (SEARCH active)
// Green = language detected / manually confirmed
// ============================================================
static HICON g_baseIcon  = nullptr;
static HICON g_iconRed   = nullptr;   // SEARCH = true  (undetected)
static HICON g_iconGreen = nullptr;   // SEARCH = false (detected)

// Create an icon with a glowing LED circle in the bottom-right corner.
// Uses direct 32-bit ARGB pixel manipulation so the alpha channel is
// set correctly (GDI drawing functions like Ellipse leave alpha at 0).
static HICON CreateLedIcon(HICON baseIcon, COLORREF ledColor) {
    // Get the base icon's actual dimensions
    ICONINFO baseInfo = {};
    if (!GetIconInfo(baseIcon, &baseInfo))
        return nullptr;

    BITMAP bm = {};
    if (!baseInfo.hbmColor ||
        !GetObject(baseInfo.hbmColor, sizeof(bm), &bm)) {
        if (baseInfo.hbmColor) DeleteObject(baseInfo.hbmColor);
        if (baseInfo.hbmMask)  DeleteObject(baseInfo.hbmMask);
        return nullptr;
    }

    int cx = bm.bmWidth;
    int cy = bm.bmHeight;

    HDC hdcScreen = GetDC(nullptr);
    HDC hdcMem    = CreateCompatibleDC(hdcScreen);

    // BITMAPINFO for 32-bit bottom-up pixel access
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = cx;
    bmi.bmiHeader.biHeight      = cy;   // positive = bottom-up
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    // Read the color bitmap as 32-bit BGRA pixels
    std::vector<BYTE> px(cx * cy * 4, 0);
    GetDIBits(hdcMem, baseInfo.hbmColor, 0, cy,
              px.data(), &bmi, DIB_RGB_COLORS);

    // If the icon has no per-pixel alpha, derive it from the mask
    bool hasAlpha = false;
    for (int i = 0; i < cx * cy; i++) {
        if (px[i * 4 + 3] != 0) { hasAlpha = true; break; }
    }
    if (!hasAlpha) {
        std::vector<BYTE> mask(cx * cy * 4, 0);
        GetDIBits(hdcMem, baseInfo.hbmMask, 0, cy,
                  mask.data(), &bmi, DIB_RGB_COLORS);
        for (int i = 0; i < cx * cy; i++) {
            // Mask: black (0) = opaque, white (255) = transparent
            px[i * 4 + 3] = (mask[i * 4] < 128) ? 255 : 0;
        }
    }

    // LED circle — bottom-right corner.
    // Bottom-up bitmap: row 0 = bottom of image.
    // Sized at ~45% of the icon for high visibility.
    int   ledDiam = std::max(cx * 9 / 20, 7);
    float cxLed   = cx - ledDiam / 2.0f;
    float cyLed   = ledDiam / 2.0f;     // near row 0 = bottom
    float r       = ledDiam / 2.0f;
    float r2      = r * r;

    BYTE rr = GetRValue(ledColor);
    BYTE gg = GetGValue(ledColor);
    BYTE bb = GetBValue(ledColor);

    // Brighter version for the centre highlight
    BYTE hrr = static_cast<BYTE>(std::min(255, rr + (255 - rr) * 2 / 3));
    BYTE hgg = static_cast<BYTE>(std::min(255, gg + (255 - gg) * 2 / 3));
    BYTE hbb = static_cast<BYTE>(std::min(255, bb + (255 - bb) * 2 / 3));

    for (int y = 0; y < cy; y++) {
        for (int x = 0; x < cx; x++) {
            float dx = x + 0.5f - cxLed;
            float dy = y + 0.5f - cyLed;
            float d2 = dx * dx + dy * dy;
            if (d2 <= r2) {
                int idx = (y * cx + x) * 4;
                float dist = sqrtf(d2);
                float t = dist / r;           // 0 at centre, 1 at edge

                if (t > 0.85f) {
                    // Outer ring: darker border for definition
                    float edgeT = (t - 0.85f) / 0.15f;   // 0→1 within ring
                    BYTE darkR = static_cast<BYTE>(rr * (1.0f - edgeT * 0.7f));
                    BYTE darkG = static_cast<BYTE>(gg * (1.0f - edgeT * 0.7f));
                    BYTE darkB = static_cast<BYTE>(bb * (1.0f - edgeT * 0.7f));
                    px[idx + 0] = darkB;
                    px[idx + 1] = darkG;
                    px[idx + 2] = darkR;
                } else {
                    // Inner glow: bright centre fading to base colour
                    float glowT = t / 0.85f;  // 0 at centre, 1 at border start
                    float glow  = (1.0f - glowT * glowT);  // quadratic falloff
                    px[idx + 0] = static_cast<BYTE>(bb + (hbb - bb) * glow);
                    px[idx + 1] = static_cast<BYTE>(gg + (hgg - gg) * glow);
                    px[idx + 2] = static_cast<BYTE>(rr + (hrr - rr) * glow);
                }
                px[idx + 3] = 255;      // fully opaque
            }
        }
    }

    // Create a new DIB section with the modified pixels
    void* newBits = nullptr;
    HBITMAP hNewColor = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS,
                                         &newBits, nullptr, 0);
    if (hNewColor && newBits)
        memcpy(newBits, px.data(), cx * cy * 4);

    // All-black monochrome mask (alpha channel handles transparency)
    HBITMAP hNewMask = CreateBitmap(cx, cy, 1, 1, nullptr);
    {
        HDC hdcM     = CreateCompatibleDC(hdcScreen);
        HGDIOBJ old  = SelectObject(hdcM, hNewMask);
        PatBlt(hdcM, 0, 0, cx, cy, BLACKNESS);
        SelectObject(hdcM, old);
        DeleteDC(hdcM);
    }

    ICONINFO newII  = {};
    newII.fIcon     = TRUE;
    newII.hbmColor  = hNewColor;
    newII.hbmMask   = hNewMask;
    HICON hResult   = CreateIconIndirect(&newII);

    // Cleanup
    DeleteObject(hNewColor);
    DeleteObject(hNewMask);
    DeleteObject(baseInfo.hbmColor);
    DeleteObject(baseInfo.hbmMask);
    DeleteDC(hdcMem);
    ReleaseDC(nullptr, hdcScreen);

    return hResult;
}

// Update the tray icon to reflect the current detection state.
static void UpdateTrayIconState() {
    HICON icon = Config::SEARCH.load() ? g_iconRed : g_iconGreen;
    if (icon) g_trayIcon.UpdateIcon(icon);
}

// ============================================================
// Helper: compute title hash for tab-aware window tracking
// ============================================================
// For other-process windows GetWindowTextW reads the cached
// internal copy without sending WM_GETTEXT — fast & safe from hooks.
//
// The title is *normalized* before hashing so that cosmetic
// changes (Notepad++ prepending "*" for unsaved, browsers
// showing "(3)" unread-count badges, etc.) do NOT create a
// separate tracking entry.
static size_t GetWindowTitleHash(HWND hwnd) {
    wchar_t buf[256] = {};
    GetWindowTextW(hwnd, buf, 256);
    std::wstring t(buf);

    // Strip leading modification indicators: *, •, ●  and spaces
    size_t start = 0;
    while (start < t.size() &&
           (t[start] == L'*' || t[start] == L'\u2022' /*•*/  ||
            t[start] == L'\u25CF' /*●*/ || t[start] == L' '))
        ++start;

    // Strip leading notification count: "(N) "
    if (start < t.size() && t[start] == L'(') {
        size_t close = t.find(L')', start);
        if (close != std::wstring::npos && close - start <= 5) {
            bool allDigits = true;
            for (size_t i = start + 1; i < close; ++i) {
                if (!iswdigit(t[i])) { allDigits = false; break; }
            }
            if (allDigits) {
                start = close + 1;
                while (start < t.size() && t[start] == L' ') ++start;
            }
        }
    }

    return std::hash<std::wstring>{}(t.substr(start));
}

// ============================================================
// File-dialog context detection (Iteration 3 — C)
// ============================================================
// Heuristically decides whether the currently active window is a
// Windows common file dialog (Open / Save As / Browse…).
//
// Strategy:
//   • Top-level class #32770 (generic dialog) is necessary.
//   • Presence of DirectUIHWND child → Vista+ common file dialog (Definite).
//   • Presence of ComboBoxEx32 without DirectUIHWND → older/custom file
//     dialogs such as MFC SaveAs or Office Browse (Probable).
//   • Plain #32770 with neither → Probable (conservative).
//
// Only used to implement the en→he/ru auto-switch block; the return value
// is never shown to the user.
// ============================================================
enum class FileDialogConfidence { None, Probable, Definite };

struct FileDialogChildInfo {
    bool hasDirectUI = false;
    bool hasComboEx  = false;
};

static BOOL CALLBACK FileDialogChildEnumCallback(HWND child, LPARAM lp) {
    auto* info = reinterpret_cast<FileDialogChildInfo*>(lp);
    wchar_t cls[64] = {};
    GetClassNameW(child, cls, 64);
    if (wcscmp(cls, L"DirectUIHWND") == 0) info->hasDirectUI = true;
    if (wcscmp(cls, L"ComboBoxEx32") == 0) info->hasComboEx  = true;
    return TRUE; // continue enumeration
}

static FileDialogConfidence IsFileDialogContext(HWND hwnd) {
    if (!hwnd) return FileDialogConfidence::None;

    wchar_t className[256] = {};
    GetClassNameW(hwnd, className, 256);

    if (wcscmp(className, L"#32770") == 0) {
        FileDialogChildInfo info;
        EnumChildWindows(hwnd, FileDialogChildEnumCallback,
                         reinterpret_cast<LPARAM>(&info));
        if (info.hasDirectUI) return FileDialogConfidence::Definite;
        if (info.hasComboEx)  return FileDialogConfidence::Probable;
        // Plain #32770 — treat conservatively as Probable to avoid
        // false negatives in older-style file dialogs.
        return FileDialogConfidence::Probable;
    }

    return FileDialogConfidence::None;
}

// ============================================================
// Helper: get the focused child control inside a top-level window
// ============================================================
// Uses GetGUIThreadInfo() which reads kernel state — no IPC,
// safe and fast to call from low-level hooks.
// Returns nullptr when the focus is on the top-level window itself
// or when the info cannot be obtained (modern single-HWND frameworks
// like WPF, Electron, UWP — graceful degradation).
static HWND GetFocusedChildHwnd(HWND topLevel) {
    if (!topLevel) return nullptr;
    DWORD threadId = GetWindowThreadProcessId(topLevel, nullptr);
    GUITHREADINFO gti = {};
    gti.cbSize = sizeof(gti);
    if (GetGUIThreadInfo(threadId, &gti) &&
        gti.hwndFocus && gti.hwndFocus != topLevel) {
        return gti.hwndFocus;
    }
    return nullptr;
}

// ============================================================
// Helper: compute a context hash for window/tab/field tracking
// ============================================================
// Uses the normalized window title to distinguish tabs/documents.
// The title is normalized (leading *, •, ●, and "(N)" stripped)
// so cosmetic changes don't create separate tracking entries.
//
// Note: we intentionally do NOT mix in the focused child HWND.
// Chrome (and other multi-process apps) change their focused
// child between WinEvent and mouse-click calls, making the hash
// unstable and causing saved languages to become unfindable.
static size_t GetWindowContextHash(HWND hwnd) {
    return GetWindowTitleHash(hwnd);
}


// ============================================================
// Helper: change the foreground window keyboard layout
// ============================================================
static void ChangeKeyboardLayout(const std::string& lang) {
    HWND hwnd = GetForegroundWindow();
    if (!hwnd) return;

    // Never request a layout that is not installed: Windows would either
    // ignore it or load a layout the user deliberately does not have.
    HKL hkl = LangAvail::InstalledHKL(lang);
    if (!hkl) {
        Dbg("LAYOUT: no installed layout for %s, not switching", lang.c_str());
        return;
    }

    // Use SendMessage (synchronous) so the layout is guaranteed to
    // have changed by the time this function returns.
    SendMessage(hwnd, WM_INPUTLANGCHANGEREQUEST, 0, (LPARAM)hkl);

    // Some windows (e.g. common file dialogs) have a child edit
    // control on a separate thread that may not honour the top-level
    // WM_INPUTLANGCHANGEREQUEST.  Post the request to the focused
    // child as well to maximise coverage.
    HWND child = GetFocusedChildHwnd(hwnd);
    if (child && child != hwnd) {
        PostMessage(child, WM_INPUTLANGCHANGEREQUEST, 0, (LPARAM)hkl);
    }
}

// ============================================================
// Confirm a pending auto-correction as a true positive (TP).
// Called when the rejection window expires without any esc_undo
// or manual_override signal — the user accepted the correction.
// g_lastCorrectionTick is zeroed after confirmation so the same
// correction is never counted twice.
// ============================================================
// `now` is the reference time; the manual-switch path passes the moment the
// switch really happened (ManualSwitchTick) rather than the next keydown.
// `force` confirms before the window expires (the user visibly accepted it).
static void MaybeConfirmTP(DWORD now = GetTickCount(), bool force = false) {
    if (!g_lastCorrection.valid)   return;
    if (g_lastCorrectionTick == 0) return;   // already confirmed or rejected
    const DWORD elapsed = now - g_lastCorrectionTick;
    if (!force && elapsed < Feedback::SWITCH_AWAY_FAST_MS) return;
    Feedback::RecordOutcome(g_lastCorrection.originalLang,
                             g_lastCorrection.correctedLang,
                             Feedback::Outcome::TruePositive);
    g_lastCorrectionTick = 0;  // prevent double-counting
    Dbg("CALIB: tp_confirmed %s→%s conf=%.3f elapsed=%lums",
        g_lastCorrection.originalLang.c_str(),
        g_lastCorrection.correctedLang.c_str(),
        g_lastCorrection.confidence, (unsigned long)elapsed);
}

// The user moved on from the corrected text (click, paste, Enter, arrows...):
// confirm the correction if its window expired, then close the rejection
// window.  A layout switch after this is for new text, never a rejection
// (Signal 1 requires g_lastCorrection.valid).
static void InvalidateCorrection() {
    MaybeConfirmTP();
    g_lastCorrection.valid = false;
}

// Hebrew writes a foreign word after its prefix letters with a hyphen
// (maqaf): "ה-word", "ל-facebook", "וב-Google".  When such text is typed on
// the Hebrew layout, only the part after the hyphen is the foreign word; the
// prefix is real Hebrew and must be neither scored nor converted (it would
// become "v-word" / "k-facebook").  Returns the length of "<Hebrew>...<prefix>-"
// to skip, or 0 when the cache does not look like that: everything before
// the last hyphen must be Hebrew letters/spaces, the word right before it
// must be 1-3 prefix letters (ו ה ב כ ל מ ש), and something must follow it.
static size_t HebrewHyphenPrefixLen(const std::wstring& text) {
    const size_t dash = text.rfind(L'-');
    if (dash == std::wstring::npos || dash == 0 || dash + 1 >= text.size())
        return 0;
    for (size_t i = 0; i < dash; ++i) {
        const wchar_t c = text[i];
        if (c != L' ' && !(c >= 0x05D0 && c <= 0x05EA)) return 0;
    }
    size_t start = text.find_last_of(L' ', dash - 1);
    start = (start == std::wstring::npos) ? 0 : start + 1;
    const size_t len = dash - start;
    if (len < 1 || len > 3) return 0;
    static const std::wstring kPrefixLetters = L"\u05D5\u05D4\u05D1\u05DB\u05DC\u05DE\u05E9";
    for (size_t i = start; i < dash; ++i)
        if (kPrefixLetters.find(text[i]) == std::wstring::npos) return 0;
    return dash + 1;
}

// ============================================================
// Centralized focus-change handler
// ============================================================
// Called when the foreground window or its title (tab) changes,
// or when the user clicks (new typing session).  All callers
// are on the main (message-loop) thread — no locking needed for
// the g_last* globals.
//
// forceSearch: when true (mouse click), start fresh detection even
//              in a confirmed context — user may want to type in a
//              different language now.
static void HandleFocusChange(bool forceSearch = false) {
    LangAvail::Refresh();   // pick up layouts added/removed in Settings
    if (g_isSendingInput.load()) return;

    HWND hwnd = GetForegroundWindow();
    if (!hwnd) return;

    // Skip focus changes to our own windows (tray menu, flyout panel)
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) return;

    size_t ctxHash = GetWindowContextHash(hwnd);
    bool sameHwnd = (hwnd == g_lastForegroundHwnd);
    bool titleOnlyChanged = sameHwnd && (ctxHash != g_lastContextHash);

    // Title-only changes while typing (cache non-empty) are cosmetic
    // (e.g. Notepad updating title bar with content). Ignore them.
    // Title-only changes with empty cache may be real tab switches.
    bool allowTitleChange = (g_cache.Size() == 0);
    bool contextChanged = !sameHwnd || (titleOnlyChanged && allowTitleChange);

    Dbg("HandleFocusChange: hwnd=%p last=%p ctxHash=%zu lastCtx=%zu "
        "sameHwnd=%d titleOnly=%d allowTitle=%d changed=%d force=%d cache=%zu",
        hwnd, g_lastForegroundHwnd, ctxHash, g_lastContextHash,
        sameHwnd, titleOnlyChanged, allowTitleChange, contextChanged,
        forceSearch, g_cache.Size());

    if (contextChanged) {
        // Confirm a pending TP before wiping correction state.
        MaybeConfirmTP();

        // Invalidate undo — user moved to a different context
        g_lastCorrection.valid = false;
        g_pendingRejection.active = false;  // context change invalidates

        // Expire any post-correction grace period
        g_lastCorrectionTick = 0;
        g_lastCorrectionLang.clear();


        size_t prevCtxHash = g_lastContextHash;
        HWND prevHwnd = g_lastForegroundHwnd;

        g_lastForegroundHwnd = hwnd;
        g_lastContextHash    = ctxHash;

        std::string currentLayout = GetCurrentKeyboardLayout();
        std::string savedLang;

        if (g_windows && Config::SaveWindowState.load()) {
            savedLang = g_windows->GetLanguage(hwnd, ctxHash);

            // If not found under new hash but same HWND, try old hash
            // and migrate (handles Notepad title drift)
            if (savedLang.empty() && sameHwnd && prevHwnd == hwnd) {
                savedLang = g_windows->GetLanguage(hwnd, prevCtxHash);
                if (!savedLang.empty()) {
                    g_windows->SetLanguage(hwnd, ctxHash, savedLang);
                    Dbg("MIGRATE-LANG: %s from hash %zu to %zu",
                        savedLang.c_str(), prevCtxHash, ctxHash);
                }
            }

            if (!savedLang.empty()) {
                // Known, confirmed context — restore its language
                if (savedLang != currentLayout) {
                    ChangeKeyboardLayout(savedLang);
                    Dbg("RESTORE-LANG: %s for hwnd=%p ctxHash=%zu",
                        savedLang.c_str(), hwnd, ctxHash);
                }
                Config::LastSetting = savedLang;
            } else {
                // Unvisited context — do NOT record yet; let detection
                // or a manual layout switch confirm the language first.
                Config::LastSetting = currentLayout;
            }
        } else {
            Config::LastSetting = currentLayout;
        }

        g_cache.Clear();
        g_history.Clear();

        // Always enable detection on context change (new window or tab
        // switch).  This catches layout mistakes even when returning to
        // a previously confirmed tab.  If the user types in the correct
        // language, detection simply confirms silently (no visible
        // correction).  The forceSearch flag only governs the same-
        // context branch below (repeated clicks in the same spot).
        Config::SEARCH.store(true);
        Dbg("SEARCH set to 1 (contextChanged, savedLang=%s)",
            savedLang.c_str());

        UpdateTrayTooltip();
        UpdateTrayIconState();
    } else {
        // Same context, title may have changed but we're ignoring it.
        // On forced search (click), allow fresh detection.
        // Otherwise just clear cache for new typing position.

        std::string savedLang;
        if (g_windows && Config::SaveWindowState.load()) {
            savedLang = g_windows->GetLanguage(hwnd, g_lastContextHash);
        }

        if (forceSearch) {
            // User clicked — start fresh detection session
            g_cache.Clear();
            g_history.Clear();
            Config::SEARCH.store(true);
            InvalidateCorrection();   // moved on: closes rejection window
            UpdateTrayIconState();
            Dbg("FORCE-SEARCH: click in same context, SEARCH=1");
        } else {
            // Just position change (e.g. arrow keys), keep state
            // but clear cache for new typing segment
            if (g_cache.Size() == 0) {
                // Only clear history if no active typing
                g_history.Clear();
            }
        }
    }
}

// ============================================================
// WinEvent callback — fired by the OS on foreground changes
// ============================================================
// Installed with WINEVENT_OUTOFCONTEXT so the callback is
// delivered on the message-loop thread via the message pump.
static void CALLBACK WinEventProc(
    HWINEVENTHOOK /*hWinEventHook*/, DWORD event,
    HWND hwnd, LONG idObject, LONG idChild,
    DWORD /*dwEventThread*/, DWORD /*dwmsEventTime*/)
{
    if (event == EVENT_OBJECT_FOCUS) {
        // Track whether keyboard focus is on a password field.
        // Ignore focus events from windows outside the foreground app
        // (e.g. the shell's transient "ForegroundStaging" window during
        // a switch) — they would wrongly clear the flag.  Re-check soon.
        HWND root = hwnd ? GetAncestor(hwnd, GA_ROOT) : nullptr;
        if (!root || root != GetForegroundWindow()) {
            Security::RequestFocusCheck();
            return;
        }
        Security::OnFocusEvent(hwnd, idObject, idChild);
        return;
    }
    if (event == EVENT_SYSTEM_FOREGROUND) {
        // Focus events can arrive before / without the foreground event;
        // re-check what is actually focused once the switch settles.
        Security::RequestFocusCheck();
        if (!Config::EnableSwitcher.load()) return;
        HandleFocusChange();
    }
}


// ============================================================
// Helper: send N backspaces via SendInput
// ============================================================
static void SendBackspaces(size_t count) {
    for (size_t i = 0; i < count; ++i) {
        INPUT input = {};  // Zero-initialize every field
        input.type = INPUT_KEYBOARD;
        input.ki.wVk = VK_BACK;
        SendInput(1, &input, sizeof(INPUT));

        input.ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(1, &input, sizeof(INPUT));
    }
    // Let app process backspaces before we send new text
    Sleep(20);
}

// ============================================================
// Helper: send a string via KEYEVENTF_UNICODE
// ============================================================
// Uses SendInput with KEYEVENTF_UNICODE to inject characters
// directly, without touching the clipboard.  This avoids race
// conditions where the clipboard was restored before the target
// app processed a Ctrl+V paste (the old approach).
// Works in Chrome, Electron, WinUI, classic Win32, etc.
static void SendString(const std::vector<wchar_t>& chars) {
    if (chars.empty()) return;

    // Build key-down + key-up pairs for each character
    std::vector<INPUT> inputs;
    inputs.reserve(chars.size() * 2);

    for (wchar_t ch : chars) {
        INPUT down = {};
        down.type = INPUT_KEYBOARD;
        down.ki.wScan = ch;
        down.ki.dwFlags = KEYEVENTF_UNICODE;
        inputs.push_back(down);

        INPUT up = {};
        up.type = INPUT_KEYBOARD;
        up.ki.wScan = ch;
        up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        inputs.push_back(up);
    }

    SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));

    // Small delay to let the target app process the input events
    Sleep(10);
}

// ============================================================
// Helper: translate a virtual key to a wide character
// ============================================================
static wchar_t VkToWchar(DWORD vkCode) {
    // Build keyboard state from the actual hardware key states.
    // GetKeyboardState() does NOT work in a low-level hook because
    // the hook runs on our thread, not the foreground app's thread.
    // GetAsyncKeyState() queries the real physical key state.
    BYTE keyboardState[256] = {};
    bool shiftDown = false;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) {
        keyboardState[VK_SHIFT] = 0x80;
        shiftDown = true;
    }
    if (GetAsyncKeyState(VK_LSHIFT) & 0x8000)
        keyboardState[VK_LSHIFT] = 0x80;
    if (GetAsyncKeyState(VK_RSHIFT) & 0x8000)
        keyboardState[VK_RSHIFT] = 0x80;
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000)
        keyboardState[VK_CONTROL] = 0x80;
    if (GetAsyncKeyState(VK_MENU) & 0x8000)
        keyboardState[VK_MENU] = 0x80;
    // CapsLock toggle state is in the low bit
    if (GetKeyState(VK_CAPITAL) & 0x0001)
        keyboardState[VK_CAPITAL] = 0x01;

    wchar_t buffer[4] = {};
    HWND hwnd = GetForegroundWindow();
    DWORD threadId = GetWindowThreadProcessId(hwnd, nullptr);
    HKL hkl = ::GetKeyboardLayout(threadId);
    UINT scanCode = MapVirtualKeyEx(vkCode, MAPVK_VK_TO_VSC, hkl);
    int result = ToUnicodeEx(vkCode, scanCode, keyboardState, buffer, 4, 0, hkl);

    if (result > 0) {
        wchar_t ch = buffer[0];

        // On non-Latin layouts (Hebrew, Russian, etc.) pressing Shift can
        // produce a Latin letter (e.g. Shift+Z on Hebrew → 'Z' instead of 'ז').
        // Detect this and retry without Shift to get the correct character.
        if (shiftDown && ch >= L'A' && ch <= L'Z') {
            LANGID langId = LOWORD((DWORD_PTR)hkl);
            std::string lang = Config::GetLanguageFromId(langId);
            if (lang != "en") {
                // Retry without Shift
                BYTE noShiftState[256] = {};
                if (GetKeyState(VK_CAPITAL) & 0x0001)
                    noShiftState[VK_CAPITAL] = 0x01;
                wchar_t buffer2[4] = {};
                int result2 = ToUnicodeEx(vkCode, scanCode, noShiftState, buffer2, 4, 0, hkl);
                if (result2 > 0)
                    return buffer2[0];
            }
        }

        // Hebrew has no uppercase — Shift produces different punctuation
        // (e.g. Shift+' → '"' instead of ','), NOT uppercase letters.
        // These shifted punctuation chars are absent from the 35-char
        // Hebrew layout string, so they can't be mapped back during
        // layout conversion, causing leaked characters and wrong output.
        // Return the base (unshifted) character; the Shift intent is
        // captured separately in isUpperIntent for capitalization in
        // the target language.
        if (shiftDown) {
            LANGID langId = LOWORD((DWORD_PTR)hkl);
            std::string lang = Config::GetLanguageFromId(langId);
            if (lang == "he") {
                BYTE noShiftState[256] = {};
                if (GetKeyState(VK_CAPITAL) & 0x0001)
                    noShiftState[VK_CAPITAL] = 0x01;
                wchar_t buffer2[4] = {};
                int result2 = ToUnicodeEx(vkCode, scanCode, noShiftState, buffer2, 4, 0, hkl);
                if (result2 > 0)
                    return buffer2[0];
            }
        }

        return ch;
    }
    return 0;
}

// ============================================================
// Helper: detect "leaked" characters in a layout conversion
// ============================================================
// A leaked character is one that exists in the source layout but
// has no corresponding position in the target layout (because the
// target is shorter — e.g. Hebrew has 35 chars vs English/Russian's
// 70).  These characters pass through ConvertText unchanged,
// producing mixed-script variants that confuse the model.
//
// Only relevant when target.size() < source.size(); same-size or
// target-larger layouts always have full coverage.
static bool HasLeakedLayoutChars(const std::wstring& text,
                                  const std::wstring& fromLayout,
                                  const std::wstring& toLayout) {
    // Optimisation: leaks are impossible when target is as large as source
    if (toLayout.size() >= fromLayout.size()) return false;

    // Mirror ConvertTextBidirectional: lowercase when target is Hebrew
    std::wstring input = text;
    if (&toLayout == &Layouts::hebrew_layout || toLayout == Layouts::hebrew_layout) {
        for (auto& ch : input) ch = towlower(ch);
    }

    auto map = CreateConversionMap(fromLayout, toLayout);
    for (wchar_t ch : input) {
        // Character is in the source layout but has no mapping to target
        if (fromLayout.find(ch) != std::wstring::npos &&
            map.find(ch) == map.end()) {
            return true;
        }
    }
    return false;
}

// ============================================================
// Helper: derive a safe hook-timeout threshold (ms)
// ============================================================
// Returns the number of milliseconds the detection may run before we
// must assume Windows has already delivered the triggering key to the
// foreground app (LowLevelHooksTimeout).  The actual OS value lives in
//   HKCU\Control Panel\Desktop : LowLevelHooksTimeout  (default 300 ms
// when absent — but group policy / tweaks can set it much lower).  We
// read it once and subtract a safety margin so we compensate slightly
// early rather than slightly late: an extra backspace under BlockInput
// is invisible (nothing to delete past the word start), whereas a
// missing backspace leaves a stray leading char ("афсуищщл"→"afacebook").
static ULONGLONG GetHookTimeoutSafeMs() {
    static ULONGLONG cached = 0;
    if (cached != 0) return cached;

    DWORD osTimeout = 300; // OS default when the value is absent
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Desktop", 0,
                      KEY_QUERY_VALUE, &hKey) == ERROR_SUCCESS) {
        DWORD value = 0, size = sizeof(value), type = 0;
        if (RegQueryValueExW(hKey, L"LowLevelHooksTimeout", nullptr, &type,
                             reinterpret_cast<LPBYTE>(&value), &size) == ERROR_SUCCESS &&
            type == REG_DWORD && value > 0) {
            osTimeout = value;
        }
        RegCloseKey(hKey);
    }

    // Safety margin: compensate when we have used ~2/3 of the OS budget,
    // and never wait longer than 100 ms below the OS timeout.
    DWORD margin = osTimeout / 3;
    if (margin < 100) margin = 100;
    ULONGLONG safe = (osTimeout > margin) ? (osTimeout - margin) : 1;
    if (safe < 50) safe = 50; // floor so we don't compensate on every key
    cached = safe;
    return cached;
}

// ============================================================
// Low-level keyboard hook procedure
// ============================================================
static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    // ── Hook-entry timestamp (race fix) ──────────────────────────────
    // Captured at the very top so it reflects the FULL time the OS has
    // been waiting for this hook to return.  Windows starts its
    // LowLevelHooksTimeout clock when it INVOKES the hook, so the
    // timeout-compensation logic below must measure from here — not from
    // just before ONNX inference — otherwise the preprocessing time
    // (VkToWchar/ToUnicodeEx, variant building, etc.) is invisible and we
    // under-detect timeouts, leaving a stray leading char on screen
    // (e.g. "афсуищщл" → "afacebook").
    const ULONGLONG hookEntryMs = GetTickCount64();

    if (nCode != HC_ACTION)
        return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
    if (!Config::EnableSwitcher.load())
        return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);

    KBDLLHOOKSTRUCT* pKb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);

    // During retyping: let our own injected keystrokes through,
    // but EAT (block) real user keystrokes so they don't collide.
    if (g_isSendingInput.load()) {
        if (pKb->flags & LLKHF_INJECTED)
            return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam); // our SendInput – pass
        return 1; // real user keystroke during retyping – eat it
    }
    // Outside of retyping, ignore injected keystrokes (avoid re-processing)
    if (pKb->flags & LLKHF_INJECTED)
        return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);

    // Only process key-down events (but stamp modifier releases first, so a
    // manual layout switch is timed when it happens — see ManualSwitchTick).
    if (wParam != WM_KEYDOWN && wParam != WM_SYSKEYDOWN) {
        if (IsModifierVk(pKb->vkCode))
            g_lastModifierUpTick = GetTickCount();
        return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
    }

    DWORD vk = pKb->vkCode;

    // Snapshot the chord-release stamp for this keydown (the manual-switch
    // check below may need it), then let an ordinary key reset it: only a
    // modifier release with no ordinary key after it can be a switch chord.
    const DWORD chordUpTick = g_lastModifierUpTick;
    if (!IsModifierVk(vk)) g_lastModifierUpTick = 0;

    // Was the last ordinary key Backspace?  (Erasing right before a manual
    // switch = "typed on the wrong layout", i.e. a missed detection.)
    const bool prevKeyWasBackspace = g_lastKeyWasBackspace;
    if (!IsModifierVk(vk)) g_lastKeyWasBackspace = (vk == VK_BACK);

    // --- Privacy: password / protected fields ---
    // Never buffer, analyse, log or retype keystrokes while focus is
    // on a password field.  Drop any partial word and pass the key on.
    if (Security::IsSecureFieldActive()) {
        if (g_cache.Size() > 0) g_cache.Clear();
        g_history.Clear();
        g_lastCorrection.valid = false;
        return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
    }

    // --- Esc to undo the last correction ---
    if (vk == VK_ESCAPE && g_lastCorrection.valid) {
        // Only undo if still in the same window
        if (GetForegroundWindow() == g_lastCorrection.hwnd) {
            // Convert post-correction chars back to original language
            std::wstring postText(g_lastCorrection.postChars.begin(),
                                  g_lastCorrection.postChars.end());
            std::wstring convertedPost;
            if (!postText.empty()) {
                convertedPost = ConvertTextBidirectional(
                    postText,
                    Layouts::GetLayoutForLanguage(g_lastCorrection.correctedLang),
                    Layouts::GetLayoutForLanguage(g_lastCorrection.originalLang));
            }

            Dbg("UNDO: reverting '%s'+'%s' back to '%s'+'%s', lang %s -> %s",
                ws2s(g_lastCorrection.correctedText).c_str(),
                ws2s(postText).c_str(),
                ws2s(g_lastCorrection.originalText).c_str(),
                ws2s(convertedPost).c_str(),
                g_lastCorrection.correctedLang.c_str(),
                g_lastCorrection.originalLang.c_str());

            g_isSendingInput.store(true);
            BOOL blocked = BlockInput(TRUE);

            // Remove corrected text + any post-correction characters
            size_t totalChars = g_lastCorrection.correctedText.size()
                              + g_lastCorrection.postChars.size();
            SendBackspaces(totalChars);

            // Switch back to original language
            ChangeKeyboardLayout(g_lastCorrection.originalLang);

            // Retype original text + converted post-correction text
            std::wstring fullOriginal = g_lastCorrection.originalText + convertedPost;
            std::vector<wchar_t> origChars(fullOriginal.begin(), fullOriginal.end());
            SendString(origChars);


            if (blocked) BlockInput(FALSE);
            g_isSendingInput.store(false);

            // Record undo time for the grace-period guard
            g_lastCorrectionTick = GetTickCount();
            g_lastCorrectionLang = g_lastCorrection.originalLang;

            // Restore saved window state to original language
            if (g_windows && Config::SaveWindowState.load()) {
                g_windows->SetLanguage(g_lastCorrection.hwnd,
                                       g_lastCorrection.ctxHash,
                                       g_lastCorrection.originalLang);
            }
            Config::LastSetting = g_lastCorrection.originalLang;

            // Disable detection — user explicitly chose to keep their text
            Config::SEARCH.store(false);
            g_cache.Clear();
            g_history.Clear();

            // ── Feedback: Pattern A — Esc-undo ──
            // The correction was wrong. Log it and add the corrected text
            // to the exception list so it (and its prefixes) won't fire again.
            {
                Feedback::Entry fb;
                fb.type          = "esc_undo";
                fb.originalText  = g_lastCorrection.originalText;
                fb.correctedText = g_lastCorrection.correctedText;
                fb.fromLang      = g_lastCorrection.originalLang;
                fb.toLang        = g_lastCorrection.correctedLang;
                fb.actualLang    = g_lastCorrection.originalLang;
                fb.confidence    = g_lastCorrection.confidence;
                fb.numChars      = g_lastCorrection.numChars;
                Feedback::LogEvent(fb);
                Feedback::AddException(
                    g_lastCorrection.correctedLang,
                    g_lastCorrection.correctedText);
                Feedback::AddOverride(
                    g_lastCorrection.correctedLang,
                    g_lastCorrection.correctedText,
                    g_lastCorrection.originalLang);
                // ── Adaptive calibration: FP signal ──────────────────
                Feedback::RecordOutcome(g_lastCorrection.originalLang,
                                        g_lastCorrection.correctedLang,
                                        Feedback::Outcome::FalsePositive);
                Dbg("FEEDBACK: esc_undo %s->%s conf=%.3f",
                    g_lastCorrection.originalLang.c_str(),
                    g_lastCorrection.correctedLang.c_str(),
                    g_lastCorrection.confidence);
            }

            g_lastCorrection.valid = false;
            g_pendingRejection.active = false;
            UpdateTrayTooltip();
            UpdateTrayIconState();

            return 1; // block the Esc key
        }
        InvalidateCorrection();
    }

    // --- Arrow / navigation keys break word continuity ---
    if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
        vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT) {
        MaybeConfirmTP();
        g_cache.Clear();
        g_history.Clear();
        g_lastCorrection.valid = false;
        Dbg("NAV-KEY: vk=0x%02X — cache cleared", vk);
    }

    // --- Invalidate undo on paragraph break or buffer overflow ---
    if (g_lastCorrection.valid && vk != VK_ESCAPE) {
        if (vk == VK_RETURN ||
            g_lastCorrection.postChars.size() >= MAX_UNDO_POST_CHARS) {
            MaybeConfirmTP();
            g_lastCorrection.valid = false;
        }
    }

    // --- Focus-change detection (belt-and-suspenders) ---
    // EVENT_SYSTEM_FOREGROUND handles most focus changes, but we
    // also check here to catch edge cases where the WinEvent
    // callback hasn't been dispatched yet, and to detect in-window
    // tab switches (title changes) and focus-control changes
    // (Tab between text fields in classic Win32 windows).
    //
    // Context hash is only checked when the cache is empty (start of
    // a new typing session).  This avoids spurious resets when apps
    // like Notepad++ update the title mid-typing (e.g. prepending
    // "*" for unsaved changes).
    {
        HWND currentHwnd = GetForegroundWindow();
        if (currentHwnd) {
            bool hwndChanged   = (currentHwnd != g_lastForegroundHwnd);
            bool contextChanged = false;
            if (!hwndChanged && g_cache.Size() == 0) {
                // Same HWND, no chars yet — check for tab switch
                // or focused-control change (Tab between fields).
                size_t ctxHash = GetWindowContextHash(currentHwnd);
                contextChanged = (ctxHash != g_lastContextHash);
            }
            if (hwndChanged || contextChanged) {
                HandleFocusChange();
            }
        }
    }

    // --- Track manual layout changes ---
    // If the user manually switched the layout (e.g. Alt+Shift),
    // update the saved language and DISABLE detection (SEARCH=false).
    // A manual switch is an ultimate signal that the user chose their
    // language — respect it unconditionally.  Detection re-enables on
    // the next context change (window/tab switch, click, etc.).
    {
        if (g_windows && g_lastForegroundHwnd) {
            std::string windowLang =
                g_windows->GetLanguage(g_lastForegroundHwnd, g_lastContextHash);
            if (!windowLang.empty()) {
                std::string currentLayout = GetCurrentKeyboardLayout();
                if (windowLang != currentLayout) {
                    // Check if we're within the post-correction grace
                    // period.  Some windows (e.g. common file dialogs)
                    // revert the layout change we applied during
                    // correction.  In that case re-apply the layout
                    // instead of treating this as a manual switch.
                    DWORD now = GetTickCount();
                    bool inGracePeriod =
                        (g_lastCorrectionTick != 0 &&
                         !g_lastCorrectionLang.empty() &&
                         (now - g_lastCorrectionTick) < CORRECTION_GRACE_MS &&
                         windowLang == g_lastCorrectionLang);

                    if (inGracePeriod) {
                        Dbg("GRACE-REAPPLY: window reverted %s → %s within %lu ms of correction, re-applying %s",
                            windowLang.c_str(), currentLayout.c_str(),
                            (unsigned long)(now - g_lastCorrectionTick),
                            g_lastCorrectionLang.c_str());

                        // Re-apply the layout change
                        ChangeKeyboardLayout(g_lastCorrectionLang);

                        // Expire the grace period so we don't loop
                        g_lastCorrectionTick = 0;
                        g_lastCorrectionLang.clear();

                        // Don't disable detection — this was not a
                        // deliberate user action.
                    } else {
                        // Layout changed since last confirmed → manual switch
                        Dbg("MANUAL-SWITCH: %s → %s for hwnd=%p ctxHash=%zu",
                            windowLang.c_str(), currentLayout.c_str(),
                            g_lastForegroundHwnd, g_lastContextHash);

                        // When the switch really happened (it is only noticed
                        // on this keydown, possibly seconds later).
                        const DWORD detectTick = GetTickCount();
                        // Was auto-detection active when the user switched?
                        // (SEARCH is turned off further down this block.)
                        const bool detectionWasOn = Config::SEARCH.load();
                        const DWORD switchTick = ManualSwitchTick(chordUpTick, detectTick);

                        // ── Feedback: detect rejected correction ──
                        // Two complementary signals:
                        //
                        // 1) Direct switch-away: the user switched FROM the
                        //    corrected language while still on the corrected
                        //    text (g_lastCorrection.valid: no click, paste,
                        //    Enter or arrow since) and WITHOUT having typed in
                        //    the corrected language (postChars empty: nothing
                        //    typed, or typed and erased again).  Typing in the
                        //    corrected language and then switching back is the
                        //    user accepting the correction and code-switching
                        //    on purpose (Hebrew text, one English word, back to
                        //    Hebrew), never a rejection.  Split by strength,
                        //    because a wrong permanent exception can never be
                        //    undone by the user, while a missed one repeats:
                        //    - strong: within SWITCH_AWAY_FAST_MS and back to
                        //      the original language -> exception + override
                        //      + FP now.
                        //    - weak: otherwise up to SWITCH_AWAY_WINDOW_MS
                        //      -> FP calibration nudge + one strike; the
                        //      second strike on the same text adds the
                        //      exception (override only if back to original).
                        //
                        // 2) Pending rejection (Pattern B): backspace erased
                        //    past the correction boundary, then manual switch
                        //    follows within a shorter window.
                        bool feedbackLogged = false;
                        DWORD now = switchTick;

                        const DWORD sinceCorrection = now - g_lastCorrectionTick;
                        if (!feedbackLogged &&
                            g_lastCorrection.valid &&
                            g_lastCorrectionTick != 0 &&
                            sinceCorrection < Feedback::SWITCH_AWAY_WINDOW_MS &&
                            g_lastCorrection.postChars.empty() &&
                            windowLang == g_lastCorrectionLang &&
                            g_lastCorrection.correctedLang == g_lastCorrectionLang) {
                            const bool backToOriginal =
                                (currentLayout == g_lastCorrection.originalLang);
                            const bool strong =
                                sinceCorrection < Feedback::SWITCH_AWAY_FAST_MS &&
                                backToOriginal;

                            int strikes = 0;
                            bool learnException = strong;
                            if (!strong) {
                                strikes = ++g_rejectionStrikes[{
                                    g_lastCorrection.correctedLang,
                                    g_lastCorrection.correctedText }];
                                learnException = (strikes >= REJECTION_STRIKES_FOR_EXCEPTION);
                            }

                            Feedback::Entry fb;
                            fb.type          = "manual_override";
                            fb.originalText  = g_lastCorrection.originalText;
                            fb.correctedText = g_lastCorrection.correctedText;
                            fb.fromLang      = g_lastCorrection.originalLang;
                            fb.toLang        = g_lastCorrection.correctedLang;
                            fb.actualLang    = currentLayout;
                            fb.confidence    = g_lastCorrection.confidence;
                            fb.numChars      = g_lastCorrection.numChars;
                            Feedback::LogEvent(fb);
                            if (learnException) {
                                Feedback::AddException(
                                    g_lastCorrection.correctedLang,
                                    g_lastCorrection.correctedText);
                                // The override forces the reverse direction:
                                // only learn it when the user went back to
                                // exactly the original language.
                                if (backToOriginal)
                                    Feedback::AddOverride(
                                        g_lastCorrection.correctedLang,
                                        g_lastCorrection.correctedText,
                                        g_lastCorrection.originalLang);
                            }
                            // ── Adaptive calibration: FP signal ──────────
                            Feedback::RecordOutcome(g_lastCorrection.originalLang,
                                                    g_lastCorrection.correctedLang,
                                                    Feedback::Outcome::FalsePositive);
                            Dbg("FEEDBACK: switch_away %s %s→%s actual=%s conf=%.3f "
                                "elapsed=%lums chordTimed=%d strikes=%d exception=%d",
                                strong ? "strong" : "weak",
                                g_lastCorrection.originalLang.c_str(),
                                g_lastCorrection.correctedLang.c_str(),
                                currentLayout.c_str(),
                                g_lastCorrection.confidence,
                                (unsigned long)sinceCorrection,
                                (int)(switchTick != detectTick),
                                strikes, (int)learnException);
                            feedbackLogged = true;
                        }

                        // Signal 2: pending rejection from backspace-past-boundary
                        if (!feedbackLogged &&
                            g_pendingRejection.active &&
                            (now - g_pendingRejection.tick) < Feedback::REJECTION_WINDOW_MS) {
                            Feedback::Entry fb;
                            fb.type          = "manual_override";
                            fb.originalText  = g_pendingRejection.originalText;
                            fb.correctedText = g_pendingRejection.correctedText;
                            fb.fromLang      = g_pendingRejection.fromLang;
                            fb.toLang        = g_pendingRejection.toLang;
                            fb.actualLang    = currentLayout;
                            fb.confidence    = g_pendingRejection.confidence;
                            fb.numChars      = g_pendingRejection.numChars;
                            Feedback::LogEvent(fb);
                            Feedback::AddException(
                                g_pendingRejection.toLang,
                                g_pendingRejection.correctedText);
                            // Override only when back to the original language.
                            if (currentLayout == g_pendingRejection.fromLang)
                                Feedback::AddOverride(
                                    g_pendingRejection.toLang,
                                    g_pendingRejection.correctedText,
                                    g_pendingRejection.fromLang);
                            // ── Adaptive calibration: FP signal ──────────
                            Feedback::RecordOutcome(g_pendingRejection.fromLang,
                                                    g_pendingRejection.toLang,
                                                    Feedback::Outcome::FalsePositive);
                            Dbg("FEEDBACK: pending_rejection %s→%s actual=%s conf=%.3f",
                                g_pendingRejection.fromLang.c_str(),
                                g_pendingRejection.toLang.c_str(),
                                currentLayout.c_str(),
                                g_pendingRejection.confidence);
                            feedbackLogged = true;
                        }

                        // Typed on in the corrected language, then switched
                        // away: the user accepted the correction (e.g. one
                        // English word inside Hebrew text, then back).
                        // Confirm it now; this switch is deliberate, not a
                        // missed detection.
                        bool deliberateSwitch = false;
                        if (!feedbackLogged &&
                            g_lastCorrection.valid &&
                            g_lastCorrectionTick != 0 &&
                            !g_lastCorrection.postChars.empty() &&
                            windowLang == g_lastCorrection.correctedLang) {
                            MaybeConfirmTP(switchTick, /*force=*/true);
                            deliberateSwitch = true;
                        }

                        // Not a rejection: confirm a pending TP whose window
                        // expired (measured at the real switch time).
                        if (!feedbackLogged)
                            MaybeConfirmTP(switchTick);

                        // A switch at a word boundary (cache empty or ending in
                        // a space) with no erasing just before it is the user
                        // changing language on purpose for the next word.  Only
                        // a mid-word switch or one right after Backspace looks
                        // like "typed on the wrong layout" = a missed
                        // detection.  Counting deliberate switches as misses
                        // loosened the thresholds and caused false switches.
                        if (!feedbackLogged && !deliberateSwitch) {
                            // Mid-word = the last typed char is a letter.  After
                            // a space or "-" ("ה-" then switch to type "word")
                            // the user is starting a new word on purpose.
                            const auto cc = g_cache.GetCache();
                            const bool midWord = !cc.empty() && iswalpha(cc.back());
                            // With detection off (already decided for this
                            // field, or switched manually before) the detector
                            // could not have acted, so it did not miss anything:
                            // e.g. Hebrew, switch to English for one word, back.
                            if (!detectionWasOn) {
                                deliberateSwitch = true;
                                Dbg("CALIB: deliberate_switch %s→%s (detection off, not a miss)",
                                    windowLang.c_str(), currentLayout.c_str());
                            } else if (!prevKeyWasBackspace && !midWord) {
                                deliberateSwitch = true;
                                Dbg("CALIB: deliberate_switch %s→%s (word boundary, not a miss)",
                                    windowLang.c_str(), currentLayout.c_str());
                            }
                        }
                        g_pendingRejection.active = false;

                        // Pure voluntary switch (no recent correction rejected):
                        // possible FN — the system failed to auto-switch for this pair.
                        if (!feedbackLogged && !deliberateSwitch) {
                            Feedback::RecordOutcome(windowLang, currentLayout,
                                                    Feedback::Outcome::FalseNegative);
                            const DetectTrace& t = g_lastDetectTrace;
                            Dbg("CALIB: fn_manual_switch %s→%s", windowLang.c_str(), currentLayout.c_str());
                            Dbg("FN-CONTEXT: last=%s age=%lums best=%s conf=%.3f req=%.3f "
                                "margin=%.3f incumbent=%.3f chars=%zu lexSuppress=%d caseExcl=%d text=%s",
                                t.reason, t.tick ? (unsigned long)(GetTickCount() - t.tick) : 0UL,
                                t.lang.c_str(), t.conf, t.required, t.margin, t.incumbent,
                                t.numChars, (int)t.lexSuppress, (int)g_lastCaseExcluded,
                                ws2s(g_lastDetectText).c_str());
                        }

                        // Expire any lingering grace period
                        g_lastCorrectionTick = 0;
                        g_lastCorrectionLang.clear();

                        if (Config::SaveWindowState.load()) {
                            g_windows->SetLanguage(g_lastForegroundHwnd,
                                                   g_lastContextHash, currentLayout);

                            // Also save under live hash if different
                            size_t liveCtxHash = GetWindowContextHash(g_lastForegroundHwnd);
                            if (liveCtxHash != g_lastContextHash) {
                                g_windows->SetLanguage(g_lastForegroundHwnd,
                                                       liveCtxHash, currentLayout);
                                g_lastContextHash = liveCtxHash;
                            }
                        }
                        Config::LastSetting = currentLayout;
                        g_cache.Clear();
                        g_history.Clear();
                        Config::SEARCH.store(false);
                        g_lastCorrection.valid = false;
                        UpdateTrayTooltip();
                        UpdateTrayIconState();
                    }
                }
            }
        }
    }

    // --- Handle character input ---
    // Skip keyboard shortcuts: Ctrl+key (except Ctrl+Alt = AltGr on some
    // layouts) and standalone Alt+key are not text input.
    bool ctrlHeld = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    bool altHeld  = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    if (ctrlHeld && !altHeld) {
        // Text-changing shortcuts invalidate the cache
        if (vk == 'V' || vk == 'X' || vk == 'Z' || vk == VK_BACK) {
            g_cache.Clear();
            g_history.Clear();
            InvalidateCorrection();
            Dbg("SHORTCUT: Ctrl+%c — cache cleared", static_cast<char>(vk == VK_BACK ? 'B' : vk));
        }
        return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
    }
    if (altHeld && !ctrlHeld) {
        // Alt+key shortcuts (e.g. Alt+F4) — pass through, don't cache
        return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
    }

    bool shiftHeld = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    bool capsOn = (GetKeyState(VK_CAPITAL) & 0x0001) != 0;

    // Hebrew has no uppercase — CapsLock is irrelevant and must be
    // ignored, otherwise Shift+CapsLock XOR produces false (user
    // intends uppercase for the target language but XOR cancels out).
    if (capsOn) {
        std::string curLang = GetCurrentKeyboardLayout();
        if (curLang == "he") capsOn = false;
    }

    bool isUpperIntent = shiftHeld ^ capsOn; // XOR: Shift flips CapsLock

    if (vk == VK_BACK) {
        g_cache.DelChar();
        // Undo buffer: pop last post-correction char, or invalidate
        // if backspace reaches into the corrected text itself
        if (g_lastCorrection.valid) {
            if (!g_lastCorrection.postChars.empty())
                g_lastCorrection.postChars.pop_back();
            else {
                // User erased past the corrected text boundary.
                // Save metadata for Pattern B feedback detection.
                g_pendingRejection.originalText  = g_lastCorrection.originalText;
                g_pendingRejection.correctedText = g_lastCorrection.correctedText;
                g_pendingRejection.fromLang      = g_lastCorrection.originalLang;
                g_pendingRejection.toLang        = g_lastCorrection.correctedLang;
                g_pendingRejection.confidence    = g_lastCorrection.confidence;
                g_pendingRejection.numChars      = g_lastCorrection.numChars;
                g_pendingRejection.tick           = GetTickCount();
                g_pendingRejection.active         = true;
                Dbg("PENDING-REJECTION: %s->%s (backspace past boundary)",
                    g_lastCorrection.originalLang.c_str(),
                    g_lastCorrection.correctedLang.c_str());
                g_lastCorrection.valid = false;
            }
        }
    } else if (vk == VK_SPACE) {
        g_cache.PushChar(L' ', false);
        if (g_lastCorrection.valid)
            g_lastCorrection.postChars.push_back(L' ');
    } else if (vk == VK_RETURN) {
        // Enter: placeholder (same as Python version)
    } else if ((vk >= 0x30 && vk <= 0x5A) || (vk >= VK_OEM_1 && vk <= VK_OEM_3) ||
               (vk >= VK_OEM_4 && vk <= VK_OEM_8)) {
        wchar_t ch = VkToWchar(vk);
        if (ch != 0) {
            // If the OS produced an uppercase character (e.g. Latin 'I','D','F'
            // via Shift or CapsLock on the Hebrew keyboard layout, where capsOn
            // is zeroed for Hebrew), honour that regardless of the computed flag.
            bool effectiveUpperIntent = isUpperIntent || (iswupper(ch) != 0);
            g_cache.PushChar(ch, effectiveUpperIntent);
            if (g_lastCorrection.valid)
                g_lastCorrection.postChars.push_back(ch);
        }
    }

    // --- Language detection (adaptive confidence) ---
    size_t cacheSize = g_cache.Size();
    if (Config::SEARCH.load() &&
        cacheSize >= static_cast<size_t>(Config::EarlyDetectionMinChars) &&
        g_detector)
    {
        // Note: per-pair parameters may require more chars than the global
        // default minimum.  The global check here is a fast early-out;
        // TypoResilientDetect performs the pair-specific min-chars check
        // after it determines the best candidate language.
        std::string currentLangId = GetCurrentKeyboardLayout();
        std::wstring text = g_cache.GetText();

        // "ה-word" typed on the Hebrew layout: score and convert only the
        // part after the prefix hyphen (see HebrewHyphenPrefixLen).
        const size_t hyphenPrefixLen =
            (currentLangId == "he") ? HebrewHyphenPrefixLen(text) : 0;
        if (hyphenPrefixLen > 0) text = text.substr(hyphenPrefixLen);

        // ── Count alphabetic characters ──────────────────────────────
        // Non-alpha symbols (e.g. //, ;, commas, brackets) must NOT count
        // toward the minimum character requirement or lower the confidence
        // threshold.  Only iswalpha characters carry actual language signal.
        //
        // Important: Hebrew/Russian letters entered via their keyboard layouts
        // are all iswalpha==true, so they are always kept.  For example, the
        // physical comma key on Hebrew keyboard produces 'ת' (iswalpha=true)
        // and the period key produces 'ץ' (iswalpha=true).  Only ASCII
        // punctuation that entered the cache from an English keyboard at the
        // same physical position will have iswalpha==false and be excluded.
        size_t alphaCount = 0;
        for (wchar_t c : text) {
            if (iswalpha(c)) ++alphaCount;
        }

        // ── Build detectionText: alpha chars + spaces only, trimmed ──
        // Used for variant generation and model input so that leading/trailing
        // symbols (like "// text" → "text") don't bias or confuse the model.
        // The full cache text (text / cachedText) is still used for correction
        // so the backspace count and conversion are always accurate.
        //
        // Also lowercase everything: the model dictionary is lowercase-only, so
        // uppercase Latin letters (e.g. 'I','D','F' produced by Shift/CapsLock on
        // the Hebrew layout) would be silently dropped otherwise, causing the
        // consecutive-agreement streak to reset on every such keystroke.
        std::wstring detectionText;
        {
            detectionText.reserve(text.size());
            for (wchar_t c : text) {
                if (iswalpha(c) || c == L' ')
                    detectionText += towlower(c);
            }
            // Trim leading/trailing spaces
            size_t s = detectionText.find_first_not_of(L' ');
            if (s == std::wstring::npos) {
                detectionText.clear();
            } else {
                size_t e = detectionText.find_last_not_of(L' ');
                detectionText = detectionText.substr(s, e - s + 1);
            }
        }

        // Edge-case filter: skip detection for URLs, paths, or insufficient
        // alphabetic content.
        bool shouldSkip = false;
        if (text.find(L"://") != std::wstring::npos ||
            text.find(L"www.") != std::wstring::npos ||
            text.find(L"http") != std::wstring::npos) {
            shouldSkip = true;
            ++Config::Guards.skipUrlOrPath;
            Dbg("SKIP: skip_url_or_path (url/http pattern in cache)");
        }
        if (!shouldSkip &&
            text.size() > 2 && text[1] == L':' && (text[2] == L'\\' || text[2] == L'/')) {
            shouldSkip = true;
            ++Config::Guards.skipUrlOrPath;
            Dbg("SKIP: skip_url_or_path (drive-path pattern in cache)");
        }
        // Require a minimum number of actual letter characters.
        // This replaces the old ">50% alpha ratio" check — we now insist on
        // at least EarlyDetectionMinChars real letter characters so that
        // entries like "// x" or "; ab" (lots of symbols, few letters) are
        // ignored early without entering the expensive detection path.
        if (!shouldSkip &&
            (alphaCount < static_cast<size_t>(Config::EarlyDetectionMinChars) ||
             detectionText.size() < static_cast<size_t>(Config::EarlyDetectionMinChars))) {
            shouldSkip = true;
            ++Config::Guards.skipLowAlpha;
            g_lastDetectTrace = { "skip_low_alpha", "", 0, 0, 0, 0, alphaCount, false, GetTickCount() };
            Dbg("SKIP: skip_low_alpha (alpha=%zu detText=%zu minChars=%d)",
                alphaCount, detectionText.size(), Config::EarlyDetectionMinChars);
        }

        // Language-pair control: a language whose layout is not installed or
        // that the user disabled is never a source or a target.
        if (!shouldSkip && !LangAvail::IsLangUsable(currentLangId)) {
            shouldSkip = true;
            g_lastDetectTrace = { "skip_lang_disabled", "", 0, 0, 0, 0, alphaCount, false, GetTickCount() };
            Dbg("SKIP: skip_lang_disabled (current=%s)", currentLangId.c_str());
        }
        const std::set<std::string> disabledTargets =
            shouldSkip ? std::set<std::string>{} : LangAvail::ExcludedTargets(currentLangId);

        if (!shouldSkip) {
            // ── Variant generation (source-restricted) ──────────────────
            // The text was physically typed on the CURRENT layout, so the
            // only meaningful interpretations are:
            //   • identity            — is it valid current-language text?
            //   • currentLang → other — is the "gibberish" actually `other`?
            // Generating all 6 cross-layout conversions (as before) allowed
            // the model to win on a variant whose source layout ≠ currentLang,
            // while the correction always does currentLang→bestLang — a latent
            // mismatch.  Restricting to current-sourced conversions removes
            // that mismatch AND halves the number of ONNX inferences (which
            // also keeps the low-level hook well under its timeout).
            const std::wstring& curLayout =
                Layouts::GetLayoutForLanguage(currentLangId);
            const char* otherLangs[] = { "en", "ru", "he" };

            std::vector<std::wstring> textVariants;
            // Identity: the text exactly as typed (detects "no switch needed").
            textVariants.push_back(detectionText);
            for (const char* o : otherLangs) {
                if (currentLangId == o || disabledTargets.count(o)) continue;
                const std::wstring& toLayout = Layouts::GetLayoutForLanguage(o);
                if (HasLeakedLayoutChars(detectionText, curLayout, toLayout))
                    continue;   // skip lossy conversion
                textVariants.push_back(
                    ConvertTextBidirectional(detectionText, curLayout, toLayout));
            }

            // Deduplicate (preserving first occurrence order)
            {
                std::vector<std::wstring> unique;
                std::set<std::wstring> seen;
                for (auto& v : textVariants) {
                    if (seen.insert(v).second)
                        unique.push_back(std::move(v));
                }
                textVariants = std::move(unique);
            }

            // ── Hebrew final-form normalised variants (Iteration 2 — B) ──
            // For any variant that contains Hebrew characters (including
            // sofit forms ך ם ן ף ץ), add a normalised copy so that
            // TypoResilientDetect can pick up the higher-confidence score.
            // The normalised strings are model-input only; the user's
            // original text is used for the actual backspace/retype.
            {
                std::vector<std::wstring> toAdd;
                std::set<std::wstring> existing(textVariants.begin(), textVariants.end());
                for (const auto& v : textVariants) {
                    bool hasHebrew = false;
                    for (wchar_t c : v) {
                        if (c >= 0x05D0 && c <= 0x05EA) { hasHebrew = true; break; }
                    }
                    if (hasHebrew) {
                        std::wstring normed = NormalizeHebrewFinals(v);
                        if (normed != v && existing.find(normed) == existing.end()) {
                            existing.insert(normed);
                            toAdd.push_back(std::move(normed));
                        }
                    }
                }
                for (auto& v : toAdd) textVariants.push_back(std::move(v));
            }

            // ── Case-signal Hebrew exclusion (Iteration 5 — A) ──────────
            // Hebrew has no uppercase letters.  Any text with multiple
            // capital-intent chars (ALL-CAPS abbreviations: FPS, USB, NATO)
            // or an internal capital (CamelCase: iPhone, myVar) cannot
            // plausibly be Hebrew.  Exclude it as a detection candidate so
            // the model doesn't waste agreement cycles on false Hebrew hits.
            //
            // Sentence-initial capitals ("Hello", "Привет") are NOT counted:
            // HasInternalCapital() skips the first alphabetic character.
            std::set<std::string> caseExcludedLangs;
            if (Config::EnableCaseBasedHeExclusion) {
                int  upperCount       = g_cache.UpperCount();
                bool internalCapital  = g_cache.HasInternalCapital();
                if (upperCount >= Config::CaseExclusionMinCaps || internalCapital) {
                    caseExcludedLangs.insert("he");
                    Dbg("EXCL: Hebrew excluded by case signal "
                        "(upperCount=%d internalCap=%d minCaps=%d)",
                        upperCount, (int)internalCapital,
                        Config::CaseExclusionMinCaps);
                }
            }

            // Typo-resilient detection: consecutive agreement + drop-one boosting
            // Uses per-language-pair parameters for confidence thresholds.
            // alphaCount (not cacheSize) is used as numChars so that non-alpha
            // symbols don't artificially lower the required confidence.
            //
            // ── Hook-timeout guard ──────────────────────────────────────────
            // ONNX inference runs synchronously here, inside the low-level
            // keyboard hook.  Windows has a LowLevelHooksTimeout (default
            // ~300 ms) after which it delivers the key to the app anyway,
            // even if the hook later returns 1.  The correction thread
            // compensates using the hook-entry timestamp (hookEntryMs, set at
            // the top of this callback) and the registry-derived threshold:
            // if the hook has run >= GetHookTimeoutSafeMs() we assume the
            // triggering key was already delivered and add one extra backspace
            // (bsCount = cacheLen instead of cacheLen-1).

            g_lastDetectText   = text;
            g_lastCaseExcluded = !caseExcludedLangs.empty();
            auto detection = TypoResilientDetect(
                *g_detector, textVariants, currentLangId, alphaCount, g_history,
                caseExcludedLangs, /*isFallback=*/false, disabledTargets);

            if (detection.has_value()) {
                std::string bestLang = detection->language;  // copy — may be overridden
                bool didCorrection = false;

                Dbg("DETECTION: currentLang=%s bestLang=%s conf=%.3f cacheText=%s detText=%s alpha=%zu",
                    currentLangId.c_str(), bestLang.c_str(), detection->confidence,
                    ws2s(text).c_str(), ws2s(detectionText).c_str(), alphaCount);

                // Learned correction override: if the model says the
                // text matches the current keyboard (no correction
                // needed), check if the user previously rejected the
                // reverse correction for this exact text.  If so,
                // override the model and apply the learned direction.
                if (currentLangId == bestLang) {
                    std::string overrideLang = Feedback::GetOverride(currentLangId, text);
                    if (!overrideLang.empty() && !disabledTargets.count(overrideLang)) {
                        Dbg("OVERRIDE: learned %s→%s for %s",
                            currentLangId.c_str(), overrideLang.c_str(),
                            ws2s(text).c_str());
                        bestLang = overrideLang;
                    }
                }

                if (currentLangId != bestLang) {

                    // ── File-dialog English protection (Iteration 3 — C) ──
                    // When the user has English active and is typing in a file
                    // save/open dialog, block automatic switches to Hebrew or
                    // Russian.  Filename entry is almost always Latin; a false
                    // positive here is worse than a missed correction.
                    // Manual layout switches by Alt+Shift are never affected.
                    if (Config::DisableAutoSwitchFromEnglishInFileDialogs &&
                        currentLangId == "en" &&
                        (bestLang == "he" || bestLang == "ru"))
                    {
                        FileDialogConfidence fdCtx =
                            IsFileDialogContext(g_lastForegroundHwnd);
                        if (fdCtx != FileDialogConfidence::None) {
                            ++Config::Guards.skipFileDialogEnProtection;
                            Dbg("SKIP: skip_file_dialog_en_protection "
                                "(en→%s blocked in %s file-dialog, hwnd=%p)",
                                bestLang.c_str(),
                                fdCtx == FileDialogConfidence::Definite
                                    ? "definite" : "probable",
                                g_lastForegroundHwnd);
                            // Clear cache so a fresh word gets a fair shot
                            g_cache.Clear();
                            g_history.Clear();
                            return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
                        }
                    }

                    // Guard: reject detection if converting from the
                    // current layout to the detected layout would lose
                    // characters (leaked chars).  The variant filter
                    // already skips lossy conversion *variants*, but the
                    // model may still pick a target language via another
                    // variant.  Without this guard, the correction would
                    // produce mixed-script text (e.g. uppercase chars
                    // leaking through an en→he conversion).
                    if (HasLeakedLayoutChars(
                            text,
                            Layouts::GetLayoutForLanguage(currentLangId),
                            Layouts::GetLayoutForLanguage(bestLang))) {
                        Dbg("REJECT: leaked chars in %s→%s, skipping correction",
                            currentLangId.c_str(), bestLang.c_str());
                        // Don't correct, but let the history accumulate
                        // so that once more chars are typed and the model
                        // converges on the right language, it can fire.
                        g_cache.Clear();
                        g_history.Clear();
                        // Keep SEARCH enabled for the next attempt.
                        return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
                    }

                    size_t cacheLen = g_cache.Size();
                    auto cacheChars = g_cache.GetCache();
                    // Keep a Hebrew "ה-" prefix as typed: retype only the tail.
                    if (hyphenPrefixLen > 0 && hyphenPrefixLen < cacheChars.size()) {
                        cacheChars.erase(cacheChars.begin(),
                                         cacheChars.begin() + hyphenPrefixLen);
                        cacheLen = cacheChars.size();
                    }

                    // Convert cached text to the detected language
                    std::wstring cachedText(cacheChars.begin(), cacheChars.end());
                    std::wstring correctedText = ConvertTextBidirectional(
                        cachedText,
                        Layouts::GetLayoutForLanguage(currentLangId),
                        Layouts::GetLayoutForLanguage(bestLang)
                    );

                    Dbg("CORRECT: cacheLen=%zu cached=%s corrected=%s",
                        cacheLen, ws2s(cachedText).c_str(), ws2s(correctedText).c_str());

                    // Exception guard: if this exact corrected text was
                    // previously rejected by the user, skip the correction.
                    // Instead of clearing the cache (which would lose the
                    // buffered chars and cause partial corrections), try a
                    // fallback detection with the rejected language excluded.
                    if (Feedback::IsException(bestLang, correctedText)) {
                        Dbg("REJECT: correctedText is in user exception list for %s",
                            bestLang.c_str());

                        // Try fallback: re-detect excluding the rejected language.
                        // This lets a second-best language (e.g. Russian when
                        // Hebrew was rejected) correct the full cached word.
                        // Merge the user-rejected lang with any case-based exclusions
                        // so the fallback inherits the same candidate restrictions.
                        bool fallbackApplied = false;
                        std::set<std::string> excluded = caseExcludedLangs;
                        excluded.insert(bestLang);
                        auto fallback = TypoResilientDetect(
                            *g_detector, textVariants, currentLangId, alphaCount,
                            g_history, excluded, /*isFallback=*/true, disabledTargets);

                        if (fallback.has_value() &&
                            fallback->language != currentLangId &&
                            !HasLeakedLayoutChars(
                                text,
                                Layouts::GetLayoutForLanguage(currentLangId),
                                Layouts::GetLayoutForLanguage(fallback->language)))
                        {
                            std::wstring fbCorrected = ConvertTextBidirectional(
                                cachedText,
                                Layouts::GetLayoutForLanguage(currentLangId),
                                Layouts::GetLayoutForLanguage(fallback->language));

                            if (!Feedback::IsException(fallback->language, fbCorrected)) {
                                Dbg("EXCEPTION-FALLBACK: %s->%s conf=%.3f corrected=%s",
                                    currentLangId.c_str(), fallback->language.c_str(),
                                    fallback->confidence,
                                    ws2s(fbCorrected).c_str());
                                bestLang      = fallback->language;
                                correctedText = fbCorrected;
                                detection     = fallback;
                                fallbackApplied = true;
                            }
                        }

                        if (!fallbackApplied) {
                            // No viable alternative — keep cache intact so the
                            // next keystroke re-evaluates the full word.  Clear
                            // only history to reset the agreement gate.
                            g_history.Clear();
                            return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
                        }
                    }

                    // Preserve per-character capitalisation from the original
                    // shift states recorded at input time.
                    //
                    // On layouts without uppercase (Hebrew), Shift+key is stored
                    // as the base (unshifted) character PLUS shiftState_[i]=true
                    // (see VkToWchar).  After layout conversion that base char
                    // becomes a lowercase target-language letter; we restore the
                    // original Shift intent here.
                    //
                    // This handles all cases uniformly:
                    //  • "IDF" → all three shift flags set → "IDF" preserved
                    //  • "iPhone" → only position 1 shift flag set → "iPhone"
                    //  • "Hello" → only position 0 shift flag set → "Hello"
                    //  • Skip when target is Hebrew (no uppercase letters).
                    if (bestLang != "he" && !correctedText.empty()) {
                        auto shiftStates = g_cache.GetShiftStates();
                        if (hyphenPrefixLen > 0 && hyphenPrefixLen < shiftStates.size())
                            shiftStates.erase(shiftStates.begin(),
                                              shiftStates.begin() + hyphenPrefixLen);
                        for (size_t i = 0;
                             i < correctedText.size() && i < shiftStates.size(); ++i)
                        {
                            if (!shiftStates[i]) continue;
                            wchar_t ch = correctedText[i];
                            if (!iswalpha(ch)) continue;

                            wchar_t upper = ch;
                            // LCMapStringW is the most reliable Windows API for
                            // Unicode case mapping — works for Cyrillic, etc.
                            LCMapStringW(LOCALE_USER_DEFAULT, LCMAP_UPPERCASE,
                                         &ch, 1, &upper, 1);

                            // Fallback: manual Cyrillic mapping (а–я → А–Я, ё → Ё)
                            if (upper == ch) {
                                if (ch >= 0x0430 && ch <= 0x044F)
                                    upper = ch - 0x0020;
                                else if (ch == 0x0451)
                                    upper = 0x0401;
                            }

                            if (upper != ch) {
                                correctedText[i] = upper;
                                if (!Security::RedactDebugLog.load())
                                    Dbg("CAPITALIZE[%zu]: U+%04X → U+%04X",
                                    i, (unsigned)ch, (unsigned)upper);
                            }
                        }
                    }

                    // ── Async correction dispatch (race fix) ────────────
                    // Previously the backspace+retype (with its Sleep()s)
                    // ran inline BEFORE `return 1`.  Under fast typing the
                    // low-level hook could exceed LowLevelHooksTimeout, so
                    // Windows delivered the triggering key to the app anyway
                    // — the screen then had cacheLen chars but we only
                    // deleted cacheLen-1, leaving a stray leading char
                    // (e.g. "афсуищщл" → "аfacebook").
                    //
                    // Fix: set the re-entrancy guard, hand the slow send work
                    // to a detached worker, and return immediately so the
                    // hook reliably blocks the triggering key.  Real user
                    // keystrokes are eaten by the g_isSendingInput guard at
                    // the top of the hook until the worker clears it.
                    //
                    // ── Timeout compensation ────────────────────────────
                    // Even with the async dispatch, the ONNX inference above
                    // still runs synchronously in this callback.  If the hook
                    // has been running >= the OS LowLevelHooksTimeout budget,
                    // Windows may have already delivered the triggering key to
                    // the app before we reach `return 1`.  In that case the app
                    // has cacheLen chars on screen (not cacheLen-1) and we must
                    // send one extra backspace to avoid leaving a stray char.
                    //
                    // The elapsed time is measured from the hook ENTRY
                    // (hookEntryMs, captured at the very top of this callback)
                    // so it includes ALL pre-inference work — matching the
                    // clock Windows uses.  The threshold is derived from the
                    // actual registry LowLevelHooksTimeout, not a hardcoded
                    // guess, so machines with a lowered timeout are handled.
                    const ULONGLONG HOOK_TIMEOUT_SAFE_MS = GetHookTimeoutSafeMs();
                    ULONGLONG detectionElapsedMs =
                        GetTickCount64() - hookEntryMs;
                    bool hookMayHaveTimedOut =
                        (detectionElapsedMs >= HOOK_TIMEOUT_SAFE_MS);

                    g_isSendingInput.store(true);

                    // Normal path: triggering key was blocked → app has
                    //   cacheLen-1 chars → delete cacheLen-1.
                    // Timeout path: triggering key was delivered by OS →
                    //   app has cacheLen chars → delete cacheLen.
                    size_t bsCount = hookMayHaveTimedOut
                                        ? cacheLen
                                        : (cacheLen > 1 ? cacheLen - 1 : 0);
                    std::wstring sendText  = correctedText;
                    std::string  sendLang  = bestLang;

                    Dbg("SENDING(async): backspaces=%zu text=%s elapsed=%llums%s",
                        bsCount, ws2s(correctedText).c_str(),
                        detectionElapsedMs,
                        hookMayHaveTimedOut ? " [TIMEOUT-COMP]" : "");

                    std::thread([bsCount, sendText, sendLang]() {
                        BOOL blocked = BlockInput(TRUE);
                        if (bsCount > 0)
                            SendBackspaces(bsCount);
                        ChangeKeyboardLayout(sendLang);
                        std::vector<wchar_t> chars(sendText.begin(), sendText.end());
                        SendString(chars);
                        if (blocked) BlockInput(FALSE);
                        // Release the guard LAST so no real keystroke slips in
                        // between the final injected char and the guard clear.
                        g_isSendingInput.store(false);
                    }).detach();

                    didCorrection = true;
                    ++Config::Guards.correctionsApplied;

                    // Record correction time for the grace-period guard
                    // against false manual-switch detection (windows that
                    // revert our WM_INPUTLANGCHANGEREQUEST).
                    g_lastCorrectionTick = GetTickCount();
                    g_lastCorrectionLang = bestLang;

                    // Save correction info for Esc-to-undo
                    g_lastCorrection.originalText  = cachedText;
                    g_lastCorrection.correctedText = correctedText;
                    g_lastCorrection.originalLang  = currentLangId;
                    g_lastCorrection.correctedLang = bestLang;
                    g_lastCorrection.confidence    = detection->confidence;
                    g_lastCorrection.numChars      = static_cast<int>(cacheLen);
                    g_lastCorrection.hwnd          = g_lastForegroundHwnd;
                    g_lastCorrection.ctxHash       = g_lastContextHash;
                    g_lastCorrection.postChars.clear();
                    g_lastCorrection.valid         = true;
                    g_pendingRejection.active      = false; // new correction supersedes

                    UpdateTrayTooltip();
                }

                // Confirm the detected language for this context —
                // whether or not a correction was needed.  This marks
                // the context as "decided" so future clicks in the same
                // window/tab/field don't restart detection.
                if (g_windows && g_lastForegroundHwnd) {
                    // Save under stable context hash
                    g_windows->SetLanguage(g_lastForegroundHwnd,
                                           g_lastContextHash, bestLang);

                    // Also save under current live hash if different
                    // (handles Notepad title drift during correction)
                    size_t liveCtxHash = GetWindowContextHash(g_lastForegroundHwnd);
                    if (liveCtxHash != g_lastContextHash) {
                        g_windows->SetLanguage(g_lastForegroundHwnd,
                                               liveCtxHash, bestLang);
                        // Update tracking so the next keystroke doesn't
                        // see a phantom context change from title drift
                        g_lastContextHash = liveCtxHash;
                    }

                    Dbg("SAVE-LANG: lang=%s hwnd=%p ctxHash=%zu liveCtxHash=%zu",
                        bestLang.c_str(), g_lastForegroundHwnd,
                        g_lastContextHash, liveCtxHash);
                }
                Config::LastSetting = bestLang;

                g_cache.Clear();
                g_history.Clear();
                Config::SEARCH.store(false);
                UpdateTrayIconState();

                if (didCorrection) {
                    return 1; // Block the current keystroke
                }
            }
        }
    }

    return CallNextHookEx(g_keyboardHook, nCode, wParam, lParam);
}

// ============================================================
// Low-level mouse hook procedure
// ============================================================
static LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode != HC_ACTION)
        return CallNextHookEx(g_mouseHook, nCode, wParam, lParam);
    // Clicking may move focus into (or out of) a password field.
    if (wParam == WM_LBUTTONUP)
        Security::RequestFocusCheck();

    if (!Config::EnableSwitcher.load())
        return CallNextHookEx(g_mouseHook, nCode, wParam, lParam);

    if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN) {
        // Click anywhere = new typing session.
        // HandleFocusChange checks for window/tab change, restores
        // saved language if needed, clears cache, and enables SEARCH.
        // forceSearch=true because user clicked — allow fresh detection.
        HandleFocusChange(true);
    }

    return CallNextHookEx(g_mouseHook, nCode, wParam, lParam);
}

// ============================================================
// On/off options shared by the tray menu and the flyout's Settings page
// ============================================================
static const wchar_t kGroupGeneral[] = L"GENERAL";
static const wchar_t kGroupDiag[]    = L"DIAGNOSTICS";
static const wchar_t kGroupPrivacy[] = L"PRIVACY & SECURITY";

static void SetStartWithWindows(bool on, HWND owner) {
    Security::StartWithWindows.store(on);
    Security::AutostartAsked.store(true);
    Security::SaveSettings();
    if (!Security::SyncAutostart()) {
        MessageBoxW(owner,
            L"Could not change the Windows startup entry (registry write failed).",
            L"Keyboard Switcher", MB_OK | MB_ICONWARNING);
    }
    Dbg("AUTOSTART: %s", on ? "on" : "off");
}

static void SetDebugLog(bool on) {
    DbgSetEnabled(on);
    Security::DebugLogOnStartup.store(g_debugLogEnabled);   // remembered across restarts
    Security::SaveSettings();
    if (g_debugLogEnabled) {
        Dbg("=== Debug logging enabled (v%s) ===",
            std::string(Config::VERSION, Config::VERSION + wcslen(Config::VERSION)).c_str());
        DbgPrivacyFlags();
    }
}

static void RegisterOptions() {
    using Opt = SettingsFlyout::Option;
    auto switcherOn = [] { return Config::EnableSwitcher.load(); };
    std::vector<Opt> o;
    o.push_back({ID_TRAY_ENABLE_SWITCHER, kGroupGeneral, L"Enable Switcher",
        L"Watch what you type and fix words typed in the wrong keyboard layout. "
        L"Off: the app stays in the tray and does nothing.",
        [] { return Config::EnableSwitcher.load(); },
        [](bool v, HWND) { Config::EnableSwitcher.store(v); }, nullptr});
    o.push_back({ID_TRAY_START_WINDOWS, kGroupGeneral, L"Start with Windows",
        L"Start Keyboard Switcher automatically when you sign in to Windows.",
        [] { return Security::StartWithWindows.load(); },
        [](bool v, HWND owner) { SetStartWithWindows(v, owner); }, nullptr});
    o.push_back({ID_TRAY_SAVE_WINDOW, kGroupGeneral, L"Save window state",
        L"Remember the keyboard language of each window and switch back to it "
        L"when you return to that window.",
        [] { return Config::SaveWindowState.load(); },
        [](bool v, HWND) { Config::SaveWindowState.store(v); }, switcherOn});
    o.push_back({ID_TRAY_TYPO_RESILIENCE, kGroupGeneral, L"Typo Resilience",
        L"Still catch a wrong-layout word that contains a typo, and wait for a steady "
        L"result before switching.",
        [] { return Config::EnableTypoResilience; },
        [](bool v, HWND) { Config::EnableTypoResilience = v; }, switcherOn});
    o.push_back({ID_TRAY_DEBUG_LOG, kGroupDiag, L"Debug Log",
        L"Write a detailed technical log (ks_debug.log) to help find problems. "
        L"Stays on after a restart until you turn it off.",
        [] { return g_debugLogEnabled; },
        [](bool v, HWND) { SetDebugLog(v); }, nullptr});
    o.push_back({ID_TRAY_COLLECT_FEEDBACK, kGroupDiag, L"Collect Feedback",
        L"Record which corrections you kept or undid (feedback.jsonl), "
        L"used to tune detection.",
        [] { return Feedback::LoggingEnabled.load(); },
        [](bool v, HWND) {
            Feedback::SetLoggingEnabled(v);
            Security::CollectFeedback.store(Feedback::LoggingEnabled.load());
            Security::SaveSettings();
        }, nullptr});
    o.push_back({ID_TRAY_PROTECT_SECURE, kGroupPrivacy, L"Ignore password fields",
        L"Never read keystrokes while a password field has focus. Recommended.",
        [] { return Security::ProtectSecureFields.load(); },
        [](bool v, HWND owner) {
            if (!v && MessageBoxW(owner,
                    L"Turn off password-field protection?\n\n"
                    L"Keystrokes typed into password fields will then be "
                    L"analysed (in memory) like any other text.",
                    L"Keyboard Switcher",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
                return;
            Security::ProtectSecureFields.store(v);
            Security::RequestFocusCheck();
            Security::SaveSettings();
        }, nullptr});
    o.push_back({ID_TRAY_REDACT_DEBUG, kGroupPrivacy, L"Hide typed text in debug log",
        L"The debug log shows only word lengths, not what you typed. "
        L"Turn off only to debug detection.",
        [] { return Security::RedactDebugLog.load(); },
        [](bool v, HWND) { Security::RedactDebugLog.store(v); Security::SaveSettings(); }, nullptr});
    o.push_back({ID_TRAY_STARTUP_UPDATE, kGroupPrivacy, L"Check for updates on startup",
        L"A few seconds after start, quietly check GitHub for a newer version.",
        [] { return Security::CheckUpdatesOnStartup.load(); },
        [](bool v, HWND) { Security::CheckUpdatesOnStartup.store(v); Security::SaveSettings(); },
        nullptr});
    SettingsFlyout::SetOptions(std::move(o));
    SettingsFlyout::SetOpenDataFolder([] {
        std::wstring dir = Feedback::GetDataDir();
        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    });
}

static void AppendOption(HMENU m, const SettingsFlyout::Option& o) {
    UINT f = MF_STRING | (o.get() ? MF_CHECKED : MF_UNCHECKED);
    if (o.enabled && !o.enabled()) f |= MF_GRAYED;
    AppendMenuW(m, f, o.id, o.title);
}

// First launch: ask once whether to start with Windows.
static void AskAutostart() {
    if (Security::AutostartAsked.load()) return;
    int r = MessageBoxW(nullptr,
        L"Start Keyboard Switcher automatically when Windows starts?\n\n"
        L"You can change this any time: right-click the tray icon > Start with Windows, "
        L"or left-click it and open Settings (gear icon).",
        L"Keyboard Switcher",
        MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND | MB_TOPMOST);
    SetStartWithWindows(r == IDYES, nullptr);
}

// ============================================================
// Hidden window procedure (tray icon messages + context menu)
// ============================================================
static LRESULT CALLBACK HiddenWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_TRAYICON:
        // Left-click: toggle confidence flyout
        if (lParam == WM_LBUTTONUP) {
            SettingsFlyout::Toggle(hwnd);
        }
        // Right-click: context menu
        else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
            POINT pt;
            GetCursorPos(&pt);
            SetForegroundWindow(hwnd);

            HMENU hMenu = CreatePopupMenu();
            if (hMenu) {
                // Privacy & Security options go in a submenu (secure
                // defaults; power users can relax them here, in the
                // flyout's Settings page or in settings.json).
                HMENU hSec = CreatePopupMenu();
                for (const auto& o : SettingsFlyout::Options()) {
                    if (o.group == kGroupPrivacy) { if (hSec) AppendOption(hSec, o); }
                    else AppendOption(hMenu, o);
                }
                if (hSec) AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)hSec, L"Privacy && Security");
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_SETTINGS, L"Settings\x2026");

                AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_OPEN_FEEDBACK,
                    L"Open Feedback Folder\x2026");
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_RESET_LEARNING,
                    L"Reset Learned Exceptions");
                AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_CHECK_UPDATE, L"Check for Updates\x2026");
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_ABOUT, L"About");
                AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT, L"Exit");

                TrackPopupMenu(hMenu, TPM_BOTTOMALIGN | TPM_LEFTALIGN,
                               pt.x, pt.y, 0, hwnd, nullptr);
                DestroyMenu(hMenu);
            }
        }
        return 0;

    case WM_COMMAND:
        for (const auto& o : SettingsFlyout::Options()) {
            if (o.id == LOWORD(wParam)) { o.set(!o.get(), nullptr); return 0; }
        }
        switch (LOWORD(wParam)) {
        case ID_TRAY_SETTINGS:
            SettingsFlyout::Show(hwnd, SettingsFlyout::Page::Settings);
            break;
        case ID_TRAY_ABOUT:
            MessageBoxW(nullptr,
                L"Auto-detects En/He/Ru and corrects layout.\n\n"
                L"Esc \x2014 undo last correction\n"
                L"Left-click tray \x2014 detection settings\n"
                L"  (per-direction min chars & confidence)\n"
                L"Right-click tray \x2014 general options\n"
                L"Gear in the flyout \x2014 settings with explanations\n\n"
                L"\x00A9 2025-2026 Alpha-Numerical",
                (std::wstring(L"Keyboard Switcher v") + Config::VERSION).c_str(),
                MB_OK | MB_ICONINFORMATION);
            break;
        case ID_TRAY_CHECK_UPDATE:
            CheckForUpdatesAsync(true);
            break;
        case ID_TRAY_OPEN_FEEDBACK: {
            std::wstring dir = Feedback::GetDataDir();
            ShellExecuteW(nullptr, L"open", dir.c_str(),
                          nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        case ID_TRAY_RESET_LEARNING:
            if (MessageBoxW(nullptr,
                    L"Reset all learned confidence thresholds and delete "
                    L"the feedback log?\n\nThis cannot be undone.",
                    L"Keyboard Switcher",
                    MB_YESNO | MB_ICONQUESTION) == IDYES) {
                Feedback::ResetAll();
            }
            break;
        case ID_TRAY_EXIT:
            g_trayIcon.Remove();
            PostQuitMessage(0);
            break;
        }
        return 0;

    case WM_DESTROY:
        g_trayIcon.Remove();
        PostQuitMessage(0);
        return 0;

    case WM_UPDATE_CHECK_RESULT:
        HandleUpdateCheckResult();
        return 0;

    case WM_ASK_AUTOSTART:
        AskAutostart();
        return 0;

    case WM_SECURE_CHECK_DONE:
        // Posted only on transitions; never includes field contents.
        Dbg("SECURE-FIELD: %s", wParam ? "ON" : "OFF");
        return 0;

    case WM_UPDATE_DOWNLOAD_DONE:
        HandleUpdateDownloadDone();
        return 0;

    case WM_TIMER:
        LangAvail::Refresh();
        // Periodic cleanup of closed windows from the tracker
        if (g_windows) {
            g_windows->Cleanup();
        }
        // Dump skip-reason guard counters to the debug log
        // (only when a counter moved: an idle minute used to add a line,
        //  ~half of ks_debug.log, pushing history out within a day)
        if (g_debugLogEnabled) {
            static std::string lastSummary;
            std::string summary = Config::Guards.Summary();
            if (summary != lastSummary) {
                Dbg("GUARD-STATS: %s", summary.c_str());
                lastSummary = summary;
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================================================
// WinMain - application entry point
// ============================================================
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR lpCmdLine, int) {
    // ---- Initialize debug log ----
    DbgInit();
    // "--debug-log" enables the debug log from startup (developers / bug reports)
    {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        for (int i = 1; argv && i < argc; ++i)
            if (wcscmp(argv[i], L"--debug-log") == 0) DbgSetEnabled(true);
        if (argv) LocalFree(argv);
    }
    Dbg("=== KeyboardSwitcher started ===");

    // ---- Common controls (tooltips in the settings flyout) ----
    INITCOMMONCONTROLSEX icex = { sizeof(icex), ICC_BAR_CLASSES | ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icex);

    // ---- Developer / CI: render or show the settings flyout and exit ----
    //   --render-flyout <out.bmp> [--theme dark] [--scale 1.5] [--assume-installed en,he]
    //   --flyout-demo [--assume-installed en,he]
    // Runs before the single-instance guard and never persists changes.
    if (lpCmdLine && (strstr(lpCmdLine, "--render-flyout") || strstr(lpCmdLine, "--flyout-demo"))) {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        std::wstring out;
        bool dark = false, demo = false;
        auto page = SettingsFlyout::Page::Detection;
        float scale = 1.0f;
        RegisterOptions();
        for (int i = 1; argv && i < argc; ++i) {
            std::wstring a = argv[i];
            std::wstring next = (i + 1 < argc) ? argv[i + 1] : L"";
            if (a == L"--render-flyout") { out = next; ++i; }
            else if (a == L"--flyout-demo") demo = true;
            else if (a == L"--theme") { dark = (next == L"dark"); ++i; }
            else if (a == L"--page") {
                if (next == L"settings") page = SettingsFlyout::Page::Settings;
                ++i;
            }
            else if (a == L"--scale") { scale = static_cast<float>(_wtof(next.c_str())); ++i; }
            else if (a == L"--assume-installed") {
                unsigned mask = 0;
                for (int l = 0; l < LangAvail::kNumLangs; ++l) {
                    std::wstring code(LangAvail::kLangs[l], LangAvail::kLangs[l] + 2);
                    if (next.find(code) != std::wstring::npos) mask |= 1u << l;
                }
                LangAvail::OverrideInstalled(mask);
                ++i;
            }
        }
        if (argv) LocalFree(argv);
        if (scale < 0.5f || scale > 4.0f) scale = 1.0f;
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        Feedback::Init();          // read-only here: shows the user's base floors
        SettingsFlyout::SyncGlobalEarlyOut();
        if (demo) { SettingsFlyout::RunDemo(); return 0; }
        return (!out.empty() && SettingsFlyout::RenderToBitmapFile(out, dark, scale, page)) ? 0 : 1;
    }

    // COM (apartment-threaded) for MSAA password-field detection
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // ---- Single-instance guard (named mutex) ----
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Global\\KeyboardSwitcher_SingleInstance");
    if (hMutex == nullptr || GetLastError() == ERROR_ALREADY_EXISTS) {
        // Another instance is already running — exit silently
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    // Get executable directory for locating data files
    std::wstring exeDir = GetExeDirectory();
    std::wstring modelPath = exeDir + L"\\lang_model.onnx";
    std::wstring dictPath  = exeDir + L"\\dictionary.json";

    // Load the ONNX model
    auto detector = std::make_unique<LanguageDetector>();
    if (!detector->Load(modelPath, dictPath)) {
        MessageBoxW(nullptr,
            L"Failed to load language model or dictionary.\n"
            L"Make sure lang_model.onnx and dictionary.json are next to the exe.",
            L"Keyboard Switcher - Error", MB_ICONERROR);
        return 1;
    }
    g_detector = detector.get();

    // Load the lexical triage dictionaries (hybrid pipeline). Non-fatal:
    // without them the app simply runs the pure-LSTM pipeline.
    {
        std::wstring triagePath = exeDir + L"\\triage_lexicons.bin";
        if (LexicalTriage::Initialize(triagePath)) {
            Dbg("Lexical triage loaded (triage_lexicons.bin)");
        } else {
            Dbg("Lexical triage NOT loaded - running pure-LSTM pipeline");
        }
    }

    // Sync the global early-out gate to the smallest per-pair EarlyMin so
    // that low-min pairs (en→he / ru→he = 3) can fire at 3 alpha chars on
    // a fresh launch — not only after the settings flyout is applied.
    SettingsFlyout::SyncGlobalEarlyOut();

    // Initialize the window tracker (no default language — each window
    // is unvisited until the user first interacts with it)
    auto windowTracker = std::make_unique<WindowTracker>();
    g_windows = windowTracker.get();
    std::string initialLang = GetCurrentKeyboardLayout();
    Config::LastSetting = initialLang;

    // Initialize feedback logger (loads persisted thresholds & preferences)
    Feedback::Init();

    // Privacy / security settings (settings.json; secure defaults)
    Security::LoadSettings();

    // Diagnostics remembered in settings.json (user_prefs.json is reset on
    // every version change, so it cannot hold these).  Starting with
    // --debug-log, or an existing user_prefs.json opt-in, is remembered too;
    // turning either off in the tray menu saves "off".
    {
        bool changed = false;
        // One-shot request from the installer's finish page (HKCU value,
        // deleted after reading).
        DWORD fromInstaller = 0, sz = sizeof(fromInstaller);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\KeyboardSwitcher", L"EnableDebugLog",
                         RRF_RT_REG_DWORD, nullptr, &fromInstaller, &sz) == ERROR_SUCCESS) {
            RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\KeyboardSwitcher", L"EnableDebugLog");
            if (fromInstaller) {
                Security::DebugLogOnStartup.store(true);
                changed = true;
            }
        }
        if (g_debugLogEnabled && !Security::DebugLogOnStartup.load()) {
            Security::DebugLogOnStartup.store(true); changed = true;
        }
        if (Feedback::LoggingEnabled.load() && !Security::CollectFeedback.load()) {
            Security::CollectFeedback.store(true); changed = true;
        }
        if (changed) Security::SaveSettings();
        if (Security::DebugLogOnStartup.load() && !g_debugLogEnabled) {
            DbgSetEnabled(true);
            Dbg("=== Debug logging enabled from settings.json ===");
        }
        DbgPrivacyFlags();
        if (Security::CollectFeedback.load())
            Feedback::LoggingEnabled.store(true);
    }

    // Start with Windows: re-write the Run value from settings.json on
    // every launch (an update's uninstall step removes it; the exe path
    // may have changed).  Only when on: "off" never touches the registry.
    if (Security::StartWithWindows.load()) Security::SyncAutostart();
    RegisterOptions();

    // Seed focus-tracking globals so the first keystroke doesn't
    // trigger a spurious HandleFocusChange.
    g_lastForegroundHwnd = GetForegroundWindow();
    g_lastContextHash = g_lastForegroundHwnd
                        ? GetWindowContextHash(g_lastForegroundHwnd)
                        : 0;

    // Register hidden window class
    const wchar_t CLASS_NAME[] = L"KeyboardSwitcherHiddenWindow";
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HiddenWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = CLASS_NAME;
    RegisterClassExW(&wc);

    // Create hidden message-only window for tray messages
    g_hwndHidden = CreateWindowExW(0, CLASS_NAME, L"Keyboard Switcher",
                                   0, 0, 0, 0, 0,
                                   HWND_MESSAGE, nullptr, hInstance, nullptr);
    if (!g_hwndHidden) {
        MessageBoxW(nullptr, L"Failed to create message window.", L"Error", MB_ICONERROR);
        return 1;
    }

    // Create system tray icon
    HICON hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_KEYBOARD_ICON));
    if (!hIcon) {
        hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    }

    // Create LED overlay icons for detection state indication
    g_baseIcon  = hIcon;
    g_iconRed   = CreateLedIcon(hIcon, RGB(220, 40, 40));    // undetected
    g_iconGreen = CreateLedIcon(hIcon, RGB(40, 200, 40));    // detected

    // SEARCH starts as false → green LED (idle / confirmed)
    g_trayIcon.Create(g_hwndHidden, g_iconGreen ? g_iconGreen : hIcon);
    UpdateTrayTooltip();

    // Periodic cleanup of stale window entries (every 60 seconds)
    SetTimer(g_hwndHidden, 1, 60000, nullptr);

    // Install low-level keyboard and mouse hooks
    g_keyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, hInstance, 0);
    g_mouseHook    = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, hInstance, 0);

    if (!g_keyboardHook || !g_mouseHook) {
        MessageBoxW(nullptr, L"Failed to install keyboard/mouse hooks.",
                    L"Error", MB_ICONERROR);
        g_trayIcon.Remove();
        return 1;
    }

    // Install WinEvent hook for foreground-window changes.
    // Covers Alt+Tab, Win+Tab, taskbar clicks, Alt+F4 exposing the
    // next window, virtual-desktop switches, etc.
    // WINEVENT_OUTOFCONTEXT → callback is delivered via the message pump
    //                         on this thread — no cross-thread issues.
    // WINEVENT_SKIPOWNPROCESS → ignore focus changes to our own windows
    //                           (tray menu, confidence flyout).
    g_winEventHook = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
        nullptr, WinEventProc, 0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    // Focus changes inside windows (e.g. tabbing into a password box)
    // drive the secure-field guard.
    g_focusEventHook = SetWinEventHook(
        EVENT_OBJECT_FOCUS, EVENT_OBJECT_FOCUS,
        nullptr, WinEventProc, 0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    Security::StartFocusWorker(g_hwndHidden, WM_SECURE_CHECK_DONE);
    Security::RequestFocusCheck();

    // Check for updates in the background (3-second delay so the app
    // starts up smoothly; silent if already on the latest version).
    if (Security::CheckUpdatesOnStartup.load())
        CheckForUpdatesAsync(false, 3);

    // First launch: one-time "start with Windows?" question (posted so it
    // runs from the message loop, after the hooks are live).
    if (!Security::AutostartAsked.load())
        PostMessageW(g_hwndHidden, WM_ASK_AUTOSTART, 0, 0);

    // Message loop (required for low-level hooks to work)
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // Cleanup
    if (g_winEventHook) UnhookWinEvent(g_winEventHook);
    if (g_focusEventHook) UnhookWinEvent(g_focusEventHook);
    Security::StopFocusWorker();
    CoUninitialize();
    if (g_keyboardHook) UnhookWindowsHookEx(g_keyboardHook);
    if (g_mouseHook)    UnhookWindowsHookEx(g_mouseHook);
    if (g_iconRed)   DestroyIcon(g_iconRed);
    if (g_iconGreen) DestroyIcon(g_iconGreen);
    g_detector = nullptr;
    g_windows  = nullptr;

    // Release single-instance mutex
    if (hMutex) {
        ReleaseMutex(hMutex);
        CloseHandle(hMutex);
    }

    return static_cast<int>(msg.wParam);
}

