// helpers.cpp - small file, text and path helpers, the launcher's own ini, and the elevation / compatibility checks.
// Part of the launcher; state and helpers shared between its files are declared in launcher_internal.h.
#include "launcher_internal.h"

// ---------------------------------------------------------------- small helpers
bool fileExists(const std::wstring &p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && ((a & FILE_ATTRIBUTE_DIRECTORY) == 0u);
}

bool dirExists(const std::wstring &p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && ((a & FILE_ATTRIBUTE_DIRECTORY) != 0u);
}

std::wstring slash(std::wstring p) {
    if (!p.empty() && p.back() != L'\\' && p.back() != L'/') {
        p += L'\\';
    }
    return p;
}

long long fileSize(const std::wstring &p) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d) == 0) {
        return -1;
    }
    return (static_cast<long long>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
}

std::string narrow(const std::wstring &w) {
    if (w.empty()) {
        return std::string();
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring widen(const std::string &s) {
    if (s.empty()) {
        return std::wstring();
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::wstring lower(std::wstring s) {
    for (auto &c : s) {
        c = static_cast<wchar_t>(towlower(c));
    }
    return s;
}

#ifdef DT_FLAT
std::wstring launcherIni() {
    return g_exeDir + L"DirtTownSimHubFFB.ini";
}
#else
std::wstring launcherIni() {
    return g_exeDir + L"DirtTownVR.ini";
}
#endif
// Elevation check: -1 unknown, 0 normal, 1 elevated. A process we cannot even open from a normal one is elevated
// (access denied).
static int lcElevation(HANDLE proc, bool *denied) {
    if (denied) {
        *denied = false;
    }
    HANDLE tok = nullptr;
    if (OpenProcessToken(proc, TOKEN_QUERY, &tok) == 0) {
        if (denied && GetLastError() == ERROR_ACCESS_DENIED) {
            *denied = true;
        }
        return -1;
    }
    TOKEN_ELEVATION te{};
    DWORD n = 0;
    const int r =
        (GetTokenInformation(tok, TokenElevation, &te, sizeof te, &n) != 0) ? ((te.TokenIsElevated != 0u) ? 1 : 0) : -1;
    CloseHandle(tok);
    return r;
}

static std::wstring compatReport(const std::wstring &exe) {
    std::wstring t;
    bool any = false;

    const struct {
        HKEY root;
        const wchar_t *label;
    } roots[2] = {{HKEY_CURRENT_USER, L"this user"}, {HKEY_LOCAL_MACHINE, L"all users"}};

    for (int i = 0; i < 2; i++) {
        wchar_t val[512] = {0};
        DWORD sz = sizeof val;
        if (RegGetValueW(roots[i].root, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers",
                         exe.c_str(), RRF_RT_REG_SZ, nullptr, val, &sz) != ERROR_SUCCESS) {
            continue;
        }
        any = true;
        std::wstring v(val);
        for (size_t k = 0; k < v.size(); k++) {
            v[k] = static_cast<wchar_t>(towupper(v[k]));
        }
        t += std::wstring(L"Compatibility settings (") + roots[i].label + L"): " + val + L"\r\n";
        t += std::wstring(L"  run as administrator: ") +
             (v.find(L"RUNASADMIN") != std::wstring::npos ? L"YES" : L"no") + L"\r\n";
        t += std::wstring(L"  fullscreen optimizations: ") +
             (v.find(L"DISABLEDXMAXIMIZEDWINDOWEDMODE") != std::wstring::npos ? L"DISABLED" : L"enabled") + L"\r\n";
    }
    if (!any) {
        t += L"Compatibility settings: none (not forced to run as administrator, fullscreen optimizations enabled)\r\n";
    }
    return t;
}

std::wstring elevationReport() {
    std::wstring t;
    bool d = false;
    const int me = lcElevation(GetCurrentProcess(), &d);
    t += std::wstring(L"Launcher: ") + (me == 1 ? L"RUNS AS ADMINISTRATOR" : (me == 0 ? L"normal" : L"unknown")) +
         L"\r\n";
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return t;
    }
    static const wchar_t *names[] = {L"steam.exe", L"vrserver.exe", L"vrcompositor.exe", L"vrmonitor.exe",
                                     L"dirttown.exe"};
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof pe;
    bool seen[5] = {false, false, false, false, false};
    int elev = 0;
    int norm = 0;
    for (BOOL ok = Process32FirstW(snap, &pe); ok != 0; ok = Process32NextW(snap, &pe)) {
        for (int i = 0; i < 5; i++) {
            if (_wcsicmp(pe.szExeFile, names[i]) != 0 || seen[i]) {
                continue;
            }
            seen[i] = true;
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            bool denied = false;
            int el = -1;
            if (h) {
                el = lcElevation(h, &denied);
                CloseHandle(h);
            } else if (GetLastError() == ERROR_ACCESS_DENIED) {
                denied = true;
            }
            if (el < 0 && denied && me == 0) {
                el = 1;
            }
            t += std::wstring(names[i]) + L": " + (el == 1 ? L"ADMINISTRATOR" : (el == 0 ? L"normal" : L"unknown")) +
                 L"\r\n";
            if (el == 1) {
                elev++;
            } else if (el == 0) {
                norm++;
            }
        }
    }
    CloseHandle(snap);
    if (!g_gameDir.empty()) {
        t += L"dirttown.exe " + compatReport(g_gameDir + L"dirttown.exe");
    }
    if ((me == 1 && norm > 0) || (me == 0 && elev > 0)) {
        t +=
            L"WARNING: elevation levels differ between the launcher and Steam / SteamVR / the game. Run them all the same way (normally none as administrator).\r\n";
    }
    return t;
}

std::wstring workDir() {
    return g_modDir.empty() ? g_pkgDir : g_modDir;
}  // folder of vrprobe.ini

std::wstring modIni() {
    return workDir() + L"vrprobe.ini";
}
