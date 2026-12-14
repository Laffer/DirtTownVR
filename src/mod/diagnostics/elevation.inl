// diagnostics/elevation.inl - administrator and compatibility checks.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// Elevation check: -1 unknown, 0 normal, 1 elevated. A process we cannot even open from a normal one is elevated
// (access denied).
static int dgElevation(HANDLE proc, bool *denied) {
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

// Windows compatibility settings of the game's exe (right-click > Properties > Compatibility): "Run this program as an
// administrator" and "Disable fullscreen optimizations" live in the AppCompatFlags\Layers registry key, under the exe's
// full path.
static void logCompat() {
    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    char nm[MAX_PATH * 3] = {0};
    WideCharToMultiByte(CP_UTF8, 0, exe, -1, nm, sizeof nm, nullptr, nullptr);
    bool any = false;

    const struct {
        HKEY root;
        const char *label;
    } roots[2] = {{HKEY_CURRENT_USER, "this user"}, {HKEY_LOCAL_MACHINE, "all users"}};

    for (int i = 0; i < 2; i++) {
        wchar_t val[512] = {0};
        DWORD sz = sizeof val;
        if (RegGetValueW(roots[i].root, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers", exe,
                         RRF_RT_REG_SZ, nullptr, val, &sz) != ERROR_SUCCESS) {
            continue;
        }
        any = true;
        std::wstring v(val);
        for (auto &c : v) {
            c = static_cast<wchar_t>(towupper(c));
        }
        char vv[512];
        WideCharToMultiByte(CP_UTF8, 0, val, -1, vv, sizeof vv, nullptr, nullptr);
        logf("compatibility settings (%s) for %s: \"%s\"", roots[i].label, nm, vv);
        logf("  run as administrator: %s",
             v.find(L"RUNASADMIN") != std::wstring::npos ? "YES (set in the exe's Compatibility tab)" : "no");
        logf("  fullscreen optimizations: %s",
             v.find(L"DISABLEDXMAXIMIZEDWINDOWEDMODE") != std::wstring::npos ? "DISABLED" : "enabled");
    }
    if (!any) {
        logf(
            "compatibility settings for %s: none (not forced to run as administrator, fullscreen optimizations enabled)",
            nm);
    }
}

// Writes to vrprobe.log whether the game, Steam and SteamVR run as administrator. A mix (for example an elevated game
// with a normal SteamVR, or the reverse) can stop an app from connecting to SteamVR properly.
static void logElevation(const char *when) {
    bool d = false;
    const int me = dgElevation(GetCurrentProcess(), &d);
    logf("elevation (%s): game process %s", when, me == 1 ? "RUNS AS ADMINISTRATOR" : (me == 0 ? "normal" : "unknown"));
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return;
    }
    static const char *names[] = {"steam.exe",     "steamwebhelper.exe", "vrserver.exe",  "vrcompositor.exe",
                                  "vrmonitor.exe", "vrdashboard.exe",    "vrstartup.exe", "DirtTown vr launcher.exe"};
    int others[3] = {0, 0, 0};  // count of normal / elevated / unknown among the ones found
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof pe;
    bool seen[8] = {false, false, false, false, false, false, false, false};
    for (BOOL ok = Process32FirstW(snap, &pe); ok != 0; ok = Process32NextW(snap, &pe)) {
        for (int i = 0; i < 8; i++) {
            char nm[64];
            WideCharToMultiByte(CP_UTF8, 0, pe.szExeFile, -1, nm, sizeof nm, nullptr, nullptr);
            if (_stricmp(nm, names[i]) != 0 || seen[i]) {
                continue;
            }
            seen[i] = true;
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            bool denied = false;
            int el = -1;
            if (h) {
                el = dgElevation(h, &denied);
                CloseHandle(h);
            } else if (GetLastError() == ERROR_ACCESS_DENIED) {
                denied = true;
            }
            if (el < 0 && denied && me == 0) {
                el = 1;  // a normal process cannot open an elevated one
            }
            logf("  %s (pid %lu): %s", names[i], static_cast<unsigned long>(pe.th32ProcessID),
                 el == 1 ? "ADMINISTRATOR" : (el == 0 ? "normal" : "unknown"));
            others[el == 1 ? 1 : (el == 0 ? 0 : 2)]++;
        }
    }
    CloseHandle(snap);
    if (me >= 0 && ((me == 1 && others[0] > 0) || (me == 0 && others[1] > 0))) {
        logf(
            "  WARNING: elevation levels differ between the game and Steam / SteamVR. Run all of them the same way (normally none as administrator).");
    }
}
