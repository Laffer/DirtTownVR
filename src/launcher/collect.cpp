// collect.cpp - collecting the logs and settings into a zip on the desktop.
// Part of the launcher; state and helpers shared between its files are declared in launcher_internal.h.
#include "launcher_internal.h"

// Collect everything needed to diagnose a problem into one zip on the desktop: the mod's log, trace and settings,
// SteamVR's compositor and server logs, and a small info file.
static bool runHidden(const std::wstring &cmd, DWORD waitMs) {
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::wstring c = cmd;
    if (CreateProcessW(nullptr, &c[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) == 0) {
        return false;
    }
    const DWORD w = WaitForSingleObject(pi.hProcess, waitMs);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return w == WAIT_OBJECT_0 && code == 0;
}

void doCollect() {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring dir = slash(tmp) + L"DirtTownVR_logs_" + std::to_wstring(GetTickCount64()) + L"\\";
    if (CreateDirectoryW(dir.c_str(), nullptr) == 0) {
        setStatus(L"Could not create a temporary folder.", true);
        return;
    }
    std::vector<std::wstring> names;
    auto const add = [&](const std::wstring &src, const std::wstring &name) {
        if (fileExists(src) && copyFile(src, dir + name)) {
            names.push_back(name);
        }
    };
    const std::wstring wd = workDir();
    add(wd + L"vrprobe.log", L"vrprobe.log");
    add(wd + L"vrprobe_couple_trace.csv", L"vrprobe_couple_trace.csv");
    add(wd + L"vrprobe_perf.csv", L"vrprobe_perf.csv");
    add(wd + L"vrprobe.ini", L"vrprobe.ini");
    {  // image dumps made with Shift + the key left of 1 (newest 12 files)
        std::vector<std::wstring> dumps;
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW((wd + L"vrprobe_dump_*").c_str(), &fd);
        if (fh != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
                    dumps.push_back(fd.cFileName);
                }
            } while (FindNextFileW(fh, &fd) != 0);
            FindClose(fh);
        }
        for (size_t i = 1; i < dumps.size(); i++) {  // names start with a timestamp, so sorting by name = oldest first
            for (size_t j = i; j > 0 && dumps[j] < dumps[j - 1]; j--) {
                dumps[j].swap(dumps[j - 1]);
            }
        }
        const size_t from = dumps.size() > 12 ? dumps.size() - 12 : 0;
        for (size_t i = from; i < dumps.size(); i++) {
            add(wd + dumps[i], dumps[i]);
        }
    }
    std::wstring steamLogs;
    for (auto const &l : g_libs) {
        if (dirExists(l + L"logs")) {
            steamLogs = l + L"logs\\";
            break;
        }
    }
    if (!steamLogs.empty()) {
        add(steamLogs + L"vrcompositor.txt", L"vrcompositor.txt");
        add(steamLogs + L"vrserver.txt", L"vrserver.txt");
    }
    {  // info file
        std::wstring rt;
        regString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime", KEY_WOW64_64KEY, rt);
        std::wstring t = L"Dirt Town VR launcher " LAUNCHER_VERSION L"\r\n";
        t += L"Game folder: " + g_gameDir + L"\r\nMod folder: " + g_modDir + L"\r\n";
        t += L"Active OpenXR runtime (system): " + rt + L"\r\n";
        t += L"\r\nElevation (administrator) check:\r\n" + elevationReport() + L"\r\n";
        t += L"Force SteamVR OpenXR at launch: " + std::wstring(g_forceXr ? L"on" : L"off") +
             L"\r\nSteamVR OpenXR file: " + g_steamXr + L"\r\n";
        {  // registered OpenXR API layers

            const struct {
                HKEY root;
                const wchar_t *rn;
                const wchar_t *sub;
            } lk[] = {{HKEY_LOCAL_MACHINE, L"HKLM implicit", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit"},
                      {HKEY_LOCAL_MACHINE, L"HKLM explicit", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Explicit"},
                      {HKEY_CURRENT_USER, L"HKCU implicit", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit"},
                      {HKEY_CURRENT_USER, L"HKCU explicit", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Explicit"}};

            bool any = false;
            for (auto &k : lk) {
                HKEY h = nullptr;
                if (RegOpenKeyExW(k.root, k.sub, 0, KEY_READ | KEY_WOW64_64KEY, &h) != ERROR_SUCCESS) {
                    continue;
                }
                for (DWORD i = 0;; i++) {
                    wchar_t nm[1024];
                    DWORD nlen = 1024;
                    DWORD type = 0;
                    DWORD data = 0;
                    DWORD dlen = sizeof data;
                    if (RegEnumValueW(h, i, nm, &nlen, nullptr, &type, reinterpret_cast<LPBYTE>(&data), &dlen) !=
                        ERROR_SUCCESS) {
                        break;
                    }
                    t += L"OpenXR API layer (" + std::wstring(k.rn) + L"): " + nm +
                         ((type == REG_DWORD && data != 0) ? L" [disabled]" : L" [enabled]") + L"\r\n";
                    any = true;
                }
                RegCloseKey(h);
            }
            if (!any) {
                t += L"OpenXR API layers registered: none\r\n";
            }
        }
        t += L"OpenVR backend (vrprobe.ini): " + std::wstring(g_useOvr ? L"on" : L"off (OpenXR)") + L"\r\n";
        t += L"Match headset projection (vrprobe.ini): " + std::wstring(g_matchFov ? L"on" : L"off") + L"\r\n";
        t += L"Diagnostics (vrprobe.ini): " + std::wstring(g_diagOff ? L"off" : L"on") + L"\r\n";
        t += L"Force feedback (vrprobe.ini): " + std::wstring(g_ffbOn ? L"on" : L"off") + L", wheel strength " +
             std::to_wstring(g_ffbStr) + L" %, joystick strength " + std::to_wstring(g_ffbStr2) + L" %, wheel " +
             (g_ffbWheel.empty() ? L"auto" : g_ffbWheel) + L", joystick " +
             (g_ffbStick.empty() ? L"auto" : g_ffbStick) + L"\r\n";
        t += L"SteamVR running: " + std::wstring(processRunning(L"vrserver.exe") ? L"yes" : L"no") + L"\r\n";
        t += L"Game running: " + std::wstring(processRunning(L"dirttown.exe") ? L"yes" : L"no") + L"\r\n";
        t += L"Steam logs folder: " + steamLogs + L"\r\n";
        t += L"Files collected:";
        for (auto const &n : names) {
            t += L" " + n;
        }
        t += L"\r\n";
        const std::string u = narrow(t);
        FILE *f = _wfopen((dir + L"info.txt").c_str(), L"wb");
        if (f) {
            fwrite(u.data(), 1, u.size(), f);
            fclose(f);
            names.push_back(L"info.txt");
        }
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t desk[MAX_PATH] = L"";
    SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, desk);
    wchar_t zn[64];
    swprintf(zn, 64, L"DirtTownVR-logs-%04d%02d%02d-%02d%02d%02d.zip", st.wYear, st.wMonth, st.wDay, st.wHour,
             st.wMinute, st.wSecond);
    const std::wstring zip = ((desk[0] != 0u) ? slash(desk) : g_exeDir) + zn;
    bool ok = false;
    if (names.size() > 1) {
        std::wstring files;
        for (auto const &n : names) {
            files += L" \"" + n + L"\"";
        }
        ok = runHidden(L"tar.exe -a -c -f \"" + zip + L"\" -C \"" + dir.substr(0, dir.size() - 1) + L"\"" + files,
                       30000);
        if (!ok) {
            std::wstring paths;
            for (auto const &n : names) {
                if (!paths.empty()) {
                    paths += L',';
                }
                paths += L'\'';
                paths += dir;
                paths += n;
                paths += L'\'';
            }
            ok = runHidden(
                L"powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \"Compress-Archive -Force -Path " + paths +
                    L" -DestinationPath '" + zip + L"'\"",
                60000);
        }
    }
    for (auto const &n : names) {
        DeleteFileW((dir + n).c_str());
    }
    RemoveDirectoryW(dir.c_str());
    if (ok && fileExists(zip)) {
        std::wstring got;
        for (auto const &n : names) {
            got += (got.empty() ? L"" : L", ") + n;
        }
        setStatus(L"Saved to the desktop: " + std::wstring(zn) +
                  (steamLogs.empty() ? L"  (SteamVR logs not found)" : L""));
        ShellExecuteW(g_hwnd, L"open", L"explorer.exe", (L"/select,\"" + zip + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        setStatus(L"Could not create the zip (tar and PowerShell both failed).", true);
    }
}
