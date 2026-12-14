// install.cpp - status line, game folder, installing and uninstalling the mod, steam_appid handling.
// Part of the launcher; state and helpers shared between its files are declared in launcher_internal.h.
#include "launcher_internal.h"

// ---------------------------------------------------------------- actions
void setStatus(const std::wstring &s, bool red) {
    g_status = s;
    g_statusRed = red;
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

void saveGameDir() {
    WritePrivateProfileStringW(L"launcher", L"game_dir", g_gameDir.c_str(), launcherIni().c_str());
}

void doBrowse() {
    wchar_t name[MAX_PATH] = L"";
    BROWSEINFOW bi{};
    bi.hwndOwner = g_hwnd;
    bi.pszDisplayName = name;
    bi.lpszTitle = L"Select the Dirt Town folder (the one that contains dirttown.exe)";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) {
        return;
    }
    wchar_t path[MAX_PATH];
    if (SHGetPathFromIDListW(pidl, path) != 0) {
        const std::wstring d = slash(path);
        if (fileExists(d + L"dirttown.exe")) {
            g_gameDir = d;
            saveGameDir();
            refresh();
            loadKeys();
            setStatus(L"Game folder set.");
        } else {
            setStatus(L"dirttown.exe is not in that folder.", true);
        }
    }
    CoTaskMemFree(pidl);
}

bool copyFile(const std::wstring &from, const std::wstring &to) {
    return CopyFileW(from.c_str(), to.c_str(), FALSE) != 0;
}

void doInstall() {
    if (g_gameDir.empty() || !fileExists(g_gameDir + L"dirttown.exe")) {
        setStatus(L"Pick the game folder first (BROWSE).", true);
        return;
    }
    if (!hasModFiles(g_pkgDir)) {
        setStatus(L"vrprobe.dll / SDL3_real.dll not found next to the launcher (mod folder).", true);
        return;
    }
    if (lower(g_pkgDir) == lower(g_gameDir)) {
        setStatus(L"The launcher is already in the game folder: nothing to copy.");
        return;
    }
    if (processRunning(L"dirttown.exe")) {
        setStatus(L"Close the game first, its files are in use.", true);
        return;
    }
    bool const ok = copyFile(g_pkgDir + L"vrprobe.dll", g_gameDir + L"vrprobe.dll") &&
                    copyFile(g_pkgDir + L"SDL3_real.dll", g_gameDir + L"SDL3_real.dll");
    if (ok && fileExists(g_pkgDir + L"openvr_api.dll")) {
        copyFile(g_pkgDir + L"openvr_api.dll", g_gameDir + L"openvr_api.dll");
    }
    if (ok && dirExists(g_pkgDir + L"simhub")) {
        CreateDirectoryW((g_gameDir + L"simhub").c_str(), nullptr);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((g_pkgDir + L"simhub\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
                    continue;
                }
                copyFile(g_pkgDir + L"simhub\\" + fd.cFileName, g_gameDir + L"simhub\\" + fd.cFileName);
            } while (FindNextFileW(h, &fd) != 0);
            FindClose(h);
        }
    }
    // keep the settings the user already has: bring an existing vrprobe.ini across only when the game folder has none
    if (ok && fileExists(g_pkgDir + L"vrprobe.ini") && !fileExists(g_gameDir + L"vrprobe.ini")) {
        copyFile(g_pkgDir + L"vrprobe.ini", g_gameDir + L"vrprobe.ini");
    }
    refresh();
    loadKeys();
    if (ok) {
        removeOurAppId(g_gameDir, true);
    }
    if (ok) {
        setStatus(L"Mod files installed in the game folder.");
    } else {
        setStatus(L"Could not copy the files (error " + std::to_wstring(GetLastError()) + L"). Is the game running?",
                  true);
    }
}

// The full game ships without steam_appid.txt. Started directly (as this launcher does) it then restarts itself through
// the Steam client, and that new process does not get SDL3_DYNAMIC_API: the mod never loads. v0.9.90: the game is
// started with SteamAppId / SteamGameId set (as Steam does), not with steam_appid.txt: with that file the game takes
// itself for a developer build and keeps its saves in <game>\out\home instead of %APPDATA%\Dirt Town, so your saves
// seemed gone. The app id comes from the Steam library's appmanifest for this folder.
std::wstring steamAppIdFor(const std::wstring &gameDir) {
    std::wstring d = gameDir;
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) {
        d.pop_back();
    }
    const size_t s1 = d.find_last_of(L"\\/");
    if (s1 == std::wstring::npos) {
        return L"";
    }
    const std::wstring folder = d.substr(s1 + 1);
    const std::wstring common = d.substr(0, s1);
    const size_t s2 = common.find_last_of(L"\\/");
    if (s2 == std::wstring::npos) {
        return L"";
    }
    const std::wstring steamapps = common.substr(0, s2 + 1);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((steamapps + L"appmanifest_*.acf").c_str(), &fd);
    std::wstring id;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            FILE *f = _wfopen((steamapps + fd.cFileName).c_str(), L"rb");
            if (!f) {
                continue;
            }
            std::string txt;
            char buf[8192];
            size_t n = 0;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
                txt.append(buf, n);
            }
            fclose(f);
            auto const val = [&](const char *key) -> std::string {
                const std::string k = std::string("\"") + key + "\"";
                size_t p = txt.find(k);
                if (p == std::string::npos) {
                    return "";
                }
                p = txt.find('"', p + k.size());
                if (p == std::string::npos) {
                    return "";
                }
                const size_t e = txt.find('"', p + 1);
                return e == std::string::npos ? "" : txt.substr(p + 1, e - p - 1);
            };
            if (lower(widen(val("installdir"))) == lower(folder)) {
                id = widen(val("appid"));
                break;
            }
        } while (FindNextFileW(h, &fd) != 0);
        FindClose(h);
    }
    if (id.empty()) {
        id = lower(folder) == L"dirt town demo" ? L"5471710" : L"5275590";  // known ids if the manifest is elsewhere
    }
    return id;
}

// v0.9.90: remove a steam_appid.txt that an older version of this mod wrote (marked by vrprobe_appid.created; a file
// the game or the user put there is left alone). If the game kept saves in its out\home folder meanwhile, say where
// they are. v0.9.90: copy what the game kept in <game>\out\home\<id> (while our steam_appid.txt was there) into its
// normal home %APPDATA%\Dirt Town\<id>. Only files the normal home does not have: nothing is overwritten and nothing is
// deleted.
static void homeCopyTree(const std::wstring &src, const std::wstring &dst, int &copied, int &kept) {
    CreateDirectoryW(dst.c_str(), nullptr);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((src + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (fd.cFileName[0] == L'.' && (fd.cFileName[1] == 0 || (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0))) {
            continue;
        }
        const std::wstring s = src + fd.cFileName;
        const std::wstring t = dst + fd.cFileName;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
            homeCopyTree(s + L"\\", t + L"\\", copied, kept);
            continue;
        }
        if (_wcsicmp(fd.cFileName, L"steam_autocloud.vdf") == 0) {
            continue;  // Steam's own marker, already in the normal home
        }
        if (GetFileAttributesW(t.c_str()) != INVALID_FILE_ATTRIBUTES) {
            kept++;
            continue;
        }
        if (CopyFileW(s.c_str(), t.c_str(), TRUE) != 0) {
            copied++;
        }
    } while (FindNextFileW(h, &fd) != 0);
    FindClose(h);
}

static void homeMigrate(const std::wstring &gameDir, int &copied, int &kept) {
    copied = kept = 0;
    wchar_t app[MAX_PATH] = L"";
    if (GetEnvironmentVariableW(L"APPDATA", app, MAX_PATH) == 0u) {
        return;
    }
    const std::wstring base = std::wstring(app) + L"\\Dirt Town\\";
    CreateDirectoryW(base.c_str(), nullptr);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((gameDir + L"out\\home\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) || fd.cFileName[0] == L'.') {
            continue;
        }
        homeCopyTree(gameDir + L"out\\home\\" + fd.cFileName + L"\\", base + fd.cFileName + L"\\", copied, kept);
    } while (FindNextFileW(h, &fd) != 0);
    FindClose(h);
}

bool removeOurAppId(const std::wstring &gameDir, bool tell) {
    if (!fileExists(gameDir + L"vrprobe_appid.created")) {
        return false;
    }
    int copied = 0;
    int kept = 0;
    homeMigrate(gameDir, copied, kept);  // first, so the saves are where the game will look once the file is gone
    DeleteFileW((gameDir + L"steam_appid.txt").c_str());
    DeleteFileW((gameDir + L"vrprobe_appid.created").c_str());
    if (!tell || (copied == 0 && kept == 0)) {
        return true;
    }
    wchar_t app[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"APPDATA", app, MAX_PATH);
    const std::wstring normal = std::wstring(app) + L"\\Dirt Town\\";
    const std::wstring moved = gameDir + L"out\\home\\";
    std::wstring msg =
        L"Older versions of this mod put a steam_appid.txt file in the game folder. With it the game kept its saves and settings in\n\n" +
        moved + L"\n\ninstead of its normal folder\n\n" + normal + L"\n\nThe file is removed now. " +
        std::to_wstring(copied) + L" file(s) made while the mod was installed were copied to the normal folder.";
    if (kept > 0) {
        msg +=
            L" " + std::to_wstring(kept) +
            L" file(s) were already there under the same name and were NOT overwritten: the game shows those. "
            L"The versions from while the mod was installed are still in the first folder; to use one instead, back up the normal one and copy it across by hand.\n\nOpen both folders?";
    }
    if (kept > 0) {
        if (MessageBoxW(g_hwnd, msg.c_str(), L"Dirt Town VR: your saves", MB_YESNO | MB_ICONINFORMATION) == IDYES) {
            ShellExecuteW(g_hwnd, L"explore", moved.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            ShellExecuteW(g_hwnd, L"explore", normal.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    } else {
        MessageBoxW(g_hwnd, msg.c_str(), L"Dirt Town VR: your saves", MB_OK | MB_ICONINFORMATION);
    }
    return true;
}

void doUninstall() {
    if (g_gameDir.empty() || !fileExists(g_gameDir + L"vrprobe.dll")) {
        setStatus(L"The mod is not installed in the game folder.", true);
        return;
    }
    if (lower(g_exeDir) == lower(g_gameDir)) {
        setStatus(L"The launcher runs from the game folder: remove the files by hand.", true);
        return;
    }
    if (processRunning(L"dirttown.exe")) {
        setStatus(L"Close the game first, its files are in use.", true);
        return;
    }
    if (MessageBoxW(
            g_hwnd,
            (L"Remove the mod from the game folder?\n\n" + g_gameDir +
             L"\n\nvrprobe.dll, SDL3_real.dll and the simhub folder will be deleted. The game itself is not touched.")
                .c_str(),
            L"Uninstall the Dirt Town mod (VR and Flat Earth Edition)", MB_YESNO | MB_ICONQUESTION) != IDYES) {
        return;
    }
    bool ok = true;
    const wchar_t *files[] = {L"vrprobe.dll", L"SDL3_real.dll", L"openvr_api.dll"};
    for (auto f : files) {
        if (fileExists(g_gameDir + f) && (DeleteFileW((g_gameDir + f).c_str()) == 0)) {
            ok = false;
        }
    }
    if (dirExists(g_gameDir + L"simhub")) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((g_gameDir + L"simhub\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
                    DeleteFileW((g_gameDir + L"simhub\\" + fd.cFileName).c_str());
                }
            } while (FindNextFileW(h, &fd) != 0);
            FindClose(h);
        }
        RemoveDirectoryW((g_gameDir + L"simhub").c_str());
    }
    removeOurAppId(g_gameDir, false);  // a steam_appid.txt written by an older version (the game did not ship one)
    if (MessageBoxW(
            g_hwnd,
            L"Also delete your settings and logs (vrprobe.ini, vrprobe.log, vrprobe_couple_trace.csv, vrprobe_perf.csv)?\n\nChoose No to keep your settings for a later install.",
            L"Uninstall Dirt Town VR", MB_YESNO | MB_ICONQUESTION) == IDYES) {
        const wchar_t *extra[] = {L"vrprobe.ini", L"vrprobe.log", L"vrprobe_couple_trace.csv", L"vrprobe_perf.csv"};
        for (auto f : extra) {
            if (fileExists(g_gameDir + f)) {
                DeleteFileW((g_gameDir + f).c_str());
            }
        }
    }
    refresh();
    loadKeys();
    if (ok) {
        setStatus(L"Mod removed from the game folder.");
    } else {
        setStatus(L"Some files could not be deleted (error " + std::to_wstring(GetLastError()) + L").", true);
    }
}
