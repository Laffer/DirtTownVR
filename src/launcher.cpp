// Dirt Town VR launcher and setup ("DirtTown vr launcher.exe"). Finds the game, installs the mod files, edits the key bindings in
// vrprobe.ini, checks SteamVR / OpenXR and starts the game with the mod. Drawn with GDI+ in the look of the game's menus.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <winhttp.h>
#include "relsig.h"  // v1.1.1: release signature check
#include "i18n.h"    // external language files (lang/<code>.ini)
#include "redact.h"  // v1.1.6: the log report hides serial numbers and the user name
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <cwchar>
#include <string>
#include <vector>

using namespace Gdiplus;

#define LAUNCHER_VERSION L"v1.1.8-test16"
// v0.10.3: built twice. DT_FLAT = "DirtTown SimHub FFB.exe", the flat edition for players without a headset: the same mod files,
// started without VR (DTVR_FLAT=1), and this window is its settings menu for SimHub motion, force feedback and the effects
// (the game reloads vrprobe.ini while it runs).
#ifdef DT_FLAT
#define APP_TITLE L"Dirt Town: Flat Earth Edition"
#else
#define APP_TITLE L"Dirt Town VR"
#endif
static const float W = 960.0f, H = 790.0f;  // logical window size (scaled by the system DPI)

// ---------------------------------------------------------------- state
struct KeyRow { const char *i18nKey; const wchar_t *label; const char *ini; int def; int vk; };
static const int NKEYS = 6;
static KeyRow g_keys[NKEYS] = {
    {"lc.key_recenter", L"RECENTER VIEW", "recenter_key", VK_F7, VK_F7},
    {"lc.key_menu", L"VR MENU", "panel_key", VK_F4, VK_F4},
    {"lc.key_fp", L"FIRST PERSON ON FOOT", "fp_key", 0xDC, 0xDC},
    {"lc.key_mouse_block", L"MOUSE BLOCK WHILE DRIVING", "mouse_block_key", VK_F1, VK_F1},
    {"lc.key_screenshot", L"SCREENSHOT", "screenshot_key", VK_SNAPSHOT, VK_SNAPSHOT},
    {"lc.key_flat", L"VR / FLAT SWITCH", "flat_key", VK_F10, VK_F10},
};
static const wchar_t *keyRowLabel(const KeyRow &k) { return i18n::trW(k.i18nKey, k.label); }
struct Check { std::wstring label, hint; int state; int btn = 0; bool path = false; };  // state: 0 ok, 1 warning, 2 missing; btn: button that puts it right; path: the hint is a folder
static std::vector<Check> g_checks;

static HWND g_hwnd;
static float g_scale = 1.0f;
static std::wstring g_exeDir, g_pkgDir, g_gameDir, g_modDir, g_status;  // g_pkgDir: where the mod files of the package are (the mod\ folder next to the launcher, or the launcher folder itself)
static std::vector<std::wstring> g_libs;
static int g_capture = -1;     // key row waiting for a key press
static int g_hover = -1;
static bool g_statusRed = false;
static bool g_ffbOn = false;        // vrprobe.ini ffb_on: force feedback straight to the wheel / FFB joystick
static int g_ffbStr = 70;           // vrprobe.ini ffb_strength_pct (wheel)
static int g_ffbStr2 = 70;          // vrprobe.ini ffb_stick_strength_pct (joystick)
static std::wstring g_ffbWheel, g_ffbStick;  // vrprobe.ini ffb_wheel / ffb_stick: "" auto, "none", or a device name
static bool g_hideSim = false, g_hideFfb = false;  // v1.0.31: vrprobe.ini menu_hide_simhub / menu_hide_ffb: tabs left out of the VR menu
static bool g_mouseLock = true;     // vrprobe.ini cockpit_mouse_lock: mouse look blocked in the cockpit from the start
static std::wstring g_musFolder;    // vrprobe.ini music_folder (v0.9.99 music player); empty = the Windows Music folder
static bool g_diagOff = false;    // vrprobe.ini diagnostics=0: no CSV traces or periodic frame reports (the log stays)
static bool g_matchFov = false;     // vrprobe.ini match_headset_fov: render with the headset's own projection (for double vision)
static bool g_useOvr = false;       // vrprobe.ini backend=openvr: talk to SteamVR through OpenVR instead of OpenXR
static bool g_forceXr = true;       // start the game with XR_RUNTIME_JSON = SteamVR's OpenXR runtime
static std::wstring g_steamXr;      // steamxr_win64.json of the SteamVR install

static bool g_gameRun = false;
static std::vector<std::pair<std::string, std::string>> g_live;  // vrprobe_status.txt of the running game (empty: not running the flat edition)
static std::string liveVal(const char *k) { for (auto &p : g_live) if (p.first == k) return p.second; return std::string(); }
enum { B_BROWSE = 1, B_INSTALL, B_LOG, B_LAUNCH, B_RESET, B_UNINSTALL, B_XRFORCE, B_COLLECT, B_MATCH, B_OVR, B_NEWS, B_SIMDEF, B_DIAG, B_MLOCK, B_KEY0 = 22, B_MUSDIR = 40, B_RADIO, B_LAUNCHFLAT, B_HIDESIM, B_HIDEFFB, B_UPDATE, B_LANG, B_FFBTEST, B_TAB0 = 60 };  // B_TAB0 + T_...
struct Btn { int id; RectF r; };
static std::vector<Btn> g_btns;

// ---------------------------------------------------------------- small helpers
static bool fileExists(const std::wstring &p) { const DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static bool dirExists(const std::wstring &p) { const DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
static std::wstring slash(std::wstring p) { if (!p.empty() && p.back() != L'\\' && p.back() != L'/') p += L'\\'; return p; }
static long long fileSize(const std::wstring &p) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return -1;
    return ((long long)d.nFileSizeHigh << 32) | d.nFileSizeLow;
}
static std::string narrow(const std::wstring &w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring widen(const std::string &s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
static std::wstring lower(std::wstring s) { for (auto &c : s) c = (wchar_t)towlower(c); return s; }
static float fmaxf2(float a, float b) { return a > b ? a : b; }

#ifdef DT_FLAT
static std::wstring launcherIni() { return g_exeDir + L"DirtTownSimHubFFB.ini"; }
#else
static std::wstring launcherIni() { return g_exeDir + L"DirtTownVR.ini"; }
#endif
// Elevation check: -1 unknown, 0 normal, 1 elevated. A process we cannot even open from a normal one is elevated (access denied).
static int lcElevation(HANDLE proc, bool *denied) {
    if (denied) *denied = false;
    HANDLE tok = nullptr;
    if (!OpenProcessToken(proc, TOKEN_QUERY, &tok)) {
        if (denied && GetLastError() == ERROR_ACCESS_DENIED) *denied = true;
        return -1;
    }
    TOKEN_ELEVATION te{};
    DWORD n = 0;
    const int r = GetTokenInformation(tok, TokenElevation, &te, sizeof te, &n) ? (te.TokenIsElevated ? 1 : 0) : -1;
    CloseHandle(tok);
    return r;
}

static std::wstring compatReport(const std::wstring &exe) {
    std::wstring t;
    bool any = false;
    const struct { HKEY root; const wchar_t *label; } roots[2] = {{HKEY_CURRENT_USER, L"this user"}, {HKEY_LOCAL_MACHINE, L"all users"}};
    for (int i = 0; i < 2; i++) {
        wchar_t val[512] = {0};
        DWORD sz = sizeof val;
        if (RegGetValueW(roots[i].root, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers", exe.c_str(), RRF_RT_REG_SZ, nullptr, val, &sz) != ERROR_SUCCESS) continue;
        any = true;
        std::wstring v(val);
        for (size_t k = 0; k < v.size(); k++) v[k] = (wchar_t)towupper(v[k]);
        t += std::wstring(L"Compatibility settings (") + roots[i].label + L"): " + val + L"\r\n";
        t += std::wstring(L"  run as administrator: ") + (v.find(L"RUNASADMIN") != std::wstring::npos ? L"YES" : L"no") + L"\r\n";
        t += std::wstring(L"  fullscreen optimizations: ") + (v.find(L"DISABLEDXMAXIMIZEDWINDOWEDMODE") != std::wstring::npos ? L"DISABLED" : L"enabled") + L"\r\n";
    }
    if (!any) t += L"Compatibility settings: none (not forced to run as administrator, fullscreen optimizations enabled)\r\n";
    return t;
}

static std::wstring elevationReport() {
    std::wstring t;
    bool d = false;
    const int me = lcElevation(GetCurrentProcess(), &d);
    t += std::wstring(L"Launcher: ") + (me == 1 ? L"RUNS AS ADMINISTRATOR" : (me == 0 ? L"normal" : L"unknown")) + L"\r\n";
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return t;
    static const wchar_t *names[] = {L"steam.exe", L"vrserver.exe", L"vrcompositor.exe", L"vrmonitor.exe", L"dirttown.exe"};
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof pe;
    bool seen[5] = {false, false, false, false, false};
    int elev = 0, norm = 0;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        for (int i = 0; i < 5; i++) {
            if (_wcsicmp(pe.szExeFile, names[i]) != 0 || seen[i]) continue;
            seen[i] = true;
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            bool denied = false;
            int el = -1;
            if (h) { el = lcElevation(h, &denied); CloseHandle(h); }
            else if (GetLastError() == ERROR_ACCESS_DENIED) denied = true;
            if (el < 0 && denied && me == 0) el = 1;
            t += std::wstring(names[i]) + L": " + (el == 1 ? L"ADMINISTRATOR" : (el == 0 ? L"normal" : L"unknown")) + L"\r\n";
            if (el == 1) elev++; else if (el == 0) norm++;
        }
    CloseHandle(snap);
    if (!g_gameDir.empty()) t += L"dirttown.exe " + compatReport(g_gameDir + L"dirttown.exe");
    if ((me == 1 && norm > 0) || (me == 0 && elev > 0)) t += L"WARNING: elevation levels differ between the launcher and Steam / SteamVR / the game. Run them all the same way (normally none as administrator).\r\n";
    return t;
}

static std::wstring workDir() { return g_modDir.empty() ? g_pkgDir : g_modDir; }  // folder of vrprobe.ini
static std::wstring modIni() { return workDir() + L"vrprobe.ini"; }
static std::vector<std::wstring> langDirs() {
    std::vector<std::wstring> d;
    if (!g_pkgDir.empty()) d.push_back(g_pkgDir);
    if (!g_exeDir.empty() && g_exeDir != g_pkgDir) d.push_back(g_exeDir);
    if (!g_gameDir.empty()) d.push_back(g_gameDir);
    return d;
}
static void loadLang() {
    wchar_t b[32] = L"";
    GetPrivateProfileStringW(L"vr", L"language", L"", b, 32, modIni().c_str());
    if (!b[0]) GetPrivateProfileStringW(L"launcher", L"language", L"en", b, 32, launcherIni().c_str());
    i18n::load(narrow(b), langDirs());
}
static void saveLang(const std::string &code) {
    const std::wstring w = widen(code);
    WritePrivateProfileStringW(L"launcher", L"language", w.c_str(), launcherIni().c_str());
    WritePrivateProfileStringW(L"vr", L"language", w.c_str(), modIni().c_str());
    if (!g_gameDir.empty() && fileExists(g_gameDir + L"vrprobe.ini"))
        WritePrivateProfileStringW(L"vr", L"language", w.c_str(), (g_gameDir + L"vrprobe.ini").c_str());
}

// ---------------------------------------------------------------- key names (same text as vrprobe.ini)
static std::string vkToText(int vk) {
    char b[32];
    if (vk >= VK_F1 && vk <= VK_F24) snprintf(b, sizeof b, "F%d", vk - VK_F1 + 1);
    else if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) snprintf(b, sizeof b, "%c", vk);
    else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) snprintf(b, sizeof b, "Num%d", vk - VK_NUMPAD0);
    else snprintf(b, sizeof b, "0x%02X", vk);
    return b;
}
static int textToVk(const char *s, int def) {
    while (*s == ' ') s++;
    if (!*s) return def;
    if ((s[0] == 'F' || s[0] == 'f') && isdigit((unsigned char)s[1])) {
        const int n = atoi(s + 1);
        if (n >= 1 && n <= 24) return VK_F1 + n - 1;
    }
    if (!_strnicmp(s, "Num", 3) && isdigit((unsigned char)s[3])) return VK_NUMPAD0 + (s[3] - '0');
    if (s[1] == 0 && isalnum((unsigned char)s[0])) return toupper((unsigned char)s[0]);
    char *e = nullptr;
    const long v = strtol(s, &e, 0);
    if (e != s && v > 0 && v < 255) return (int)v;
    return def;
}
static std::wstring keyName(int vk) {
    if (vk >= VK_F1 && vk <= VK_F24) { wchar_t b[8]; swprintf(b, 8, L"F%d", vk - VK_F1 + 1); return b; }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) { wchar_t b[12]; swprintf(b, 12, L"NUM %d", vk - VK_NUMPAD0); return b; }
    UINT sc = vk == VK_SNAPSHOT ? 0x37u : MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC);
    LONG lp = (LONG)(sc << 16);
    if (vk == VK_INSERT || vk == VK_DELETE || vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN || vk == VK_SNAPSHOT)
        lp |= (1 << 24);
    wchar_t b[64] = L"";
    if (GetKeyNameTextW(lp, b, 64) > 0) { std::wstring s = b; for (auto &c : s) c = (wchar_t)towupper(c); return s; }
    wchar_t h[24];
    swprintf(h, 24, L"%ls 0x%02X", i18n::trW("lc.key_hex_prefix", L"KEY"), vk);
    return h;
}
static void loadKeys() {
    const std::string ini = narrow(modIni());
    for (auto &k : g_keys) {
        char b[64] = "";
        GetPrivateProfileStringA("vr", k.ini, "", b, sizeof b, ini.c_str());
        k.vk = textToVk(b, k.def);
    }
}
static void saveKey(const KeyRow &k) {
    WritePrivateProfileStringA("vr", k.ini, vkToText(k.vk).c_str(), narrow(modIni()).c_str());
}

// ---------------------------------------------------------------- environment checks
static bool regString(HKEY root, const wchar_t *sub, const wchar_t *name, REGSAM wow, std::wstring &out) {
    HKEY k;
    if (RegOpenKeyExW(root, sub, 0, KEY_READ | wow, &k) != ERROR_SUCCESS) return false;
    wchar_t b[1024];
    DWORD n = sizeof b, t = 0;
    const bool ok = RegQueryValueExW(k, name, nullptr, &t, (LPBYTE)b, &n) == ERROR_SUCCESS && (t == REG_SZ || t == REG_EXPAND_SZ);
    RegCloseKey(k);
    if (ok) out = b;
    return ok;
}
static void findLibraries() {
    g_libs.clear();
    std::wstring steam;
    if (!regString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", 0, steam))
        regString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath", 0, steam);
    if (steam.empty()) return;
    for (auto &c : steam) if (c == L'/') c = L'\\';
    steam = slash(steam);
    g_libs.push_back(steam);
    FILE *f = _wfopen((steam + L"steamapps\\libraryfolders.vdf").c_str(), L"rb");
    if (!f) return;
    std::string txt;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) txt.append(buf, n);
    fclose(f);
    size_t pos = 0;
    while ((pos = txt.find("\"path\"", pos)) != std::string::npos) {
        pos += 6;
        const size_t a = txt.find('"', pos);
        if (a == std::string::npos) break;
        const size_t b = txt.find('"', a + 1);
        if (b == std::string::npos) break;
        std::string p = txt.substr(a + 1, b - a - 1), q;
        for (size_t i = 0; i < p.size(); i++) { q += p[i]; if (p[i] == '\\' && i + 1 < p.size() && p[i + 1] == '\\') i++; }
        std::wstring w = slash(widen(q));
        bool dup = false;
        for (auto &l : g_libs) if (lower(l) == lower(w)) dup = true;
        if (!dup) g_libs.push_back(w);
        pos = b + 1;
    }
}
static std::wstring findGame() {
    static const wchar_t *names[] = {L"Dirt Town", L"Dirt Town Demo"};  // the full game first
    for (auto n : names)  // v0.10.3: the full game in any library before the demo (the demo's library was found first)
        for (auto &l : g_libs) {
            const std::wstring d = l + L"steamapps\\common\\" + n + L"\\";
            if (fileExists(d + L"dirttown.exe")) return d;
        }
    return L"";
}
static bool processRunning(const wchar_t *exe) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof pe;
    bool found = false;
    if (Process32FirstW(s, &pe))
        do { if (!_wcsicmp(pe.szExeFile, exe)) { found = true; break; } } while (Process32NextW(s, &pe));
    CloseHandle(s);
    return found;
}
// Version of a vrprobe.dll: the build puts "VRPROBE_VERSION=vX.Y.Z" in the file. Empty if the file has no marker (older build).
static std::wstring dllVersion(const std::wstring &path) {
    FILE *f = _wfopen(path.c_str(), L"rb");
    if (!f) return L"";
    std::string data;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.append(buf, n);
    fclose(f);
    const std::string key = "VRPROBE_VERSION=";
    const size_t p = data.find(key);
    if (p == std::string::npos) return L"";
    std::string v;
    for (size_t i = p + key.size(); i < data.size() && data[i] && v.size() < 20; i++) v += data[i];
    return widen(v);
}
static bool hasModFiles(const std::wstring &d) { return !d.empty() && fileExists(d + L"vrprobe.dll") && fileExists(d + L"SDL3_real.dll"); }

// The OpenXR runtime the game will use: SteamVR (FORCE on, the OpenVR backend, or SteamVR is the system default) or the
// system's active runtime, with a readable name and the process that shows it is running (when known).
struct XrRt { bool steam = false, systemSteam = false; std::wstring name, system; const wchar_t *proc = nullptr; };
static void xrName(const std::wstring &path, std::wstring &name, const wchar_t *&proc) {
    const std::wstring l = lower(path);
    proc = nullptr;
    if (l.find(L"steamvr") != std::wstring::npos || l.find(L"steamxr") != std::wstring::npos) name = L"SteamVR";
    else if (l.find(L"virtualdesktop") != std::wstring::npos || l.find(L"virtual desktop") != std::wstring::npos) { name = L"Virtual Desktop"; proc = L"VirtualDesktop.Streamer.exe"; }
    else if (l.find(L"oculus") != std::wstring::npos || l.find(L"meta") != std::wstring::npos) { name = L"Meta Quest Link"; proc = L"OVRServer_x64.exe"; }
    else if (l.find(L"pimax") != std::wstring::npos) name = L"Pimax Play";
    else if (l.find(L"mixedreality") != std::wstring::npos) name = L"Windows Mixed Reality";
    else if (l.find(L"varjo") != std::wstring::npos) name = L"Varjo Base";
    else if (l.find(L"vive") != std::wstring::npos) name = L"VIVE";
    else {
        size_t a = path.find_last_of(L"\\/"), b = path.rfind(L'.');
        a = a == std::wstring::npos ? 0 : a + 1;
        name = path.substr(a, b != std::wstring::npos && b > a ? b - a : std::wstring::npos);
    }
}
static XrRt xrRuntime() {
    XrRt r;
    std::wstring rt;
    const wchar_t *proc = nullptr;
    if (regString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime", KEY_WOW64_64KEY, rt) && !rt.empty()) {
        xrName(rt, r.system, proc);
        r.systemSteam = r.system == L"SteamVR";
    }
    r.steam = g_useOvr || r.systemSteam || (g_forceXr && !g_steamXr.empty());
    if (r.steam) r.name = L"SteamVR";
    else if (!r.system.empty()) { r.name = r.system; r.proc = proc; }
    return r;
}
static std::wstring upper(std::wstring s) { return i18n::upperW(s); }

static void refresh() {
    g_useOvr = GetPrivateProfileIntW(L"vr", L"backend_openvr", 0, ((g_modDir.empty() ? g_pkgDir : g_modDir) + L"vrprobe.ini").c_str()) != 0;
    g_matchFov = GetPrivateProfileIntW(L"vr", L"match_headset_fov", 0, ((g_modDir.empty() ? g_pkgDir : g_modDir) + L"vrprobe.ini").c_str()) != 0;
    g_diagOff = GetPrivateProfileIntW(L"vr", L"diagnostics", 1, ((g_modDir.empty() ? g_pkgDir : g_modDir) + L"vrprobe.ini").c_str()) == 0;
    {
        const std::wstring ini = (g_modDir.empty() ? g_pkgDir : g_modDir) + L"vrprobe.ini";
        g_ffbOn = GetPrivateProfileIntW(L"vr", L"ffb_on", 0, ini.c_str()) != 0;
        g_mouseLock = GetPrivateProfileIntW(L"vr", L"cockpit_mouse_lock", 1, ini.c_str()) != 0 ||
                      GetPrivateProfileIntW(L"vr", L"settings_rev", 0, ini.c_str()) < 95;  // v1.0.18 turns it on once at the next start
        g_hideSim = GetPrivateProfileIntW(L"vr", L"menu_hide_simhub", 0, ini.c_str()) != 0;
        g_hideFfb = GetPrivateProfileIntW(L"vr", L"menu_hide_ffb", 0, ini.c_str()) != 0;
        { wchar_t mf[1024] = L""; GetPrivateProfileStringW(L"vr", L"music_folder", L"", mf, 1024, ini.c_str()); g_musFolder = mf; }
        g_ffbStr = GetPrivateProfileIntW(L"vr", L"ffb_strength_pct", 70, ini.c_str());
        g_ffbStr2 = GetPrivateProfileIntW(L"vr", L"ffb_stick_strength_pct", g_ffbStr * GetPrivateProfileIntW(L"vr", L"ffb_stick_pct", 100, ini.c_str()) / 100, ini.c_str());
        wchar_t b[128];
        GetPrivateProfileStringW(L"vr", L"ffb_wheel", L"", b, 128, ini.c_str()); g_ffbWheel = b;
        GetPrivateProfileStringW(L"vr", L"ffb_stick", L"", b, 128, ini.c_str()); g_ffbStick = b;
    }
    // where is the mod: the game folder if installed there, otherwise next to the launcher
    g_modDir.clear();
    if (hasModFiles(g_gameDir)) g_modDir = g_gameDir;
    else if (hasModFiles(g_pkgDir)) g_modDir = g_pkgDir;

    g_checks.clear();
    const bool game = !g_gameDir.empty() && fileExists(g_gameDir + L"dirttown.exe");
    g_checks.push_back({i18n::trWS("lc.chk_game", L"DIRT TOWN FOUND"), game ? g_gameDir : i18n::trWS("lc.chk_game_hint", L"Press BROWSE and pick the Dirt Town folder."), game ? 0 : 2, B_BROWSE, game});

    {
        const std::wstring pkgVer = hasModFiles(g_pkgDir) ? dllVersion(g_pkgDir + L"vrprobe.dll") : L"";
        const std::wstring package = pkgVer.empty() ? std::wstring(LAUNCHER_VERSION) : pkgVer;
        if (g_modDir.empty() || g_modDir != g_gameDir) {  // the copy next to the launcher is only the package, not an installation
            g_checks.push_back({i18n::trWS("lc.chk_mod", L"MOD FILES"), hasModFiles(g_pkgDir) ? i18n::trFmtW("lc.chk_mod_not_inst", L"Not installed in the game folder yet (package {0} is ready): press INSTALL AND UPDATE.", {package}) : i18n::trWS("lc.chk_mod_missing_pkg", L"vrprobe.dll / SDL3_real.dll not found next to this launcher."), 2});
        } else {
            std::wstring inst = dllVersion(g_modDir + L"vrprobe.dll");
            const bool differs = g_modDir == g_gameDir && lower(g_gameDir) != lower(g_pkgDir) && hasModFiles(g_pkgDir) &&
                (fileSize(g_pkgDir + L"vrprobe.dll") != fileSize(g_gameDir + L"vrprobe.dll") || fileSize(g_pkgDir + L"SDL3_real.dll") != fileSize(g_gameDir + L"SDL3_real.dll"));
            const std::wstring label = i18n::trWS("lc.chk_mod", L"MOD FILES") + L"  " + (inst.empty() ? i18n::trWS("lc.older_ver_paren", L"(older version)") : inst);
            if (differs || (!inst.empty() && inst != package && g_modDir == g_gameDir))
                g_checks.push_back({label, i18n::trFmtW("lc.chk_mod_outdated", L"Installed {0}, this package is {1}: press INSTALL AND UPDATE.", {inst.empty() ? i18n::trWS("lc.an_older_ver", L"an older version") : inst, package}), 1});
            else
                g_checks.push_back({label, L"", 0});
        }
        g_checks.back().btn = B_INSTALL;
    }

    g_gameRun = processRunning(L"dirttown.exe");
#ifdef DT_FLAT
    {
        const std::wstring ini = modIni();
        if (GetPrivateProfileIntW(L"vr", L"simhub_on", 0, ini.c_str())) {
            const bool sh = processRunning(L"SimHubWPF.exe");
            g_checks.push_back({i18n::trWS("lc.chk_simhub_run", L"SIMHUB RUNNING"), sh ? L"" : i18n::trWS("lc.chk_simhub_hint", L"Start SimHub and pick Dirt Town (the definition: SIMHUB tab, INSTALL SIMHUB DEFINITION)."), sh ? 0 : 1});
        }
        if (GetPrivateProfileIntW(L"vr", L"ffb_on", 0, ini.c_str())) {
            const bool dl = fileExists(workDir() + L"vrprobe_ffb_devices.txt");
            g_checks.push_back({i18n::trWS("lc.chk_ffb_dev", L"FORCE FEEDBACK DEVICES"), dl ? L"" : i18n::trWS("lc.chk_ffb_dev_hint", L"Start the game once: the mod lists your devices, then pick them on the FORCE FEEDBACK tab."), dl ? 0 : 1});
        }
        g_live.clear();
        WIN32_FILE_ATTRIBUTE_DATA ad;
        const std::wstring st = workDir() + L"vrprobe_status.txt";
        if (g_gameRun && GetFileAttributesExW(st.c_str(), GetFileExInfoStandard, &ad)) {
            FILETIME now;
            GetSystemTimeAsFileTime(&now);
            const ULONGLONG a = ((ULONGLONG)ad.ftLastWriteTime.dwHighDateTime << 32) | ad.ftLastWriteTime.dwLowDateTime, n = ((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime;
            if (n - a < 50000000ull) {  // written in the last 5 s: the game runs the flat edition
                if (FILE *f = _wfopen(st.c_str(), L"rb")) {
                    char line[256];
                    while (fgets(line, sizeof line, f)) {
                        std::string l = line;
                        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
                        const size_t e = l.find('=');
                        if (e != std::string::npos) g_live.push_back({l.substr(0, e), l.substr(e + 1)});
                    }
                    fclose(f);
                }
            }
        }
    }
#else
    bool vrInstalled = false;
    g_steamXr.clear();
    for (auto &l : g_libs) {
        if (fileExists(l + L"steamapps\\common\\SteamVR\\bin\\win64\\vrserver.exe")) vrInstalled = true;
        if (g_steamXr.empty() && fileExists(l + L"steamapps\\common\\SteamVR\\steamxr_win64.json")) g_steamXr = l + L"steamapps\\common\\SteamVR\\steamxr_win64.json";
    }
    const XrRt xr = xrRuntime();
    if (xr.steam || vrInstalled) g_checks.push_back({i18n::trWS("lc.chk_steamvr", L"STEAMVR INSTALLED"), vrInstalled ? L"" : i18n::trWS("lc.chk_steamvr_hint", L"Install SteamVR from Steam (Library > Tools)."), vrInstalled ? 0 : 2});
    else g_checks.push_back({i18n::trWS("lc.chk_steamvr", L"STEAMVR INSTALLED"), i18n::trFmtW("lc.chk_steamvr_not_needed", L"Not needed: the game uses {0}.", {xr.name}), 0});

    if (g_useOvr) g_checks.push_back({i18n::trWS("lc.chk_xr_not_used", L"OPENXR RUNTIME: NOT USED"), i18n::trWS("lc.chk_xr_ovr_hint", L"The OpenVR backend is on (HEADSET tab): the game talks to SteamVR directly."), 0, B_TAB0 + 2});
    else if (xr.steam && xr.systemSteam) g_checks.push_back({i18n::trWS("lc.chk_xr_steamvr", L"OPENXR RUNTIME: STEAMVR"), L"", 0, B_TAB0 + 2});
    else if (xr.steam) g_checks.push_back({i18n::trWS("lc.chk_xr_steamvr", L"OPENXR RUNTIME: STEAMVR"), (xr.system.empty() ? i18n::trWS("lc.xr_no_sys_def", L"No system default") : i18n::trFmtW("lc.xr_sys_def", L"System default: {0}", {xr.system})) + L". " + i18n::trWS("lc.xr_force_steamvr", L"FORCE starts the game with SteamVR's."), 0, B_TAB0 + 2});
    else if (!xr.name.empty()) g_checks.push_back({i18n::trFmtW("lc.chk_xr_named", L"OPENXR RUNTIME: {0}", {upper(xr.name)}), i18n::trWS("lc.xr_force_off_hint", L"FORCE is off, so the game uses it. SteamVR is not needed."), 0, B_TAB0 + 2});
    else g_checks.push_back({i18n::trWS("lc.chk_xr", L"OPENXR RUNTIME"), i18n::trWS("lc.xr_none_hint", L"No OpenXR runtime is set: turn FORCE on (HEADSET tab) to use SteamVR, or make your headset's app the OpenXR runtime."), 2, B_TAB0 + 2});

    if (xr.steam || xr.name.empty()) {
        const bool run = processRunning(L"vrserver.exe") || processRunning(L"vrmonitor.exe");
        g_checks.push_back({i18n::trWS("lc.chk_steamvr_run", L"STEAMVR RUNNING"), run ? L"" : i18n::trWS("lc.chk_steamvr_run_hint", L"Start SteamVR and put the headset on before you launch."), run ? 0 : 1});
    } else if (xr.proc) {
        const bool run = processRunning(xr.proc);
        g_checks.push_back({i18n::trFmtW("lc.chk_rt_running", L"{0} RUNNING", {upper(xr.name)}), run ? L"" : i18n::trFmtW("lc.chk_rt_run_hint", L"Start {0} and connect the headset before you launch.", {xr.name}), run ? 0 : 1});
    } else {
        g_checks.push_back({i18n::trWS("lc.chk_hmd_ready", L"HEADSET READY"), i18n::trFmtW("lc.chk_hmd_ready_hint", L"Start {0} and put the headset on before you launch.", {xr.name}), 0});
    }
#endif
}

// ---------------------------------------------------------------- actions
static void setStatus(const std::wstring &s, bool red = false) { g_status = s; g_statusRed = red; InvalidateRect(g_hwnd, nullptr, FALSE); }

static void saveGameDir() { WritePrivateProfileStringW(L"launcher", L"game_dir", g_gameDir.c_str(), launcherIni().c_str()); }

static void doBrowse() {
    wchar_t name[MAX_PATH] = L"";
    BROWSEINFOW bi{};
    bi.hwndOwner = g_hwnd;
    bi.pszDisplayName = name;
    bi.lpszTitle = i18n::trW("lc.dlg_pick_game", L"Select the Dirt Town folder (the one that contains dirttown.exe)");
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t path[MAX_PATH];
    if (SHGetPathFromIDListW(pidl, path)) {
        const std::wstring d = slash(path);
        if (fileExists(d + L"dirttown.exe")) { g_gameDir = d; saveGameDir(); refresh(); loadKeys(); setStatus(i18n::trWS("lc.st_game_dir_set", L"Game folder set.")); }
        else setStatus(i18n::trWS("lc.st_exe_not_in_dir", L"dirttown.exe is not in that folder."), true);
    }
    CoTaskMemFree(pidl);
}

static bool copyFile(const std::wstring &from, const std::wstring &to) { return CopyFileW(from.c_str(), to.c_str(), FALSE) != 0; }

static int CALLBACK simdefBrowseCb(HWND wnd, UINT msg, LPARAM, LPARAM data) {
    if (msg == BFFM_INITIALIZED && data) SendMessageW(wnd, BFFM_SETSELECTIONW, TRUE, data);
    return 0;
}

// Copies "Dirt Town.simdef" and icon.jpg (from the simhub folder of the package, or of the game folder) to a folder the user picks.
// v0.9.99 music player: the folder with your music, and the radio station list (radio.txt next to vrprobe.ini)
static int CALLBACK musBrowseCb(HWND h, UINT m, LPARAM, LPARAM data) {
    if (m == BFFM_INITIALIZED && data) SendMessageW(h, BFFM_SETSELECTIONW, TRUE, data);
    return 0;
}
static void doMusicFolder() {
    wchar_t name[MAX_PATH] = L"";
    BROWSEINFOW bi{};
    bi.hwndOwner = g_hwnd;
    bi.pszDisplayName = name;
    bi.lpszTitle = i18n::trW("lc.dlg_pick_music", L"Folder with your music (subfolders are included). Cancel keeps the current one.");
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    bi.lpfn = musBrowseCb;
    bi.lParam = g_musFolder.empty() ? 0 : (LPARAM)g_musFolder.c_str();
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t path[MAX_PATH];
    if (SHGetPathFromIDListW(pidl, path)) {
        g_musFolder = path;
        WritePrivateProfileStringW(L"vr", L"music_folder", g_musFolder.c_str(), modIni().c_str());
        setStatus(i18n::trFmtW("lc.st_music_folder", L"Music folder: {0} (applies next time the game starts, or VR menu > Music > Music folder to rescan).", {g_musFolder}));
    }
    CoTaskMemFree(pidl);
}
static void doRadio() {
    const std::wstring f = workDir() + L"radio.txt";
    if (!fileExists(f)) {  // same example list the mod writes
        FILE *o = _wfopen(f.c_str(), L"wb");
        if (o) {
            const char *def =
                "# Dirt Town VR internet radio stations. One station per line: Name | stream address\r\n"
                "# MP3 or AAC streams (http or https); links to .pls / .m3u playlists work too. Lines starting with # are skipped.\r\n"
                "# After editing, choose \"Reload stations\" in the VR menu (Music tab) or restart the game.\r\n"
                "TruckersFM | https://radio.truckers.fm/\r\n"
                "Simulator Radio | http://radio.simulatorradio.com:8002/stream.mp3\r\n"
                "TruckSimFM | http://radio.trucksim.fm:8000/stream\r\n"
                "BigRig FM (country) | https://radio.bigrig.fm/\r\n"
                "TruckStopRadio | https://oreo.truckstopradio.co.uk/radio/8000/radio.mp3\r\n"
                "181.FM Highway 181 (country) | http://relay.181.fm:8018\r\n"
                "Smooth Radio London | http://media-ice.musicradio.com/SmoothLondonMP3\r\n"
                "Smooth Chill | http://media-sov.musicradio.com/ChillMP3\r\n"
                "Island FM (dance) | https://sp3.streams.ovh/8014/stream\r\n"
                "Radio Bloodstream (rock) | http://uk1.internet-radio.com/proxy/bloodstream?mp=/stream\r\n"
                "Nightride FM (synthwave) | https://stream.nightride.fm/nightride.mp3\r\n"
                "Chillsynth FM (synthwave) | https://stream.nightride.fm/chillsynth.mp3\r\n"
                "SomaFM Deep Space One (ambient) | https://ice1.somafm.com/deepspaceone-128-mp3\r\n"
                "Ambient Sleeping Pill (ambient) | https://radio.stereoscenic.com/asp-h\r\n"
                "SomaFM Beat Blender (deep house) | https://ice1.somafm.com/beatblender-128-mp3\r\n"
                "laut.fm Deep House (deep house) | http://stream.laut.fm/deephouse\r\n"
                "SomaFM Groove Salad | https://ice1.somafm.com/groovesalad-128-mp3\r\n"
                "SomaFM Indie Pop Rocks | https://ice1.somafm.com/indiepop-128-mp3\r\n"
                "SomaFM Boot Liquor | https://ice1.somafm.com/bootliquor-128-mp3\r\n"
                "SomaFM Secret Agent | https://ice1.somafm.com/secretagent-128-mp3\r\n"
                "SomaFM Drone Zone | https://ice1.somafm.com/dronezone-128-mp3\r\n";
            fwrite(def, 1, strlen(def), o);
            fclose(o);
        }
    }
    ShellExecuteW(g_hwnd, L"open", L"notepad.exe", (L"\"" + f + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
    setStatus(i18n::trFmtW("lc.st_editing_radio", L"Editing {0}: one station per line, Name | stream address. Save, then VR menu > Music > Radio stations reloads it.", {f}));
}

static void doSimDef() {
    std::wstring src;
    if (dirExists(g_pkgDir + L"simhub")) src = g_pkgDir + L"simhub\\";
    else if (!g_gameDir.empty() && dirExists(g_gameDir + L"simhub")) src = g_gameDir + L"simhub\\";
    if (src.empty() || !fileExists(src + L"Dirt Town.simdef")) { setStatus(i18n::trWS("lc.st_simdef_missing", L"The simhub folder (Dirt Town.simdef) was not found next to the launcher."), true); return; }
    std::wstring start;
    wchar_t la[MAX_PATH];
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH)) {
        start = slash(la) + L"SimHub\\ExternalSims";
        if (!dirExists(start)) start = slash(la) + L"SimHub";
        if (!dirExists(start)) start.clear();
    }
    wchar_t name[MAX_PATH] = L"";
    BROWSEINFOW bi{};
    bi.hwndOwner = g_hwnd;
    bi.pszDisplayName = name;
    bi.lpszTitle = i18n::trW("lc.dlg_pick_simdef", L"Where should the SimHub definition (Dirt Town.simdef and icon.jpg) be copied to?");
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    bi.lpfn = simdefBrowseCb;
    bi.lParam = start.empty() ? 0 : (LPARAM)start.c_str();
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t path[MAX_PATH];
    if (SHGetPathFromIDListW(pidl, path)) {
        const std::wstring d = slash(path);
        const bool ok = copyFile(src + L"Dirt Town.simdef", d + L"Dirt Town.simdef");
        if (fileExists(src + L"icon.jpg")) copyFile(src + L"icon.jpg", d + L"icon.jpg");
        setStatus(ok ? i18n::trFmtW("lc.st_simdef_ok", L"SimHub definition copied to {0}", {d}) : i18n::trFmtW("lc.st_simdef_err", L"Could not copy the definition to {0}", {d}), !ok);
    }
    CoTaskMemFree(pidl);
}

static void copyLangDir(const std::wstring &gameDir) {
    std::wstring src;
    if (dirExists(g_pkgDir + L"lang")) src = g_pkgDir + L"lang\\";
    else if (dirExists(g_exeDir + L"lang")) src = g_exeDir + L"lang\\";
    if (src.empty() || gameDir.empty() || lower(src) == lower(gameDir + L"lang\\")) return;
    CreateDirectoryW((gameDir + L"lang").c_str(), nullptr);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((src + L"*.ini").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) copyFile(src + fd.cFileName, gameDir + L"lang\\" + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

static bool removeOurAppId(const std::wstring &gameDir, bool tell);
static void doInstall() {
    if (g_gameDir.empty() || !fileExists(g_gameDir + L"dirttown.exe")) { setStatus(i18n::trWS("lc.st_pick_game_first", L"Pick the game folder first (BROWSE)."), true); return; }
    if (!hasModFiles(g_pkgDir)) { setStatus(i18n::trWS("lc.st_pkg_missing", L"vrprobe.dll / SDL3_real.dll not found next to the launcher (mod folder)."), true); return; }
    if (lower(g_pkgDir) == lower(g_gameDir)) { setStatus(i18n::trWS("lc.st_already_in_game", L"The launcher is already in the game folder: nothing to copy.")); return; }
    if (processRunning(L"dirttown.exe")) { setStatus(i18n::trWS("lc.st_close_game_first", L"Close the game first, its files are in use."), true); return; }
    bool ok = copyFile(g_pkgDir + L"vrprobe.dll", g_gameDir + L"vrprobe.dll") && copyFile(g_pkgDir + L"SDL3_real.dll", g_gameDir + L"SDL3_real.dll");
    if (ok && fileExists(g_pkgDir + L"openvr_api.dll")) copyFile(g_pkgDir + L"openvr_api.dll", g_gameDir + L"openvr_api.dll");
    if (ok && dirExists(g_pkgDir + L"simhub")) {
        CreateDirectoryW((g_gameDir + L"simhub").c_str(), nullptr);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((g_pkgDir + L"simhub\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                copyFile(g_pkgDir + L"simhub\\" + fd.cFileName, g_gameDir + L"simhub\\" + fd.cFileName);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    if (ok) copyLangDir(g_gameDir);
    // keep the settings the user already has: bring an existing vrprobe.ini across only when the game folder has none
    if (ok && fileExists(g_pkgDir + L"vrprobe.ini") && !fileExists(g_gameDir + L"vrprobe.ini")) copyFile(g_pkgDir + L"vrprobe.ini", g_gameDir + L"vrprobe.ini");
    refresh();
    if (ok) saveLang(i18n::curCode());
    loadKeys();
    if (ok) removeOurAppId(g_gameDir, true);
    if (ok) setStatus(i18n::trWS("lc.st_installed_ok", L"Mod files installed in the game folder."));
    else setStatus(i18n::trFmtW("lc.st_install_err", L"Could not copy the files (error {0}). Is the game running?", {std::to_wstring(GetLastError())}), true);
}

// ---- v1.0.33: updates from GitHub ----
// At start (launcher.ini [launcher] check_updates=1, the default) a background thread asks GitHub for the latest release. If it is
// newer than this launcher, its zip is downloaded into <launcher folder>\update\ and unpacked there (Windows' own tar.exe). The
// UPDATE button then copies the new files over this release folder, restarts the launcher and installs the mod into the game.
static const wchar_t *kUpdHost = L"api.github.com", *kUpdPath = L"/repos/Laffer/DirtTownVR/releases/latest";
static const UINT WM_UPD = WM_APP + 7;
static std::wstring g_updTag, g_updDir;  // the newer release's tag and its unpacked folder (holds DirtTown vr launcher.exe etc.)
static bool g_updReady = false;
static std::wstring g_updWhy;  // v1.1.1: why a downloaded update was refused (signature check)
static std::vector<int> verParts(const std::wstring &v) {
    std::vector<int> r;
    int cur = -1;
    for (wchar_t c : v) {
        if (c >= L'0' && c <= L'9') cur = (cur < 0 ? 0 : cur * 10) + (c - L'0');
        else if (cur >= 0) { r.push_back(cur); cur = -1; }
    }
    if (cur >= 0) r.push_back(cur);
    return r;
}
static bool verNewer(const std::wstring &a, const std::wstring &b) {  // a newer than b
    const std::vector<int> x = verParts(a), y = verParts(b);
    for (size_t i = 0; i < (std::max)(x.size(), y.size()); i++) {
        const int p = i < x.size() ? x[i] : 0, q = i < y.size() ? y[i] : 0;
        if (p != q) return p > q;
    }
    return false;
}
// GET https://host/path; the body goes to out (memory) or to the file. Redirects (GitHub sends downloads to its file host) are followed.
static bool httpGet(const std::wstring &host, const std::wstring &path, std::string *out, const std::wstring &file) {
    bool ok = false;
    HINTERNET s = WinHttpOpen(L"DirtTownVR-launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) return false;
    WinHttpSetTimeouts(s, 10000, 10000, 15000, 30000);
    HINTERNET c = WinHttpConnect(s, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    if (r && WinHttpSendRequest(r, L"Accept: application/vnd.github+json\r\n", (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr)) {
        DWORD code = 0, sz = sizeof code;
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX);
        if (code == 200) {
            FILE *f = file.empty() ? nullptr : _wfopen(file.c_str(), L"wb");
            if (file.empty() || f) {
                ok = true;
                char buf[65536];
                DWORD n = 0;
                while (WinHttpReadData(r, buf, sizeof buf, &n) && n > 0) {
                    if (f) { if (fwrite(buf, 1, n, f) != n) { ok = false; break; } }
                    else out->append(buf, n);
                }
                if (f) fclose(f);
            }
        }
    }
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return ok;
}
static std::string jsonStr(const std::string &j, const char *key, size_t from = 0, size_t *at = nullptr) {
    const std::string k = std::string("\"") + key + "\"";
    size_t p = j.find(k, from);
    if (p == std::string::npos) return "";
    p = j.find('"', j.find(':', p + k.size()));
    if (p == std::string::npos) return "";
    const size_t e = j.find('"', p + 1);
    if (e == std::string::npos) return "";
    if (at) *at = e;
    return j.substr(p + 1, e - p - 1);
}
static void delTree(const std::wstring &dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) delTree(dir + L"\\" + n);
            else { SetFileAttributesW((dir + L"\\" + n).c_str(), FILE_ATTRIBUTE_NORMAL); DeleteFileW((dir + L"\\" + n).c_str()); }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}
static bool runWait(const std::wstring &cmd) {
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::wstring c = cmd;
    if (!CreateProcessW(nullptr, &c[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return false;
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}
// v1.1.1: every update must come with <zip>.sig, signed with the Dirt Town VR release key (src/relsig.h). The check runs on the
// downloaded zip before anything is unpacked; an unsigned or changed zip is deleted and not offered.
static bool urlGet(const std::string &url, std::string *out, const std::wstring &file) {
    if (url.rfind("https://", 0) != 0) return false;
    const size_t slash = url.find('/', 8);
    if (slash == std::string::npos) return false;
    return httpGet(widen(url.substr(8, slash - 8)), widen(url.substr(slash)), out, file);
}
static DWORD WINAPI updThread(void *) {
    // /updfile <zip>: test the signature check and the update with a local zip and its .sig (no GitHub)
    std::wstring localZip;
    if (const wchar_t *uf = wcsstr(GetCommandLineW(), L"/updfile ")) {
        localZip = uf + 9;
        if (!localZip.empty() && localZip[0] == L'"') { localZip = localZip.substr(1); localZip = localZip.substr(0, localZip.find(L'"')); }
    }
    std::string j, url, sigUrl;
    std::wstring tag;
    if (localZip.empty()) {
        if (!httpGet(kUpdHost, kUpdPath, &j, L"")) return 0;  // offline or GitHub unreachable: say nothing
        tag = widen(jsonStr(j, "tag_name"));
        if (tag.empty() || !verNewer(tag, wcsstr(GetCommandLineW(), L"/updtest") ? L"v0.0.0" : LAUNCHER_VERSION)) return 0;  // /updtest: take any release as newer (testing)
        std::vector<std::string> urls;
        for (size_t at = 0;;) {
            const std::string u = jsonStr(j, "browser_download_url", at, &at);
            if (u.empty()) break;
            urls.push_back(u);
        }
        for (const std::string &u : urls)
            if (url.empty() && u.size() > 4 && u.compare(u.size() - 4, 4, ".zip") == 0) url = u;
        for (const std::string &u : urls)
            if (!url.empty() && u == url + ".sig") sigUrl = u;
        if (url.rfind("https://", 0) != 0) return 0;
    } else tag = L"local";
    const std::wstring base = g_exeDir + L"update", zip = base + L"\\" + tag + L".zip", dir = base + L"\\" + tag;
    PostMessageW(g_hwnd, WM_UPD, 1, 0);
    delTree(base);
    CreateDirectoryW(base.c_str(), nullptr);
    std::string sigText;
    bool got;
    if (localZip.empty()) {
        if (sigUrl.empty()) { g_updWhy = L"no signature file"; PostMessageW(g_hwnd, WM_UPD, 4, 0); return 0; }
        got = urlGet(sigUrl, &sigText, L"") && urlGet(url, nullptr, zip);
    } else {
        FILE *f = _wfopen((localZip + L".sig").c_str(), L"rb");
        if (f) { char b[512]; size_t n; while ((n = fread(b, 1, sizeof b, f)) > 0) sigText.append(b, n); fclose(f); }
        got = CopyFileW(localZip.c_str(), zip.c_str(), FALSE) != 0;
        if (got && sigText.empty()) { DeleteFileW(zip.c_str()); g_updWhy = L"no signature file"; PostMessageW(g_hwnd, WM_UPD, 4, 0); return 0; }
    }
    if (!got) { PostMessageW(g_hwnd, WM_UPD, 3, 0); return 0; }
    std::string why;
    if (!relsig::verify(zip, sigText, &why)) {
        DeleteFileW(zip.c_str());
        g_updWhy = widen(why);
        PostMessageW(g_hwnd, WM_UPD, 4, 0);
        return 0;
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    const bool ok = runWait(L"\"" + std::wstring(sys) + L"\\tar.exe\" -xf \"" + zip + L"\" -C \"" + dir + L"\"");
    // the zip holds one folder (DirtTownVR) with the launchers, the docs and the mod folder
    std::wstring root;
    if (ok) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                const std::wstring n = fd.cFileName;
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && n != L"." && n != L".." && GetFileAttributesW((dir + L"\\" + n + L"\\mod\\vrprobe.dll").c_str()) != INVALID_FILE_ATTRIBUTES) root = dir + L"\\" + n + L"\\";
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    if (root.empty()) { PostMessageW(g_hwnd, WM_UPD, 3, 0); return 0; }
    g_updTag = tag;
    g_updDir = root;
    PostMessageW(g_hwnd, WM_UPD, 2, 0);
    return 0;
}
// Copies the unpacked release over this one. Running exes can be renamed but not overwritten, so they move to *.old first (deleted
// by the next start). Then the new launcher starts with /updated, which installs the mod into the game.
static bool copyTree(const std::wstring &from, const std::wstring &to) {
    CreateDirectoryW(to.c_str(), nullptr);
    bool ok = true;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((from + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        const std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { ok = copyTree(from + n + L"\\", to + n + L"\\") && ok; continue; }
        const std::wstring dst = to + n;
        if (lower(n.substr(n.size() > 4 ? n.size() - 4 : 0)) == L".exe" && GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW((dst + L".old").c_str());
            MoveFileExW(dst.c_str(), (dst + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        if (!CopyFileW((from + n).c_str(), dst.c_str(), FALSE)) ok = false;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}
static void applyUpdate() {
    if (!g_updReady) return;
    if (processRunning(L"dirttown.exe")) { setStatus(i18n::trWS("lc.st_upd_close_game", L"Close the game first, then press UPDATE again."), true); return; }
    if (!copyTree(g_updDir, g_exeDir)) { setStatus(i18n::trFmtW("lc.st_upd_copy_err", L"The update could not replace all files (error {0}). Is a file open?", {std::to_wstring(GetLastError())}), true); return; }
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" /updated";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, g_exeDir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        PostQuitMessage(0);
    } else setStatus(i18n::trFmtW("lc.st_upd_restart", L"Updated to {0}: start the launcher again.", {g_updTag}));
}
static void afterUpdate() {  // started with /updated: tidy up, install the new mod files into the game
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_exeDir + L"*.old").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do DeleteFileW((g_exeDir + fd.cFileName).c_str()); while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    delTree(g_exeDir + L"update");
}

// The full game ships without steam_appid.txt. Started directly (as this launcher does) it then restarts itself through the Steam
// client, and that new process does not get SDL3_DYNAMIC_API: the mod never loads. v0.9.90: the game is started with SteamAppId /
// SteamGameId set (as Steam does), not with steam_appid.txt: with that file the game takes itself for a developer build and keeps
// its saves in <game>\out\home instead of %APPDATA%\Dirt Town, so your saves seemed gone. The app id comes from the Steam
// library's appmanifest for this folder.
static std::wstring steamAppIdFor(const std::wstring &gameDir) {
    std::wstring d = gameDir;
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    const size_t s1 = d.find_last_of(L"\\/");
    if (s1 == std::wstring::npos) return L"";
    const std::wstring folder = d.substr(s1 + 1), common = d.substr(0, s1);
    const size_t s2 = common.find_last_of(L"\\/");
    if (s2 == std::wstring::npos) return L"";
    const std::wstring steamapps = common.substr(0, s2 + 1);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((steamapps + L"appmanifest_*.acf").c_str(), &fd);
    std::wstring id;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            FILE *f = _wfopen((steamapps + fd.cFileName).c_str(), L"rb");
            if (!f) continue;
            std::string txt;
            char buf[8192];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0) txt.append(buf, n);
            fclose(f);
            auto val = [&](const char *key) -> std::string {
                const std::string k = std::string("\"") + key + "\"";
                size_t p = txt.find(k);
                if (p == std::string::npos) return "";
                p = txt.find('"', p + k.size());
                if (p == std::string::npos) return "";
                const size_t e = txt.find('"', p + 1);
                return e == std::string::npos ? "" : txt.substr(p + 1, e - p - 1);
            };
            if (lower(widen(val("installdir"))) == lower(folder)) { id = widen(val("appid")); break; }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (id.empty()) id = lower(folder) == L"dirt town demo" ? L"5471710" : L"5275590";  // known ids if the manifest is elsewhere
    return id;
}
// v0.9.90: remove a steam_appid.txt that an older version of this mod wrote (marked by vrprobe_appid.created; a file the game or the
// user put there is left alone). If the game kept saves in its out\home folder meanwhile, say where they are.
// v0.9.90: copy what the game kept in <game>\out\home\<id> (while our steam_appid.txt was there) into its normal home
// %APPDATA%\Dirt Town\<id>. Only files the normal home does not have: nothing is overwritten and nothing is deleted.
static void homeCopyTree(const std::wstring &src, const std::wstring &dst, int &copied, int &kept) {
    CreateDirectoryW(dst.c_str(), nullptr);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((src + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.cFileName[0] == L'.' && (fd.cFileName[1] == 0 || (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0))) continue;
        const std::wstring s = src + fd.cFileName, t = dst + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { homeCopyTree(s + L"\\", t + L"\\", copied, kept); continue; }
        if (_wcsicmp(fd.cFileName, L"steam_autocloud.vdf") == 0) continue;  // Steam's own marker, already in the normal home
        if (GetFileAttributesW(t.c_str()) != INVALID_FILE_ATTRIBUTES) { kept++; continue; }
        if (CopyFileW(s.c_str(), t.c_str(), TRUE)) copied++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
static void homeMigrate(const std::wstring &gameDir, int &copied, int &kept) {
    copied = kept = 0;
    wchar_t app[MAX_PATH] = L"";
    if (!GetEnvironmentVariableW(L"APPDATA", app, MAX_PATH)) return;
    const std::wstring base = std::wstring(app) + L"\\Dirt Town\\";
    CreateDirectoryW(base.c_str(), nullptr);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((gameDir + L"out\\home\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        homeCopyTree(gameDir + L"out\\home\\" + fd.cFileName + L"\\", base + fd.cFileName + L"\\", copied, kept);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
static bool removeOurAppId(const std::wstring &gameDir, bool tell) {
    if (!fileExists(gameDir + L"vrprobe_appid.created")) return false;
    int copied = 0, kept = 0;
    homeMigrate(gameDir, copied, kept);  // first, so the saves are where the game will look once the file is gone
    DeleteFileW((gameDir + L"steam_appid.txt").c_str());
    DeleteFileW((gameDir + L"vrprobe_appid.created").c_str());
    if (!tell || (copied == 0 && kept == 0)) return true;
    wchar_t app[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"APPDATA", app, MAX_PATH);
    const std::wstring normal = std::wstring(app) + L"\\Dirt Town\\", moved = gameDir + L"out\\home\\";
    std::wstring msg = L"Older versions of this mod put a steam_appid.txt file in the game folder. With it the game kept its saves and settings in\n\n" + moved +
                       L"\n\ninstead of its normal folder\n\n" + normal + L"\n\nThe file is removed now. " + std::to_wstring(copied) +
                       L" file(s) made while the mod was installed were copied to the normal folder.";
    if (kept > 0)
        msg += L" " + std::to_wstring(kept) + L" file(s) were already there under the same name and were NOT overwritten: the game shows those. "
               L"The versions from while the mod was installed are still in the first folder; to use one instead, back up the normal one and copy it across by hand.\n\nOpen both folders?";
    if (kept > 0) {
        if (MessageBoxW(g_hwnd, msg.c_str(), L"Dirt Town VR: your saves", MB_YESNO | MB_ICONINFORMATION) == IDYES) {
            ShellExecuteW(g_hwnd, L"explore", moved.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            ShellExecuteW(g_hwnd, L"explore", normal.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    } else MessageBoxW(g_hwnd, msg.c_str(), L"Dirt Town VR: your saves", MB_OK | MB_ICONINFORMATION);
    return true;
}

static void doUninstall() {
    if (g_gameDir.empty() || !fileExists(g_gameDir + L"vrprobe.dll")) { setStatus(i18n::trWS("lc.st_not_installed", L"The mod is not installed in the game folder."), true); return; }
    if (lower(g_exeDir) == lower(g_gameDir)) { setStatus(i18n::trWS("lc.st_uninst_from_game", L"The launcher runs from the game folder: remove the files by hand."), true); return; }
    if (processRunning(L"dirttown.exe")) { setStatus(i18n::trWS("lc.st_close_game_first", L"Close the game first, its files are in use."), true); return; }
    if (MessageBoxW(g_hwnd, i18n::trFmtW("lc.dlg_uninst_body", L"Remove the mod from the game folder?\n\n{0}\n\nvrprobe.dll, SDL3_real.dll and the simhub folder will be deleted. The game itself is not touched.", {g_gameDir}).c_str(),
                    i18n::trW("lc.dlg_uninst_title", L"Uninstall the Dirt Town mod (VR and Flat Earth Edition)"), MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    bool ok = true;
    const wchar_t *files[] = {L"vrprobe.dll", L"SDL3_real.dll", L"openvr_api.dll"};
    for (auto f : files) if (fileExists(g_gameDir + f) && !DeleteFileW((g_gameDir + f).c_str())) ok = false;
    for (auto sub : {L"simhub", L"lang"}) {
        if (dirExists(g_gameDir + sub)) {
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW((g_gameDir + sub + L"\\*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((g_gameDir + sub + L"\\" + fd.cFileName).c_str()); } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
            RemoveDirectoryW((g_gameDir + sub).c_str());
        }
    }
    removeOurAppId(g_gameDir, false);  // a steam_appid.txt written by an older version (the game did not ship one)
    if (MessageBoxW(g_hwnd, i18n::trW("lc.dlg_uninst_cfg_body", L"Also delete your settings and logs (vrprobe.ini, vrprobe.log, vrprobe_couple_trace.csv, vrprobe_perf.csv)?\n\nChoose No to keep your settings for a later install."), i18n::trW("lc.dlg_uninst_cfg_title", L"Uninstall Dirt Town VR"), MB_YESNO | MB_ICONQUESTION) == IDYES) {
        const wchar_t *extra[] = {L"vrprobe.ini", L"vrprobe.log", L"vrprobe_couple_trace.csv", L"vrprobe_perf.csv"};
        for (auto f : extra) if (fileExists(g_gameDir + f)) DeleteFileW((g_gameDir + f).c_str());
    }
    refresh();
    loadKeys();
    if (ok) setStatus(i18n::trWS("lc.st_uninstalled_ok", L"Mod removed from the game folder."));
    else setStatus(i18n::trFmtW("lc.st_uninstall_err", L"Some files could not be deleted (error {0}).", {std::to_wstring(GetLastError())}), true);
}

// Collect everything needed to diagnose a problem into one zip on the desktop: the mod's log, trace and settings, SteamVR's
// compositor and server logs, and a small info file.
static bool runHidden(const std::wstring &cmd, DWORD waitMs) {
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::wstring c = cmd;
    if (!CreateProcessW(nullptr, &c[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return false;
    const DWORD w = WaitForSingleObject(pi.hProcess, waitMs);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return w == WAIT_OBJECT_0 && code == 0;
}

static void doCollect() {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring dir = slash(tmp) + L"DirtTownVR_logs_" + std::to_wstring(GetTickCount64()) + L"\\";
    if (!CreateDirectoryW(dir.c_str(), nullptr)) { setStatus(i18n::trWS("lc.st_tmp_err", L"Could not create a temporary folder."), true); return; }
    std::vector<std::wstring> names;
    auto add = [&](const std::wstring &src, const std::wstring &name) {
        if (fileExists(src) && copyFile(src, dir + name)) names.push_back(name);
    };
    const std::wstring wd = workDir();
    add(wd + L"vrprobe.log", L"vrprobe.log");
    add(wd + L"vrprobe_couple_trace.csv", L"vrprobe_couple_trace.csv");
    add(wd + L"vrprobe_perf.csv", L"vrprobe_perf.csv");
    add(wd + L"vrprobe.ini", L"vrprobe.ini");
    {   // image dumps made with Shift + the key left of 1 (newest 12 files)
        std::vector<std::wstring> dumps;
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW((wd + L"vrprobe_dump_*").c_str(), &fd);
        if (fh != INVALID_HANDLE_VALUE) {
            do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) dumps.push_back(fd.cFileName); } while (FindNextFileW(fh, &fd));
            FindClose(fh);
        }
        for (size_t i = 1; i < dumps.size(); i++)  // names start with a timestamp, so sorting by name = oldest first
            for (size_t j = i; j > 0 && dumps[j] < dumps[j - 1]; j--) dumps[j].swap(dumps[j - 1]);
        const size_t from = dumps.size() > 12 ? dumps.size() - 12 : 0;
        for (size_t i = from; i < dumps.size(); i++) add(wd + dumps[i], dumps[i]);
    }
    std::wstring steamLogs;
    for (auto &l : g_libs) { if (dirExists(l + L"logs")) { steamLogs = l + L"logs\\"; break; } }
    if (!steamLogs.empty()) {
        add(steamLogs + L"vrcompositor.txt", L"vrcompositor.txt");
        add(steamLogs + L"vrserver.txt", L"vrserver.txt");
    }
    {   // info file
        std::wstring rt;
        regString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime", KEY_WOW64_64KEY, rt);
        std::wstring t = L"Dirt Town VR launcher " LAUNCHER_VERSION L"\r\n";
        t += L"Game folder: " + g_gameDir + L"\r\nMod folder: " + g_modDir + L"\r\n";
        t += L"Active OpenXR runtime (system): " + rt + L"\r\n";
        t += L"\r\nElevation (administrator) check:\r\n" + elevationReport() + L"\r\n";
        t += L"Force SteamVR OpenXR at launch: " + std::wstring(g_forceXr ? L"on" : L"off") + L"\r\nSteamVR OpenXR file: " + g_steamXr + L"\r\n";
        {   // registered OpenXR API layers
            const struct { HKEY root; const wchar_t *rn; const wchar_t *sub; } lk[] = {
                {HKEY_LOCAL_MACHINE, L"HKLM implicit", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit"},
                {HKEY_LOCAL_MACHINE, L"HKLM explicit", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Explicit"},
                {HKEY_CURRENT_USER, L"HKCU implicit", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit"},
                {HKEY_CURRENT_USER, L"HKCU explicit", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Explicit"}};
            bool any = false;
            for (auto &k : lk) {
                HKEY h;
                if (RegOpenKeyExW(k.root, k.sub, 0, KEY_READ | KEY_WOW64_64KEY, &h) != ERROR_SUCCESS) continue;
                for (DWORD i = 0;; i++) {
                    wchar_t nm[1024];
                    DWORD nlen = 1024, type = 0, data = 0, dlen = sizeof data;
                    if (RegEnumValueW(h, i, nm, &nlen, nullptr, &type, (LPBYTE)&data, &dlen) != ERROR_SUCCESS) break;
                    t += L"OpenXR API layer (" + std::wstring(k.rn) + L"): " + nm + ((type == REG_DWORD && data != 0) ? L" [disabled]" : L" [enabled]") + L"\r\n";
                    any = true;
                }
                RegCloseKey(h);
            }
            if (!any) t += L"OpenXR API layers registered: none\r\n";
        }
        t += L"OpenVR backend (vrprobe.ini): " + std::wstring(g_useOvr ? L"on" : L"off (OpenXR)") + L"\r\n";
        t += L"Match headset projection (vrprobe.ini): " + std::wstring(g_matchFov ? L"on" : L"off") + L"\r\n";
        t += L"Diagnostics (vrprobe.ini): " + std::wstring(g_diagOff ? L"off" : L"on") + L"\r\n";
        t += L"Force feedback (vrprobe.ini): " + std::wstring(g_ffbOn ? L"on" : L"off") + L", wheel strength " + std::to_wstring(g_ffbStr) + L" %, joystick strength " + std::to_wstring(g_ffbStr2) + L" %, wheel " + (g_ffbWheel.empty() ? L"auto" : g_ffbWheel) + L", joystick " + (g_ffbStick.empty() ? L"auto" : g_ffbStick) + L"\r\n";
        t += L"SteamVR running: " + std::wstring(processRunning(L"vrserver.exe") ? L"yes" : L"no") + L"\r\n";
        t += L"Game running: " + std::wstring(processRunning(L"dirttown.exe") ? L"yes" : L"no") + L"\r\n";
        t += L"Steam logs folder: " + steamLogs + L"\r\n";
        t += L"Files collected:";
        for (auto &n : names) t += L" " + n;
        t += L"\r\n";
        const std::string u = narrow(t);
        FILE *f = _wfopen((dir + L"info.txt").c_str(), L"wb");
        if (f) { fwrite(u.data(), 1, u.size(), f); fclose(f); names.push_back(L"info.txt"); }
    }
    {   // v1.1.6: no serial numbers or Windows user name in the report (src/redact.h); image dumps are left as they are
        std::vector<std::string> users;
        wchar_t prof[MAX_PATH] = L"", un[256] = L"";
        if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH)) {
            std::wstring p = prof;
            while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
            const size_t s = p.find_last_of(L"\\/");
            users.push_back(narrow(s == std::wstring::npos ? p : p.substr(s + 1)));
        }
        if (GetEnvironmentVariableW(L"USERNAME", un, 256)) users.push_back(narrow(un));
        auto readAll = [&](const std::wstring &n, std::string &s) {
            FILE *f = _wfopen((dir + n).c_str(), L"rb");
            if (!f) return false;
            char b[65536];
            for (size_t r; (r = fread(b, 1, sizeof b, f)) > 0;) s.append(b, r);
            fclose(f);
            return true;
        };
        std::vector<std::string> known;  // every file's serials first: one numbering across the report
        for (auto &n : names) {
            std::string s;
            if (n.compare(0, 13, L"vrprobe_dump_") != 0 && readAll(n, s)) redact::serials(s, known);
        }
        for (auto &n : names) {
            if (n.compare(0, 13, L"vrprobe_dump_") == 0) continue;
            std::string s;
            if (!readAll(n, s)) continue;
            const std::string c = redact::clean(s, users, known);
            FILE *f;
            if (c == s) continue;
            f = _wfopen((dir + n).c_str(), L"wb");
            if (f) { fwrite(c.data(), 1, c.size(), f); fclose(f); }
        }
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t desk[MAX_PATH] = L"";
    SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, desk);
    wchar_t zn[64];
    swprintf(zn, 64, L"DirtTownVR-logs-%04d%02d%02d-%02d%02d%02d.zip", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    const std::wstring zip = (desk[0] ? slash(desk) : g_exeDir) + zn;
    bool ok = false;
    if (names.size() > 1) {
        std::wstring files;
        for (auto &n : names) files += L" \"" + n + L"\"";
        ok = runHidden(L"tar.exe -a -c -f \"" + zip + L"\" -C \"" + dir.substr(0, dir.size() - 1) + L"\"" + files, 30000);
        if (!ok) {
            std::wstring paths;
            for (auto &n : names) paths += std::wstring(paths.empty() ? L"" : L",") + L"'" + dir + n + L"'";
            ok = runHidden(L"powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \"Compress-Archive -Force -Path " + paths + L" -DestinationPath '" + zip + L"'\"", 60000);
        }
    }
    for (auto &n : names) DeleteFileW((dir + n).c_str());
    RemoveDirectoryW(dir.c_str());
    if (ok && fileExists(zip)) {
        std::wstring got;
        for (auto &n : names) got += (got.empty() ? L"" : L", ") + n;
        setStatus(i18n::trFmtW("lc.st_logs_saved", L"Saved to the desktop: {0}", {zn}) + (steamLogs.empty() ? L"  " + i18n::trWS("lc.st_no_steamvr_logs", L"(SteamVR logs not found)") : L""));
        ShellExecuteW(g_hwnd, L"open", L"explorer.exe", (L"/select,\"" + zip + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        setStatus(i18n::trWS("lc.st_zip_err", L"Could not create the zip (tar and PowerShell both failed)."), true);
    }
}

static void doLog() {
    const std::wstring log = workDir() + L"vrprobe.log";
    if (!fileExists(log)) { setStatus(i18n::trWS("lc.st_no_log_yet", L"No vrprobe.log yet: it is written when the game runs."), true); return; }
    ShellExecuteW(g_hwnd, L"open", log.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static void doLaunch(bool flat = false) {
    refresh();
    if (g_gameDir.empty() || !fileExists(g_gameDir + L"dirttown.exe")) { setStatus(i18n::trWS("lc.st_pick_game_first", L"Pick the game folder first (BROWSE)."), true); return; }
    if (g_modDir.empty()) { setStatus(i18n::trWS("lc.st_mod_missing_install", L"The mod files are missing: press INSTALL AND UPDATE."), true); return; }
    if (processRunning(L"dirttown.exe")) { setStatus(i18n::trWS("lc.st_game_already_run", L"The game is already running."), true); return; }
    if (g_modDir == g_gameDir) { copyLangDir(g_gameDir); saveLang(i18n::curCode()); }
#ifdef DT_FLAT
    SetEnvironmentVariableW(L"DTVR_FLAT", L"1");  // the mod starts without VR
    SetEnvironmentVariableW(L"XR_RUNTIME_JSON", nullptr);
#else
    {   // warn only about the runtime the game will actually use
        const XrRt xr = xrRuntime();
        std::wstring missing;
        if (xr.steam || xr.name.empty()) { if (!(processRunning(L"vrserver.exe") || processRunning(L"vrmonitor.exe"))) missing = L"SteamVR"; }
        else if (xr.proc && !processRunning(xr.proc)) missing = xr.name;
        if (!missing.empty() && MessageBoxW(g_hwnd, i18n::trFmtW("lc.dlg_vr_not_run", L"{0} is not running. The game would start flat on the monitor.\n\nLaunch anyway?", {missing}).c_str(), L"Dirt Town VR", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    }
#endif
    removeOurAppId(g_gameDir, true);
    {   // as Steam does when it starts a game: the game then stays in this process (with the mod) instead of restarting through Steam
        const std::wstring id = steamAppIdFor(g_gameDir);
        SetEnvironmentVariableW(L"SteamAppId", id.c_str());
        SetEnvironmentVariableW(L"SteamGameId", id.c_str());
    }
    SetEnvironmentVariableW(L"SDL3_DYNAMIC_API", (g_modDir + L"vrprobe.dll").c_str());
#ifndef DT_FLAT
    SetEnvironmentVariableW(L"DTVR_START_FLAT", flat ? L"1" : nullptr);  // the game starts in flat mode; F10 switches to VR
    if (g_forceXr && !g_steamXr.empty()) SetEnvironmentVariableW(L"XR_RUNTIME_JSON", g_steamXr.c_str());
#endif
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::wstring exe = g_gameDir + L"dirttown.exe";
    std::wstring cmd = L"\"" + exe + L"\"";
    if (CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, g_gameDir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
#ifdef DT_FLAT
        setStatus(i18n::trFmtW("lc.st_started_flat_ed", L"Game started (flat, SimHub and force feedback). Settings here apply while it runs. Log: {0}vrprobe.log", {g_modDir}));
#else
        setStatus(i18n::trFmtW(flat ? "lc.st_started_flat_vr" : "lc.st_started_vr",
                               flat ? L"Game started in flat mode (the VR / flat key switches to VR) with {0}{1}. Log: {2}vrprobe.log"
                                    : L"Game started with {0}{1}. Log: {2}vrprobe.log",
                               {xrRuntime().name, g_useOvr ? L" (OpenVR)" : (L" " + i18n::trWS("lc.as_openxr_rt", L"as the OpenXR runtime")), g_modDir}));
#endif
    } else {
        setStatus(i18n::trFmtW("lc.st_start_err", L"Could not start dirttown.exe (error {0}).", {std::to_wstring(GetLastError())}), true);
    }
}

static void doReset() {
    for (auto &k : g_keys) { k.vk = k.def; saveKey(k); }
    g_capture = -1;
    setStatus(i18n::trWS("lc.st_keys_reset", L"Keys reset to the defaults."));
}

// ---------------------------------------------------------------- drawing (the paper-and-ink look of the game's menus)
static Color cPaper(255, 238, 231, 208), cInk(255, 38, 34, 30), cGrey(255, 118, 110, 98), cRed(255, 188, 50, 44), cDot(255, 160, 152, 136),
    cBoard(255, 74, 64, 52), cGreen(255, 62, 108, 62), cAmber(255, 170, 110, 20);

static FontFamily *g_fam, *g_mono;

#ifdef LAUNCHER_TEST
static std::vector<std::wstring> g_clipped;  // texts that did not fit (tools/launcher_shots.cpp)
#endif
static void text(Graphics &g, const std::wstring &s, FontFamily *fam, float px, int style, const Color &c, float x, float y, float w, StringAlignment al = StringAlignmentNear, bool path = false) {
    Font f(fam, px, style, UnitPixel);
    SolidBrush b(c);
    StringFormat sf;
    sf.SetAlignment(al);
    sf.SetTrimming(path ? StringTrimmingEllipsisPath : StringTrimmingEllipsisCharacter);
    sf.SetFormatFlags(StringFormatFlagsNoWrap);
    g.DrawString(s.c_str(), -1, &f, RectF(x, y, w, px * 1.6f), &sf, &b);
#ifdef LAUNCHER_TEST
    INT n = 0;
    RectF box;
    g.MeasureString(s.c_str(), -1, &f, RectF(0, 0, w, px * 1.6f), &sf, &box, &n);
    if (!path && n < (INT)s.size()) g_clipped.push_back(s);
#endif
}

// Wraps onto at most `lines` lines.
static void wrapped(Graphics &g, const std::wstring &s, FontFamily *fam, float px, int style, const Color &c, float x, float y, float w, int lines) {
    Font f(fam, px, style, UnitPixel);
    SolidBrush b(c);
    StringFormat sf;
    sf.SetTrimming(StringTrimmingEllipsisWord);
    sf.SetFormatFlags(StringFormatFlagsLineLimit);
    const RectF r(x, y, w, px * 1.2f * lines + 2.0f);
    g.DrawString(s.c_str(), -1, &f, r, &sf, &b);
#ifdef LAUNCHER_TEST
    INT n = 0;
    RectF box;
    g.MeasureString(s.c_str(), -1, &f, r, &sf, &box, &n);
    if (n < (INT)s.size()) g_clipped.push_back(s);
#endif
}

static void roundRect(GraphicsPath &p, float x, float y, float w, float h, float r) {
    p.AddArc(x, y, r * 2, r * 2, 180, 90);
    p.AddArc(x + w - r * 2, y, r * 2, r * 2, 270, 90);
    p.AddArc(x + w - r * 2, y + h - r * 2, r * 2, r * 2, 0, 90);
    p.AddArc(x, y + h - r * 2, r * 2, r * 2, 90, 90);
    p.CloseFigure();
}

// The largest size up to px at which s fits into w (translated button texts can be longer than the English ones).
static float fitPx(Graphics &g, const std::wstring &s, float px, float w) {
    Font f(g_fam, px, FontStyleBold, UnitPixel);
    RectF box;
    g.MeasureString(s.c_str(), -1, &f, PointF(0, 0), &box);
    return box.Width > w ? (std::max)(9.0f, px * w / box.Width) : px;
}
static void stampButton(Graphics &g, int id, const wchar_t *label, float x, float y, float w, float h, bool filled) {
    g_btns.push_back({id, RectF(x, y, w, h)});
    const bool hot = g_hover == id;
    GraphicsPath p;
    roundRect(p, x, y, w, h, 5);
    const bool solid = filled || hot;
    if (solid) { SolidBrush fb(Color(solid && !filled && hot ? 235 : 255, 188, 50, 44)); g.FillPath(&fb, &p); }
    Pen pen(cRed, filled ? 3.0f : 2.4f);
    g.DrawPath(&pen, &p);
    if (!filled) { GraphicsPath p2; roundRect(p2, x + 4, y + 4, w - 8, h - 8, 3); Pen p3(cRed, 1.0f); g.DrawPath(&p3, &p2); }
    const float px = fitPx(g, label, filled ? 20.0f : 15.0f, w > 40 ? w - 12 : w);
    text(g, label, g_fam, px, FontStyleBold, solid ? cPaper : cRed, x, y + (h - px * 1.0f) / 2, w, StringAlignmentCenter);
}

// ---------------------------------------------------------------- the settings of the SIMHUB, FORCE FEEDBACK and EFFECTS tabs (vrprobe.ini, as in the VR menu)
enum { K_TOG, K_INT, K_F1, K_WHEEL, K_STICK, K_VEH };
struct FOpt { const char *i18nL, *i18nH; const wchar_t *label, *hint; const char *key; int kind; float def, lo, hi, step; const wchar_t *unit; };
static const FOpt kSimOpts[] = {
    {"flat.sim_on", "flat.sim_on_h", L"SIMHUB MOTION OUTPUT", L"Sends the vehicle's motion (tilt, acceleration, bumps) to SimHub.", "simhub_on", K_TOG, 0, 0, 1, 1, L""},
    {"flat.sim_port", "flat.sim_port_h", L"UDP PORT", L"The port of the Dirt Town game in SimHub (default 30777).", "simhub_port", K_INT, 30777, 1024, 65535, 1, L""},
    {"flat.sim_str", "flat.sim_str_h", L"MOTION STRENGTH", L"Scales all motion sent to SimHub.", "simhub_strength_pct", K_INT, 100, 0, 200, 10, L" %"},
    {"flat.sim_tilt", "flat.sim_tilt_h", L"TILT LIMIT", L"The largest pitch / roll sent; steeper slopes are clipped.", "simhub_tilt_max_deg", K_INT, 60, 10, 90, 5, L" deg"},
    {"flat.sim_smooth", "flat.sim_smooth_h", L"MOTION SMOOTHING", L"Smooths the motion; more is softer but later.", "simhub_smooth_ms", K_INT, 100, 20, 500, 10, L" ms"},
    {"flat.sim_ramp", "flat.sim_ramp_h", L"VIEW SWITCH SMOOTHING", L"Easing when the view changes (cockpit / third person).", "simhub_ramp_s", K_F1, 0.8f, 0.1f, 3.0f, 0.1f, L" s"},
    {"flat.sim_veh", "flat.sim_veh_h", L"VEHICLE FOR SIMHUB PROFILE", L"Auto follows the game; pick one if the wrong profile is used.", "simhub_vehicle", K_VEH, 0, 0, 7, 1, L""},
};
static const FOpt kFfbOpts[] = {
    {"flat.ffb_on", "flat.ffb_on_h", L"FORCE FEEDBACK", L"Close other FFB software first (Pit House, SimHub wheel FFB).", "ffb_on", K_TOG, 0, 0, 1, 1, L""},
    {"flat.ffb_wheel", "flat.ffb_wheel_h", L"WHEEL", L"Click to cycle; the list comes from the last game start.", "ffb_wheel", K_WHEEL, 0, 0, 0, 0, L""},
    {"flat.ffb_wstr", "flat.ffb_wstr_h", L"WHEEL STRENGTH", L"Overall wheel force.", "ffb_strength_pct", K_INT, 70, 0, 200, 5, L" %"},
    {"flat.ffb_stick", "flat.ffb_stick_h", L"JOYSTICK (2 AXES)", L"The FFB joystick for the excavator's and loaders' tools.", "ffb_stick", K_STICK, 0, 0, 0, 0, L""},
    {"flat.ffb_sstr", "flat.ffb_sstr_h", L"JOYSTICK STRENGTH", L"Overall joystick force.", "ffb_stick_strength_pct", K_INT, 70, 0, 200, 5, L" %"},
    {"flat.ffb_inv", "flat.ffb_inv_h", L"INVERT DIRECTION", L"Turn on if the wheel pulls the wrong way.", "ffb_invert", K_TOG, 0, 0, 1, 1, L""},
    {"flat.ffb_tp", "flat.ffb_tp_h", L"FORCE FEEDBACK IN THIRD PERSON", L"On: tool effects in third person too. Off: light centring.", "ffb_third_person", K_TOG, 1, 0, 1, 1, L""},
};
static const wchar_t *kFxLabel[10] = {L"CENTRING SPRING", L"DAMPER", L"SLOPE PULL", L"SIDEWAYS / BRAKING LOAD", L"JOLTS (BUMPS, HITS)", L"RUMBLE (ENGINE, ROAD, TRACKS)",
                                      L"TOOL: STIFFNESS IN THE SOIL", L"TOOL: GRINDING", L"TOOL: THUD ON CONTACT", L"BUCKET EMPTYING"};
static const char *kFxI18n[10] = {"fx.spring", "fx.damper", "fx.slope", "fx.load", "fx.jolt", "fx.rumble", "fx.tstiff", "fx.tgrind", "fx.tthud", "fx.dump"};
static const char *kFxIni[10] = {"ffb_fx_centring_pct", "ffb_fx_damper_pct", "ffb_fx_slope_pct", "ffb_fx_load_pct", "ffb_fx_jolts_pct", "ffb_fx_rumble_pct",
                                 "ffb_fx_tool_stiffness_pct", "ffb_fx_tool_grind_pct", "ffb_fx_tool_thud_pct", "ffb_fx_bucket_empty_pct"};
static const wchar_t *kVehLabel[8] = {L"AUTO", L"TRUCK", L"LOADERS", L"HAULER", L"DOZER", L"EXCAVATOR", L"HOOKLIFT TRUCK", L"DIRT BIKE"};
static const char *kVehI18n[8] = {"val.auto", "veh.truck", "veh.loaders", "veh.hauler", "veh.dozer", "veh.excavator", "veh.hooklift", "veh.dirtbike"};
enum { B_OPT0 = 100, B_FX0 = 300 };  // option controls: B_OPT0 + tab * 40 + row * 4 + part; effects: B_FX0 + fx * 8 + column * 4 + part

static std::wstring iniGetW(const char *key, const wchar_t *def = L"") {
    wchar_t b[256];
    GetPrivateProfileStringW(L"vr", widen(key).c_str(), def, b, 256, modIni().c_str());
    return b;
}
static float iniGetF(const char *key, float def) {
    const std::wstring v = iniGetW(key);
    if (v.empty()) return def;
    return (float)_wtof(v.c_str());
}
static void iniSetF(const char *key, float v, bool oneDecimal) {
    wchar_t b[32];
    if (oneDecimal) swprintf(b, 32, L"%.1f", v); else swprintf(b, 32, L"%d", (int)(v + (v >= 0 ? 0.5f : -0.5f)));
    WritePrivateProfileStringW(L"vr", widen(key).c_str(), b, modIni().c_str());
}
static float fxDefault(int i, int col) {  // as the mod: first time from the older group settings; the joystick starts as the wheel
    if (col == 1) return iniGetF(kFxIni[i], fxDefault(i, 0));
    const char *grp = i <= 1 ? "ffb_spring_pct" : (i <= 5 ? "ffb_effects_pct" : "ffb_tool_pct");
    return iniGetF(grp, 100.0f);
}
static std::string fxKey(int i, int col) { return col == 0 ? std::string(kFxIni[i]) : std::string("ffb_stick_") + (kFxIni[i] + 4); }
static float fxGet(int i, int col) { return iniGetF(fxKey(i, col).c_str(), fxDefault(i, col)); }

static void cycleDevice(bool wheel, int dir) {
    // choices: auto, every device the mod found last time (vrprobe_ffb_devices.txt), none
    std::vector<std::wstring> opt{L""};
    if (FILE *f = _wfopen((workDir() + L"vrprobe_ffb_devices.txt").c_str(), L"rb")) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            std::string l = line;
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            if (!l.empty()) opt.push_back(widen(l));
        }
        fclose(f);
    }
    opt.push_back(L"none");
    const std::wstring cur = iniGetW(wheel ? "ffb_wheel" : "ffb_stick");
    size_t k = 0;
    for (size_t i = 0; i < opt.size(); i++) if (opt[i] == cur) { k = i; break; }
    const std::wstring nv = opt[(k + opt.size() + (dir < 0 ? opt.size() - 1 : 1)) % opt.size()];
    WritePrivateProfileStringW(L"vr", wheel ? L"ffb_wheel" : L"ffb_stick", nv.c_str(), modIni().c_str());
    setStatus(std::wstring(wheel ? i18n::trW("lc.st_wheel_prefix", L"Wheel: ") : i18n::trW("lc.st_stick_prefix", L"Joystick: ")) + (nv.empty() ? i18n::trWS("val.auto", L"auto") : (nv == L"none" ? i18n::trWS("val.none", L"none") : nv)) +
              (opt.size() <= 2 ? L"  " + i18n::trWS("lc.st_no_ffb_list", L"(no device list yet: start the game once with force feedback ON)") : L""));
}

static const FOpt *tabOpts(int tab, int &n) {
    if (tab == 0) { n = (int)(sizeof kSimOpts / sizeof kSimOpts[0]); return kSimOpts; }
    n = (int)(sizeof kFfbOpts / sizeof kFfbOpts[0]);
    return kFfbOpts;
}
static float optGet(const FOpt &o) {
    float def = o.def;
    if (strcmp(o.key, "ffb_stick_strength_pct") == 0) def = std::round(iniGetF("ffb_strength_pct", 70.0f) * iniGetF("ffb_stick_pct", 100.0f) / 100.0f);  // settings from before it had its own strength, as the mod
    return iniGetF(o.key, def);
}
static std::wstring optText(const FOpt &o) {
    const float v = optGet(o);
    wchar_t b[64];
    if (o.kind == K_F1) swprintf(b, 64, L"%.1f%s", v, o.unit);
    else if (o.kind == K_VEH) { int k = (int)v; if (k < 0 || k > 7) k = 0; return upper(i18n::trWS(kVehI18n[k], kVehLabel[k])); }
    else swprintf(b, 64, L"%d%s", (int)(v + 0.5f), wcscmp(o.unit, L" deg") == 0 ? (std::wstring(L" ") + i18n::trWS("unit.deg", L"deg")).c_str() : o.unit);
    return b;
}
// One step of an option: dir +1 / -1 (toggles and device lists ignore the sign of a click on their button).
static void optStep(const FOpt &o, int dir) {
    if (o.kind == K_WHEEL || o.kind == K_STICK) { cycleDevice(o.kind == K_WHEEL, dir); return; }
    float v = optGet(o);
    if (o.kind == K_TOG) v = v != 0.0f ? 0.0f : 1.0f;
    else if (o.kind == K_VEH) v = (float)(((int)v + 8 + dir) % 8);
    else {
        v += dir * o.step;
        if (o.kind == K_F1) v = std::round(v * 10.0f) / 10.0f; else v = std::round(v / o.step) * o.step;
        if (v < o.lo) v = o.lo;
        if (v > o.hi) v = o.hi;
    }
    iniSetF(o.key, v, o.kind == K_F1);
    std::wstring t = i18n::trWS(o.i18nL, o.label) + L": " + (o.kind == K_TOG ? (v != 0.0f ? i18n::trWS("lc.btn_on", L"ON") : i18n::trWS("lc.btn_off", L"OFF")) : optText(o));
    t += L"  " + (g_live.empty() ? i18n::trWS("flat.applies_start", L"(applies when the game starts)") : i18n::trWS("flat.applied_live", L"(applied in game)"));
    setStatus(t);
}
static void fxStep(int i, int col, int dir) {
    float v = fxGet(i, col) + dir * 10.0f;
    v = std::round(v / 10.0f) * 10.0f;
    if (v < 0) v = 0;
    if (v > 300) v = 300;
    iniSetF(fxKey(i, col).c_str(), v, false);
    setStatus(upper(i18n::trWS(kFxI18n[i], kFxLabel[i])) + (col ? i18n::trWS("flat.col_stick_sep", L", joystick: ") : i18n::trWS("flat.col_wheel_sep", L", wheel: ")) + std::to_wstring((int)v) + L" %  " + (g_live.empty() ? i18n::trWS("flat.applies_start", L"(applies when the game starts)") : i18n::trWS("flat.applied_live", L"(applied in game)")));
}
// ---------------------------------------------------------------- the window: index tabs on the left, one sheet per tab, launch buttons always in view
enum { T_START, T_KEYS, T_HEADSET, T_SIM, T_FFB, T_FX, T_MUSIC, T_TOOLS };
struct TabDef { int id; const char *i18nL, *i18nH; const wchar_t *label, *hint; };
static const TabDef kTabs[] = {
    {T_START, "ltab.start", "ltab.start_h", L"START", L"Everything the game needs, checked. Then launch."},
#ifndef DT_FLAT
    {T_KEYS, "ltab.keys", "ltab.keys_h", L"CONTROLS", L"Keys of the mod, and the mouse in the cab."},
    {T_HEADSET, "ltab.headset", "ltab.headset_h", L"HEADSET", L"How the game reaches your headset."},
#endif
    {T_SIM, "flat.tab_simhub", "ltab.sim_h", L"SIMHUB", L"Vehicle motion for SimHub and a motion rig."},
    {T_FFB, "flat.tab_ffb", "ltab.ffb_h", L"FORCE FEEDBACK", L"Forces on your wheel and joystick."},
    {T_FX, "flat.tab_effects", "ltab.fx_h", L"EFFECTS", L"How strong each force is, 0 to 300 %."},
#ifndef DT_FLAT
    {T_MUSIC, "ltab.music", "ltab.music_h", L"MUSIC", L"The music player and radio in the cab."},
#endif
    {T_TOOLS, "ltab.tools", "ltab.tools_h", L"TOOLS", L"Logs for a problem report, what is new, and removing the mod."},
};
static const int NTABS = (int)(sizeof kTabs / sizeof kTabs[0]);
static int g_tab = T_START;
static const TabDef &curTab() { for (auto &t : kTabs) if (t.id == g_tab) return t; return kTabs[0]; }
static void setTab(int id) { g_tab = id; g_capture = -1; g_hover = -1; }
static void stepTab(int dir) {
    int k = 0;
    for (int i = 0; i < NTABS; i++) if (kTabs[i].id == g_tab) k = i;
    setTab(kTabs[(k + NTABS + dir) % NTABS].id);
}

static const float PX = 206.0f, PY = 34.0f;           // the sheet of paper
static const float CX = PX + 28.0f, CR = W - 18.0f - 28.0f, CW = CR - CX;  // its content, left / right / width
static const float FY = H - 104.0f;                   // the rule above the status text and the launch buttons
static const float ROW = 56.0f;

static void dotLine(Graphics &g, float y) {
    Pen dots(cDot, 1.4f);
    dots.SetDashStyle(DashStyleDot);
    g.DrawLine(&dots, CX, y, CR, y);
}
// One setting: name and explanation on the left, room for a control of width cw on the right. Returns the next row's y.
static float row(Graphics &g, float y, float cw, const std::wstring &name, const std::wstring &expl, bool warn = false) {
    text(g, name, g_fam, fitPx(g, name, 15.0f, CW - cw - 16), FontStyleBold, cInk, CX, y + 2, CW - cw - 12);
    wrapped(g, expl, g_fam, 12.5f, warn ? FontStyleBold : FontStyleRegular, warn ? cRed : cGrey, CX, y + 20, CW - cw - 16, 2);
    dotLine(g, y + ROW - 3);
    return y + ROW;
}
static float toggleRow(Graphics &g, float y, int id, bool on, const std::wstring &name, const std::wstring &expl, bool warn = false) {
    stampButton(g, id, on ? i18n::trW("lc.btn_on", L"ON") : i18n::trW("lc.btn_off", L"OFF"), CR - 90, y + 12, 90, 28, on);
    return row(g, y, 90, name, expl, warn);
}
static float buttonRow(Graphics &g, float y, int id, const wchar_t *btn, const std::wstring &name, const std::wstring &expl, bool filled = false) {
    stampButton(g, id, btn, CR - 190, y + 12, 190, 28, filled);
    return row(g, y, 190, name, expl);
}
// a value with - and + buttons; the value box takes the mouse wheel
static void stepper(Graphics &g, int idBase, const std::wstring &val, float x, float y, float w) {
    stampButton(g, idBase + 1, L"\x2212", x, y, 28, 26, false);
    g_btns.push_back({idBase, RectF(x + 32, y, w - 64, 26)});
    GraphicsPath p;
    roundRect(p, x + 32, y, w - 64, 26, 5);
    SolidBrush fb(g_hover == idBase ? Color(255, 250, 244, 226) : Color(255, 246, 240, 222));
    g.FillPath(&fb, &p);
    Pen kp(cInk, 1.6f);
    g.DrawPath(&kp, &p);
    text(g, val, g_mono, 14.0f, FontStyleBold, cInk, x + 32, y + 4, w - 64, StringAlignmentCenter);
    stampButton(g, idBase + 2, L"+", x + w - 28, y, 28, 26, false);
}

static void paintStart(Graphics &g, float y) {
    for (auto &c : g_checks) {
        const Color col = c.state == 0 ? cGreen : (c.state == 1 ? cAmber : cRed);
        const std::wstring st = c.state == 0 ? i18n::trWS("lc.st_ok", L"OK") : (c.state == 1 ? i18n::trWS("lc.st_check", L"CHECK") : i18n::trWS("lc.st_missing", L"MISSING"));
        GraphicsState gs = g.Save();
        g.TranslateTransform(CX + 38, y + 26);
        g.RotateTransform(c.state == 0 ? -3.0f : 2.5f);
        Pen sp(col, 2.0f);
        GraphicsPath p;
        roundRect(p, -38, -11, 76, 22, 3);
        g.DrawPath(&sp, &p);
        const float px = fitPx(g, st, 13.0f, 74);
        text(g, st, g_fam, px, FontStyleBold, col, -38, -px * 0.55f, 76, StringAlignmentCenter);
        g.Restore(gs);
        const float tx = CX + 92, tw = CR - tx - (c.btn ? 182.0f : 0.0f);
        const float ny = c.hint.empty() ? y + 16 : y + 4;
        text(g, c.label, g_fam, fitPx(g, c.label, 15.0f, tw), FontStyleBold, cInk, tx, ny, tw + 4);
        if (!c.hint.empty()) {
            if (c.path) text(g, c.hint, g_mono, 12.0f, FontStyleRegular, cGrey, tx, y + 23, tw, StringAlignmentNear, true);
            else wrapped(g, c.hint, g_fam, 12.5f, FontStyleRegular, cGrey, tx, y + 22, tw, 2);
        }
        if (c.btn) {
            const wchar_t *bl = c.btn == B_BROWSE ? i18n::trW("lc.btn_browse", L"BROWSE") : c.btn == B_INSTALL ? i18n::trW("lc.btn_install_update", L"INSTALL AND UPDATE") : L"";
            for (auto &t : kTabs) if (c.btn == B_TAB0 + t.id) bl = i18n::trW(t.i18nL, t.label);
            stampButton(g, c.btn, bl, CR - 170, y + 12, 170, 28, c.state != 0 && (c.btn == B_BROWSE || c.btn == B_INSTALL));
        }
        y += ROW;
        dotLine(g, y - 3);
    }
#ifndef DT_FLAT
    wrapped(g, i18n::trWS("lc.launch_flat_hint", L"LAUNCH FLAT starts the game in flat mode on the monitor (the VR menu key shows the SimHub / FFB menu). The VR / flat key or button switches to VR."), g_fam, 12.0f, FontStyleRegular, cGrey, CX, y + 10, CW, 3);
#endif
}

#ifndef DT_FLAT
static void paintKeys(Graphics &g, float y) {
    text(g, i18n::trWS("lc.keybinds_hint", L"click a key, then press the new one  (Esc cancels)"), g_mono, 11.5f, FontStyleRegular, cGrey, CX, y, CW - 140);
    stampButton(g, B_RESET, i18n::trW("lc.btn_reset_keys", L"RESET KEYS"), CR - 130, y - 6, 130, 26, false);
    y += 30;
    for (int i = 0; i < NKEYS; i++, y += 36) {
        const std::wstring nm = keyRowLabel(g_keys[i]);
        const float kw = 190, kx = CR - kw, kh = 26;
        text(g, nm, g_fam, fitPx(g, nm, 15.0f, CW - kw - 16), FontStyleBold, cInk, CX, y + 4, CW - kw - 12);
        g_btns.push_back({B_KEY0 + i, RectF(kx, y, kw, kh)});
        const bool armed = g_capture == i, hot = g_hover == B_KEY0 + i;
        GraphicsPath p;
        roundRect(p, kx, y, kw, kh, 5);
        SolidBrush fb(armed ? Color(255, 248, 226, 220) : (hot ? Color(255, 250, 244, 226) : Color(255, 246, 240, 222)));
        g.FillPath(&fb, &p);
        Pen kp(armed ? cRed : cInk, armed ? 2.4f : 1.8f);
        g.DrawPath(&kp, &p);
        text(g, armed ? i18n::trWS("lc.press_a_key", L"PRESS A KEY...") : keyName(g_keys[i].vk), g_mono, 14.0f, FontStyleBold, armed ? cRed : cInk, kx, y + 4, kw, StringAlignmentCenter);
        dotLine(g, y + 31);
    }
    wrapped(g, i18n::trWS("lc.keybinds_pad_note", L"Controller, joystick and wheel buttons: set them in the VR menu (F4), Buttons tab (VR / flat switch: Bindings tab)."), g_fam, 12.0f, FontStyleRegular, cGrey, CX, y + 4, CW, 2);
    y += 50;
    dotLine(g, y - 3);
    toggleRow(g, y, B_MLOCK, g_mouseLock, i18n::trWS("lc.opt_mlock", L"LOCK MOUSE LOOK IN THE COCKPIT"), i18n::trWS("lc.opt_mlock_h", L"The mouse does not turn the view while driving in the cockpit (from the start; the mouse block key still toggles it)."));
}
static void paintHeadset(Graphics &g, float y) {
    std::wstring rt;
    bool ok = true;
    for (auto &c : g_checks) if (c.btn == B_TAB0 + T_HEADSET) { rt = c.label + (c.state ? L": " + i18n::trWS("lc.st_missing", L"MISSING") : L""); ok = c.state == 0; }
    if (!rt.empty()) { text(g, rt, g_fam, 13.0f, FontStyleBold, ok ? cGreen : cRed, CX, y, CW); y += 28; }
    y = toggleRow(g, y, B_XRFORCE, g_forceXr, i18n::trWS("lc.opt_force", L"FORCE STEAMVR AS THE OPENXR RUNTIME"), i18n::trWS("lc.opt_force_h", L"On: the game always uses SteamVR. Off: it uses your system's own OpenXR runtime, for example Virtual Desktop's."));
    y = toggleRow(g, y, B_MATCH, g_matchFov, i18n::trWS("lc.opt_match_fov", L"MATCH HEADSET PROJECTION"), i18n::trWS("lc.opt_match_fov_h", L"Use if you have double vision in-game."));
    toggleRow(g, y, B_OVR, g_useOvr, i18n::trWS("lc.opt_openvr", L"USE OPENVR INSTEAD OF OPENXR"), i18n::trWS("lc.opt_openvr_h", L"EXPERIMENTAL: no eye tracking (foveation stays centred). Menus, UI and loading screen are SteamVR overlays and may look off."), true);
}
static void paintMusic(Graphics &g, float y) {
    y = buttonRow(g, y, B_MUSDIR, i18n::trW("lc.btn_folder", L"FOLDER"), i18n::trWS("lc.opt_music", L"MUSIC PLAYER"),
                  (g_musFolder.empty() ? i18n::trWS("lc.opt_music_win_dir", L"Music: your Windows Music folder") : i18n::trFmtW("lc.opt_music_dir_fmt", L"Music: {0}", {g_musFolder})) + L". " + i18n::trWS("lc.opt_music_h", L"Media keys play / skip; more in the VR menu, Music tab."));
    buttonRow(g, y, B_RADIO, i18n::trW("lc.btn_edit", L"EDIT"), i18n::trWS("lc.btn_radio_stations", L"RADIO STATIONS"), i18n::trWS("lc.opt_radio_h", L"Opens your list of internet radio stations in Notepad, one per line."));
}
#endif

static void paintTools(Graphics &g, float y) {
    y = buttonRow(g, y, B_COLLECT, i18n::trW("lc.btn_collect_logs", L"COLLECT LOGS"), i18n::trWS("lc.opt_collect", L"REPORT A PROBLEM"), i18n::trWS("lc.opt_collect_h", L"Puts all logs in one zip on your desktop. Serial numbers and your Windows user name are left out."));
    y = buttonRow(g, y, B_LOG, i18n::trW("lc.btn_show_log", L"SHOW LOG"), i18n::trWS("lc.opt_log", L"LOG OF THE LAST GAME"), i18n::trWS("lc.opt_log_h", L"Opens vrprobe.log."));
#ifndef DT_FLAT
    y = toggleRow(g, y, B_DIAG, g_diagOff, i18n::trWS("lc.opt_diag", L"DISABLE DIAGNOSTICS"), i18n::trWS("lc.opt_diag_h", L"Stops the debug CSV traces and frame reports; vrprobe.log is still written. Keep this OFF when reporting a problem."));
#endif
    y = buttonRow(g, y, B_NEWS, i18n::trW("lc.btn_update_log", L"UPDATE LOG"), i18n::trWS("lc.opt_news", L"WHAT IS NEW"), i18n::trWS("lc.opt_news_h", L"What changed in every version."));
    buttonRow(g, y, B_UNINSTALL, i18n::trW("lc.btn_uninstall", L"UNINSTALL"), i18n::trWS("lc.opt_uninst", L"REMOVE THE MOD"), i18n::trWS("lc.opt_uninst_h", L"Takes the mod files out of the game folder. The game itself is not touched; you are asked about your settings."));
}

// what the game is doing, above the SimHub and force feedback settings
static float paintLive(Graphics &g, float y) {
    std::wstring st;
    Color c = cGrey;
    if (!g_gameRun) st = i18n::trWS("flat.game_not_run", L"Game not running: changes apply when it starts.");
#ifndef DT_FLAT
    else if (g_live.empty()) { st = i18n::trWS("lc.game_run_vr", L"Game running: change this in the VR menu now, it can overwrite changes made here."); c = cAmber; }
#endif
    else if (g_live.empty()) st = i18n::trWS("flat.game_not_flat", L"Game running, but not the Flat Earth Edition (started from the VR launcher or Steam?): changes apply on the next start.");
    else if (g_tab == T_SIM) {
        const std::string sh = liveVal("simhub"), veh = liveVal("vehicle");
        st = i18n::trWS("flat.in_game_prefix", L"In game: ") + (sh == "2" ? i18n::trWS("val.sim_sending", L"sending motion") : (sh == "1" ? i18n::trWS("val.sim_idle", L"idle, not in a vehicle") : i18n::trWS("flat.sim_off", L"SimHub output off"))) + (veh != "-" && !veh.empty() ? L" (" + widen(veh) + L")" : L"");
        c = sh == "2" ? cGreen : cGrey;
    } else {
        const std::string f = liveVal("ffb");
        const bool isOff = f == "Off";
        const bool dev = !isOff && !f.empty() && f.find(':') != std::string::npos;
        st = i18n::trWS("flat.in_game_ffb_prefix", L"In game: force feedback ") + (isOff ? i18n::trWS("val.off", L"Off") : widen(f));
        c = dev ? cGreen : (isOff ? cGrey : cAmber);
    }
    float w = CW;
#ifdef DT_FLAT
    if (g_tab == T_FFB) {
        stampButton(g, B_FFBTEST, liveVal("test") == "1" ? i18n::trW("flat.btn_testing", L"TESTING...") : i18n::trW("flat.btn_test_forces", L"TEST FORCES"), CR - 140, y - 4, 140, 26, false);
        w -= 152;
    }
#endif
    wrapped(g, st, g_fam, 12.0f, FontStyleBold, c, CX, y - 4, w, 2);
    return y + 32;
}
static void paintOpts(Graphics &g, float y, int set) {
    int n = 0;
    const FOpt *o = tabOpts(set, n);
    for (int r = 0; r < n; r++) {
        const int id = B_OPT0 + set * 40 + r * 4;
        const std::wstring name = i18n::trWS(o[r].i18nL, o[r].label), expl = i18n::trWS(o[r].i18nH, o[r].hint);
        if (o[r].kind == K_TOG) { y = toggleRow(g, y, id, iniGetF(o[r].key, o[r].def) != 0.0f, name, expl); continue; }
        const float cw = 230;
        if (o[r].kind == K_WHEEL || o[r].kind == K_STICK) {
            std::wstring v = iniGetW(o[r].key);
            v = v.empty() ? upper(i18n::trWS("val.auto", L"AUTO")) : (v == L"none" ? upper(i18n::trWS("val.none", L"NONE")) : v);
            if (v.size() > 26) v = v.substr(0, 25) + L"\x2026";
            stampButton(g, id, v.c_str(), CR - cw, y + 12, cw, 28, false);
        } else stepper(g, id, optText(o[r]), CR - cw, y + 13, cw);
        y = row(g, y, cw, name, expl);
    }
    if (set == 0) y = buttonRow(g, y, B_SIMDEF, i18n::trW("lc.btn_install_short", L"INSTALL"), i18n::trWS("lc.opt_simdef", L"INSTALL SIMHUB DEFINITION"), i18n::trWS("lc.opt_simdef_h", L"Copies the Dirt Town SimHub definition and icon to a folder you choose. The SimHub profiles are placeholders."));
#ifndef DT_FLAT
    if (set == 0) toggleRow(g, y, B_HIDESIM, g_hideSim, i18n::trWS("lc.opt_hide_sim", L"HIDE SIMHUB TAB"), i18n::trWS("lc.opt_hide_sim_h", L"Leaves the SimHub tab out of the VR menu (applies next time the game starts; the monitor menu in flat play keeps it)."));
    else toggleRow(g, y, B_HIDEFFB, g_hideFfb, i18n::trWS("lc.opt_hide_ffb", L"HIDE FFB AND FFB FX TABS"), i18n::trWS("lc.opt_hide_ffb_h", L"Leaves both force feedback tabs out of the VR menu (applies next time the game starts; the monitor menu in flat play keeps them)."));
#endif
}
static void paintFx(Graphics &g, float y) {
    text(g, upper(i18n::trWS("val.wheel", L"WHEEL")), g_fam, 13.0f, FontStyleBold, cRed, CR - 290, y, 140, StringAlignmentCenter);
    text(g, upper(i18n::trWS("val.joystick", L"JOYSTICK")), g_fam, 13.0f, FontStyleBold, cRed, CR - 140, y, 140, StringAlignmentCenter);
    y += 24;
    for (int i = 0; i < 10; i++, y += 38) {
        const std::wstring nm = upper(i18n::trWS(kFxI18n[i], kFxLabel[i]));
        text(g, nm, g_fam, fitPx(g, nm, 14.0f, CW - 306), FontStyleBold, cInk, CX, y + 5, CW - 300);
        for (int col = 0; col < 2; col++) stepper(g, B_FX0 + i * 8 + col * 4, std::to_wstring((int)(fxGet(i, col) + 0.5f)) + L" %", CR - 290 + col * 150, y + 2, 140);
        dotLine(g, y + 33);
    }
}

// a click (dir +1, right click -1) or a wheel notch on a tab or a setting of the tables above; false: not one of them
static bool optClick(int id, int dir) {
    if (id >= B_TAB0 && id <= B_TAB0 + T_TOOLS) { setTab(id - B_TAB0); return true; }
    if (id == B_FFBTEST) {
        if (g_live.empty()) { setStatus(i18n::trWS("flat.st_start_first", L"Start the game from this launcher first: the test runs in the game."), true); return true; }
        if (FILE *f = _wfopen((workDir() + L"vrprobe_ffbtest.req").c_str(), L"wb")) fclose(f);
        setStatus(iniGetF("ffb_on", 0) != 0.0f ? i18n::trWS("flat.st_test_sent", L"Force test: push right, push left, rumble.") : i18n::trWS("flat.st_ffb_off", L"Force feedback is OFF: turn it on first."), iniGetF("ffb_on", 0) == 0.0f);
        return true;
    }
    if (id >= B_FX0 && id < B_FX0 + 80) {
        const int k = id - B_FX0, i = k / 8, col = (k % 8) / 4, part = k % 4;
        fxStep(i, col, part == 1 ? -1 : (part == 2 ? 1 : dir));
        return true;
    }
    if (id >= B_OPT0 && id < B_OPT0 + 80) {
        const int k = id - B_OPT0, set = k / 40, r = (k % 40) / 4, part = k % 4;
        int n = 0;
        const FOpt *o = tabOpts(set, n);
        if (r >= n) return false;
        optStep(o[r], part == 1 ? -1 : (part == 2 ? 1 : dir));
        return true;
    }
    return false;
}

// a small card on the board (language, update log)
static void boardButton(Graphics &g, int id, const std::wstring &label, float y) {
    g_btns.push_back({id, RectF(18, y, PX - 34, 28)});
    GraphicsPath p;
    roundRect(p, 18, y, PX - 34, 28, 4);
    SolidBrush b(g_hover == id ? cPaper : Color(255, 200, 189, 163));
    g.FillPath(&b, &p);
    const float px = fitPx(g, label, 13.0f, PX - 44);
    text(g, label, g_fam, px, FontStyleBold, cInk, 18, y + (28 - px * 1.0f) / 2, PX - 34, StringAlignmentCenter);
}

static void paint(HDC hdc) {
    const int pw = (int)(W * g_scale), ph = (int)(H * g_scale);
    Bitmap bmp(pw, ph, PixelFormat32bppPARGB);
    Graphics g(&bmp);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);
    g.ScaleTransform(g_scale, g_scale);
    g_btns.clear();

    // clipboard board, paper sheet
    SolidBrush board(cBoard), shadow(Color(90, 0, 0, 0)), paper(cPaper);
    g.FillRectangle(&board, 0.0f, 0.0f, W, H);
    g.FillRectangle(&shadow, PX + 6, PY + 8, W - 18 - PX, H - 14 - PY);

    // name, version and the index tabs
    const Color cream(255, 238, 231, 208), dim(255, 190, 178, 152);
    text(g, L"DIRT TOWN", g_fam, 30.0f, FontStyleBold, cream, 18, 24, PX - 20);
#ifdef DT_FLAT
    const std::wstring sub = i18n::trWS("lc.sub_flat", L"SIMHUB & FORCE FEEDBACK");
#else
    const std::wstring sub = L"VR  \x00B7  " + i18n::trWS("lc.sub_vr", L"LAUNCHER & SETUP");
#endif
    text(g, sub, g_fam, fitPx(g, sub, 13.0f, PX - 38), FontStyleBold, cream, 20, 60, PX - 26);
    text(g, std::wstring(LAUNCHER_VERSION) + L" \x00B7 " + i18n::trWS("panel.mod_by_laffer", L"MOD BY LAFFER"), g_mono, 10.5f, FontStyleRegular, dim, 20, 80, PX - 22);
    int worst = 0;
    for (auto &c : g_checks) if (c.state > worst) worst = c.state;
    for (int pass = 0; pass < 2; pass++) {  // the open tab last, on top of the sheet
        float y = 112;
        for (auto &t : kTabs) {
            const bool on = g_tab == t.id;
            const int id = B_TAB0 + t.id;
            if (on == (pass == 1)) {
                g_btns.push_back({id, RectF(on ? 14.0f : 22.0f, y, PX - (on ? 14.0f : 22.0f), 40)});
                const float x = on ? 14.0f : 22.0f;
                GraphicsPath p;
                p.AddArc(x, y, 12.0f, 12.0f, 180, 90);
                p.AddLine(PX + 4, y, PX + 4, y + 40);
                p.AddArc(x, y + 28, 12.0f, 12.0f, 90, 90);
                p.CloseFigure();
                SolidBrush b(on ? cPaper : (g_hover == id ? Color(255, 222, 212, 186) : Color(255, 200, 189, 163)));
                g.FillPath(&b, &p);
                if (on) { SolidBrush mark(cRed); g.FillRectangle(&mark, x + 6, y + 9, 4.0f, 22.0f); }
                const std::wstring nm = i18n::trWS(t.i18nL, t.label);
                const float px = fitPx(g, nm, 15.0f, PX - x - 34);
                text(g, nm, g_fam, px, FontStyleBold, cInk, x + 16, y + (40 - px * 1.0f) / 2, PX - x - 28);
                if (t.id == T_START && worst) { SolidBrush dot(worst == 2 ? cRed : cAmber); g.FillEllipse(&dot, PX - 20, y + 15, 10.0f, 10.0f); }
            }
            y += 46;
        }
        if (!pass) g.FillRectangle(&paper, PX, PY, W - 18 - PX, H - 14 - PY);
    }
    if (g_updReady) stampButton(g, B_UPDATE, i18n::trFmtW("lc.btn_update_to", L"UPDATE TO {0}", {g_updTag}).c_str(), 18, H - 96, PX - 34, 34, true);
    boardButton(g, B_LANG, i18n::trWS("lc.btn_lang_prefix", L"LANG: ") + i18n::upperW(i18n::curName()), H - 48);

    // metal clip
    const float mx = PX + (W - 18 - PX) / 2;
    GraphicsPath clip;
    roundRect(clip, mx - 66, 10, 132, 40, 8);
    SolidBrush clipB(Color(255, 150, 148, 142)), clipD(Color(255, 96, 94, 90));
    g.FillPath(&clipB, &clip);
    Pen clipP(Color(255, 96, 94, 90), 2.0f);
    g.DrawPath(&clipP, &clip);
    g.FillRectangle(&clipD, mx - 40, 23.0f, 80.0f, 7.0f);

    // heading of the tab
    const TabDef &t = curTab();
    text(g, i18n::trWS(t.i18nL, t.label), g_fam, 30.0f, FontStyleBold, cInk, CX - 2, 54, CW - 170);
    text(g, i18n::trWS(t.i18nH, t.hint), g_fam, 13.0f, FontStyleRegular, cGrey, CX, 92, CW - 150);
#ifdef DT_FLAT
    const bool stamp = true;
    const std::wstring s1 = i18n::trWS("lc.stamp_flat_1", L"FLAT EARTH"), s2 = i18n::trWS("lc.stamp_flat_2", L"EDITION");
#else
    const bool stamp = g_tab == T_START && worst == 0;  // stamped once everything on the list is in order
    const std::wstring s1 = i18n::trWS("lc.stamp_vr", L"VR READY"), s2;
#endif
    if (stamp) {  // red, a little crooked
        GraphicsState st = g.Save();
        g.TranslateTransform(CR - 66, 82);
        g.RotateTransform(-6.0f);
        Pen sp(cRed, 3.0f);
        GraphicsPath p;
        roundRect(p, -64, -22, 128, 44, 5);
        g.DrawPath(&sp, &p);
        const float px = fitPx(g, s1, s2.empty() ? 22.0f : 18.0f, 122);
        text(g, s1, g_fam, px, FontStyleBold, cRed, -64, s2.empty() ? -px * 0.55f : -20.0f, 128, StringAlignmentCenter);
        if (!s2.empty()) text(g, s2, g_fam, 13.0f, FontStyleBold, cRed, -64, 1, 128, StringAlignmentCenter);
        g.Restore(st);
    }
    Pen rule1(cInk, 2.5f), rule2(cInk, 1.0f);
    g.DrawLine(&rule1, CX, 116.0f, CR, 116.0f);
    g.DrawLine(&rule2, CX, 121.0f, CR, 121.0f);

    const float y = 132;
    switch (g_tab) {
#ifndef DT_FLAT
        case T_KEYS: paintKeys(g, y + 6); break;
        case T_HEADSET: paintHeadset(g, y + 2); break;
        case T_MUSIC: paintMusic(g, y); break;
#endif
        case T_SIM: paintOpts(g, paintLive(g, y + 4), 0); break;
        case T_FFB: paintOpts(g, paintLive(g, y + 4), 1); break;
        case T_FX: paintFx(g, paintLive(g, y + 4)); break;
        case T_TOOLS: paintTools(g, y); break;
        default: paintStart(g, y); break;
    }

    // status and launch, on every tab
    g.DrawLine(&rule2, CX, FY, CR, FY);
    float bx = CR - 160;
    stampButton(g, B_LAUNCH, i18n::trW("lc.btn_launch", L"LAUNCH"), bx, FY + 18, 160, 50, true);
#ifndef DT_FLAT
    bx -= 158;
    stampButton(g, B_LAUNCHFLAT, i18n::trW("lc.btn_launch_flat", L"LAUNCH FLAT"), bx, FY + 18, 148, 50, false);
#endif
    wrapped(g, g_status.empty() ? i18n::trWS("lc.st_ready", L"Ready.") : g_status, g_mono, 11.5f, FontStyleRegular, g_statusRed ? cRed : cGrey, CX, FY + 12, bx - CX - 16, 5);

    Graphics wg(hdc);
    wg.DrawImage(&bmp, 0, 0, pw, ph);
}

// ---------------------------------------------------------------- update log window
// Separate scrollable window listing what changed in every version, newest first, read from CHANGELOG.md next to the launcher
// (only the "## v..." sections; the development notes before them are skipped).
struct NewsItem { int kind; std::wstring t; float h; };  // kind: 0 title, 1 version heading, 2 sub heading, 3 text, 4 bullet, 5 sub bullet
static std::vector<NewsItem> g_news;
static HWND g_newsWnd = nullptr;
static int g_newsPos = 0, g_newsTotal = 0;
static float g_newsLayoutW = 0.0f;
static bool g_newsLoaded = false;

static std::wstring utf8w(const std::string &s) {
    if (s.empty()) return L"";
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

static std::wstring stripMd(const std::wstring &s) {
    std::wstring o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == L'`') continue;
        if (s[i] == L'*' && i + 1 < s.size() && s[i + 1] == L'*') { i++; continue; }
        o.push_back(s[i]);
    }
    return o;
}

static void loadNews() {
    g_newsLoaded = true;
    g_news.clear();
    std::string data;
    const std::wstring cand[2] = {g_exeDir + L"CHANGELOG.md", workDir() + L"CHANGELOG.md"};
    for (int i = 0; i < 2 && data.empty(); i++) {
        FILE *f = _wfopen(cand[i].c_str(), L"rb");
        if (!f) continue;
        char buf[8192];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.append(buf, n);
        fclose(f);
    }
    g_news.push_back({0, i18n::trWS("lc.news_title", L"UPDATE LOG"), 0.0f});
    if (data.empty()) {
        g_news.push_back({3, i18n::trWS("lc.news_missing", L"CHANGELOG.md was not found next to the launcher. Keep it in the same folder as the launcher to see what changed in each version."), 0.0f});
        return;
    }
    // sections in file order (oldest first), then shown newest first
    std::vector<std::vector<NewsItem>> secs;
    bool inVer = false;
    size_t pos = 0;
    while (pos <= data.size()) {
        size_t e = data.find('\n', pos);
        if (e == std::string::npos) e = data.size();
        std::string ln = data.substr(pos, e - pos);
        pos = e + 1;
        while (!ln.empty() && (ln.back() == '\r' || ln.back() == ' ')) ln.pop_back();
        if (ln.empty()) continue;
        if (ln.compare(0, 3, "## ") == 0) {
            inVer = ln.size() > 4 && ln[3] == 'v' && ln[4] >= '0' && ln[4] <= '9';
            if (inVer) secs.push_back({{1, stripMd(utf8w(ln.substr(3))), 0.0f}});
            continue;
        }
        if (!inVer || secs.empty()) continue;
        if (ln.compare(0, 4, "### ") == 0) secs.back().push_back({2, stripMd(utf8w(ln.substr(4))), 0.0f});
        else if (ln.compare(0, 2, "- ") == 0) secs.back().push_back({4, stripMd(utf8w(ln.substr(2))), 0.0f});
        else if (ln.compare(0, 4, "  - ") == 0 || ln.compare(0, 4, "    ") == 0) {
            size_t k = ln.find_first_not_of(' ');
            std::string r = ln.substr(k);
            if (r.compare(0, 2, "- ") == 0) r = r.substr(2);
            secs.back().push_back({5, stripMd(utf8w(r)), 0.0f});
        } else secs.back().push_back({3, stripMd(utf8w(ln)), 0.0f});
    }
    for (size_t i = secs.size(); i-- > 0;)
        for (auto &it : secs[i]) g_news.push_back(it);
    if (secs.empty()) g_news.push_back({3, i18n::trWS("lc.news_empty", L"No version sections found in CHANGELOG.md."), 0.0f});
}

static Font newsFont(int kind) {
    const float s = g_scale;
    switch (kind) {
        case 0: return Font(g_fam, 34.0f * s, FontStyleBold, UnitPixel);
        case 1: return Font(g_fam, 22.0f * s, FontStyleBold, UnitPixel);
        case 2: return Font(g_fam, 15.0f * s, FontStyleBold, UnitPixel);
        default: return Font(g_fam, 14.0f * s, FontStyleRegular, UnitPixel);
    }
}

static float newsIndent(int kind) { return (kind == 4 ? 18.0f : (kind == 5 ? 40.0f : 0.0f)) * g_scale; }

static void newsLayout(Graphics &g, float width) {
    const float s = g_scale, margin = 28.0f * s;
    float y = 18.0f * s;
    for (size_t i = 0; i < g_news.size(); i++) {
        NewsItem &it = g_news[i];
        Font f = newsFont(it.kind);
        StringFormat sf;
        const float tw = width - 2.0f * margin - newsIndent(it.kind);
        RectF box;
        g.MeasureString(it.t.c_str(), -1, &f, RectF(0, 0, tw > 40.0f ? tw : 40.0f, 100000.0f), &sf, &box);
        float pre = 0.0f, post = 0.0f;
        if (it.kind == 0) post = 10.0f * s;
        else if (it.kind == 1) { pre = (i > 1 ? 26.0f : 6.0f) * s; post = 12.0f * s; }
        else if (it.kind == 2) { pre = 8.0f * s; post = 4.0f * s; }
        else post = 5.0f * s;
        it.h = pre + box.Height + post;
        y += it.h;
    }
    g_newsTotal = (int)(y + 24.0f * s);
    g_newsLayoutW = width;
}

static void newsScrollInfo(HWND h) {
    RECT rc;
    GetClientRect(h, &rc);
    const int page = rc.bottom - rc.top;
    const int maxPos = g_newsTotal > page ? g_newsTotal - page : 0;
    if (g_newsPos > maxPos) g_newsPos = maxPos;
    if (g_newsPos < 0) g_newsPos = 0;
    SCROLLINFO si{};
    si.cbSize = sizeof si;
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = g_newsTotal > 0 ? g_newsTotal - 1 : 0;
    si.nPage = (UINT)page;
    si.nPos = g_newsPos;
    SetScrollInfo(h, SB_VERT, &si, TRUE);
}

static void newsPaint(HWND h, HDC dc) {
    RECT rc;
    GetClientRect(h, &rc);
    const int pw = rc.right - rc.left, ph = rc.bottom - rc.top;
    if (pw < 4 || ph < 4) return;
    Bitmap bmp(pw, ph, PixelFormat32bppARGB);
    Graphics g(&bmp);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    if (g_newsLayoutW != (float)pw) { newsLayout(g, (float)pw); newsScrollInfo(h); }
    SolidBrush paper(cPaper), ink(cInk), red(cRed), grey(cGrey);
    g.FillRectangle(&paper, 0, 0, pw, ph);
    const float s = g_scale, margin = 28.0f * s;
    float y = 18.0f * s - (float)g_newsPos;
    Pen rule(cInk, 1.5f);
    for (size_t i = 0; i < g_news.size(); i++) {
        const NewsItem &it = g_news[i];
        const float top = y;
        y += it.h;
        if (y < -4.0f || top > (float)ph) continue;
        Font f = newsFont(it.kind);
        StringFormat sf;
        float pre = 0.0f;
        if (it.kind == 1) pre = (i > 1 ? 26.0f : 6.0f) * s;
        else if (it.kind == 2) pre = 8.0f * s;
        const float ind = newsIndent(it.kind);
        const float tw = (float)pw - 2.0f * margin - ind;
        const SolidBrush *br = it.kind == 1 ? &red : (it.kind == 2 ? &grey : &ink);
        g.DrawString(it.t.c_str(), -1, &f, RectF(margin + ind, top + pre, tw > 40.0f ? tw : 40.0f, 100000.0f), &sf, br);
        if (it.kind == 1) g.DrawLine(&rule, margin, y - 7.0f * s, (float)pw - margin, y - 7.0f * s);
        if (it.kind == 4 || it.kind == 5) {
            const float cy = top + 9.0f * s;
            g.FillEllipse(&ink, margin + ind - 12.0f * s, cy, 4.5f * s, 4.5f * s);
        }
    }
    Graphics wg(dc);
    wg.DrawImage(&bmp, 0, 0, pw, ph);
}

static LRESULT CALLBACK newsProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto scrollTo = [&](int p) { g_newsPos = p; newsScrollInfo(h); InvalidateRect(h, nullptr, FALSE); };
    RECT rc;
    GetClientRect(h, &rc);
    const int page = rc.bottom - rc.top, line = (int)(40.0f * g_scale);
    switch (m) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            newsPaint(h, dc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_SIZE: g_newsLayoutW = 0.0f; InvalidateRect(h, nullptr, FALSE); return 0;
        case WM_MOUSEWHEEL: scrollTo(g_newsPos - (int)((short)HIWORD(w)) * line / WHEEL_DELTA); return 0;
        case WM_VSCROLL: {
            SCROLLINFO si{};
            si.cbSize = sizeof si;
            si.fMask = SIF_ALL;
            GetScrollInfo(h, SB_VERT, &si);
            int p = g_newsPos;
            switch (LOWORD(w)) {
                case SB_LINEUP: p -= line; break;
                case SB_LINEDOWN: p += line; break;
                case SB_PAGEUP: p -= page - line; break;
                case SB_PAGEDOWN: p += page - line; break;
                case SB_TOP: p = 0; break;
                case SB_BOTTOM: p = g_newsTotal; break;
                case SB_THUMBTRACK: case SB_THUMBPOSITION: p = si.nTrackPos; break;
            }
            scrollTo(p);
            return 0;
        }
        case WM_KEYDOWN:
            switch (w) {
                case VK_UP: scrollTo(g_newsPos - line); return 0;
                case VK_DOWN: scrollTo(g_newsPos + line); return 0;
                case VK_PRIOR: scrollTo(g_newsPos - (page - line)); return 0;
                case VK_NEXT: scrollTo(g_newsPos + (page - line)); return 0;
                case VK_HOME: scrollTo(0); return 0;
                case VK_END: scrollTo(g_newsTotal); return 0;
                case VK_ESCAPE: DestroyWindow(h); return 0;
            }
            break;
        case WM_DESTROY: g_newsWnd = nullptr; return 0;  // the launcher keeps running
    }
    return DefWindowProcW(h, m, w, l);
}

static void showNews() {
    if (g_newsWnd) { ShowWindow(g_newsWnd, SW_RESTORE); SetForegroundWindow(g_newsWnd); return; }
    if (!g_newsLoaded) loadNews();
    static bool reg = false;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = newsProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"DirtTownVRUpdateLog";
        RegisterClassW(&wc);
        reg = true;
    }
    RECT mr;
    GetWindowRect(g_hwnd, &mr);
    const int ww = (int)(640.0f * g_scale), wh = (int)(780.0f * g_scale);
    g_newsPos = 0;
    g_newsLayoutW = 0.0f;
    g_newsWnd = CreateWindowW(L"DirtTownVRUpdateLog", i18n::trW("lc.news_wnd_title", L"Dirt Town VR - update log"), WS_OVERLAPPEDWINDOW | WS_VSCROLL | WS_VISIBLE, mr.left + 40, mr.top + 30, ww, wh, g_hwnd, nullptr, inst, nullptr);
    if (g_newsWnd) SetFocus(g_newsWnd);
}

// ---------------------------------------------------------------- window
static int hit(int px, int py) {
    const float x = px / g_scale, y = py / g_scale;
    for (auto &b : g_btns) if (x >= b.r.X && x <= b.r.X + b.r.Width && y >= b.r.Y && y <= b.r.Y + b.r.Height) return b.id;
    return -1;
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            paint(dc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_UPD:
            if (w == 1) setStatus(i18n::trWS("lc.st_upd_dl", L"A newer version is out on GitHub: downloading it..."));
            else if (w == 2) { g_updReady = true; setStatus(i18n::trFmtW("lc.st_upd_ready", L"Version {0} is downloaded: press UPDATE TO {0} (bottom left) to install it.", {g_updTag})); }
            else if (w == 3) setStatus(i18n::trWS("lc.st_upd_fail", L"A newer version is out, but the download failed. Get it from github.com/Laffer/DirtTownVR/releases."), true);
            else if (w == 4) setStatus(i18n::trFmtW("lc.st_upd_refused", L"Update refused ({0}): not a genuine release?", {g_updWhy}), true);
            return 0;
        case WM_TIMER:
            if (g_capture < 0) { refresh(); InvalidateRect(h, nullptr, FALSE); }
            return 0;
        case WM_MOUSEMOVE: {
            const int id = hit((short)LOWORD(l), (short)HIWORD(l));
            if (id != g_hover) { g_hover = id; SetCursor(LoadCursorW(nullptr, id >= 0 ? MAKEINTRESOURCEW(32649) : MAKEINTRESOURCEW(32512))); InvalidateRect(h, nullptr, FALSE); }
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT) { SetCursor(LoadCursorW(nullptr, g_hover >= 0 ? MAKEINTRESOURCEW(32649) : MAKEINTRESOURCEW(32512))); return TRUE; }
            break;
        case WM_LBUTTONDOWN: {
            const int id = hit((short)LOWORD(l), (short)HIWORD(l));
            if (id < 0) { if (g_capture >= 0) { g_capture = -1; InvalidateRect(h, nullptr, FALSE); } return 0; }
            if (optClick(id, 1)) { InvalidateRect(h, nullptr, FALSE); return 0; }
            if (id >= B_KEY0 && id < B_KEY0 + NKEYS) { g_capture = id - B_KEY0; setStatus(i18n::trFmtW("lc.st_press_new_key", L"Press the new key for {0}. Esc cancels.", {keyRowLabel(g_keys[g_capture])})); SetFocus(h); return 0; }
            g_capture = -1;
            if (id == B_LANG) {
                const auto langs = i18n::listLanguages(langDirs());
                size_t k = 0;
                for (size_t i = 0; i < langs.size(); i++) if (langs[i].code == i18n::curCode()) { k = i; break; }
                const auto &next = langs[(k + 1) % langs.size()];
                i18n::load(next.code, langDirs());
                saveLang(next.code);
                if (!g_gameDir.empty() && hasModFiles(g_gameDir)) copyLangDir(g_gameDir);
                g_newsLoaded = false;
                refresh();
                setStatus(i18n::trFmtW("lc.st_lang_changed", L"Language: {0} (saved for the launcher and the in-game VR menu).", {i18n::curName()}));
                return 0;
            }
            if (id == B_BROWSE) doBrowse();
            else if (id == B_INSTALL) doInstall();
            else if (id == B_UNINSTALL) doUninstall();
            else if (id == B_LOG) doLog();
            else if (id == B_COLLECT) doCollect();
            else if (id == B_LAUNCH || id == B_LAUNCHFLAT) {
                doLaunch(id == B_LAUNCHFLAT);
                if (g_gameDir.empty() || g_modDir.empty()) setTab(T_START);  // what is missing is listed there
            }
            else if (id == B_RESET) doReset();
            else if (id == B_NEWS) showNews();
            else if (id == B_UPDATE) applyUpdate();
            else if (id == B_SIMDEF) doSimDef();
            else if (id == B_MUSDIR) doMusicFolder();
            else if (id == B_RADIO) doRadio();
            else if (id == B_MATCH) {
                g_matchFov = !g_matchFov;
                WritePrivateProfileStringW(L"vr", L"match_headset_fov", g_matchFov ? L"1" : L"0", modIni().c_str());
                setStatus(i18n::trWS(g_matchFov ? "lc.st_match_on" : "lc.st_match_off", g_matchFov ? L"Match headset projection ON (applies next time the game starts)." : L"Match headset projection OFF (applies next time the game starts)."));
            }
            else if (id == B_HIDESIM || id == B_HIDEFFB) {
                bool &v = id == B_HIDESIM ? g_hideSim : g_hideFfb;
                v = !v;
                WritePrivateProfileStringW(L"vr", id == B_HIDESIM ? L"menu_hide_simhub" : L"menu_hide_ffb", v ? L"1" : L"0", modIni().c_str());
                setStatus(i18n::trWS(id == B_HIDESIM ? (v ? "lc.st_hidesim_on" : "lc.st_hidesim_off") : (v ? "lc.st_hideffb_on" : "lc.st_hideffb_off"),
                                     id == B_HIDESIM ? (v ? L"SimHub tab hidden in the VR menu (applies next time the game starts)." : L"SimHub tab shown in the VR menu (applies next time the game starts).")
                                                     : (v ? L"FFB and FFB fx tabs hidden in the VR menu (applies next time the game starts)." : L"FFB and FFB fx tabs shown in the VR menu (applies next time the game starts).")));
            }
            else if (id == B_MLOCK) {
                g_mouseLock = !g_mouseLock;
                WritePrivateProfileStringW(L"vr", L"cockpit_mouse_lock", g_mouseLock ? L"1" : L"0", modIni().c_str());
                setStatus(i18n::trWS(g_mouseLock ? "lc.st_mlock_on" : "lc.st_mlock_off", g_mouseLock ? L"Mouse look locked in the cockpit (applies next time the game starts; also in the VR menu, 1st pers. tab)." : L"Mouse look in the cockpit unlocked (applies next time the game starts)."));
            }
            else if (id == B_DIAG) {
                g_diagOff = !g_diagOff;
                WritePrivateProfileStringW(L"vr", L"diagnostics", g_diagOff ? L"0" : L"1", modIni().c_str());
                setStatus(i18n::trWS(g_diagOff ? "lc.st_diag_off" : "lc.st_diag_on", g_diagOff ? L"Diagnostics OFF: no debug traces (applies next time the game starts)." : L"Diagnostics ON (applies next time the game starts)."));
            }
            else if (id == B_OVR) {
                g_useOvr = !g_useOvr;
                WritePrivateProfileStringW(L"vr", L"backend_openvr", g_useOvr ? L"1" : L"0", modIni().c_str());
                setStatus(i18n::trWS(g_useOvr ? "lc.st_ovr_on" : "lc.st_ovr_off", g_useOvr ? L"OpenVR backend ON (applies next time the game starts). Needs openvr_api.dll next to vrprobe.dll: press INSTALL AND UPDATE." : L"OpenXR backend (default) ON (applies next time the game starts)."));
            }
            else if (id == B_XRFORCE) {
                g_forceXr = !g_forceXr;
                WritePrivateProfileStringW(L"launcher", L"force_steamvr_openxr", g_forceXr ? L"1" : L"0", launcherIni().c_str());
                refresh();
                setStatus(i18n::trWS(g_forceXr ? "lc.st_force_on" : "lc.st_force_off", g_forceXr ? L"The game will use SteamVR's OpenXR runtime." : L"The game will use the system's default OpenXR runtime."));
            }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_RBUTTONDOWN: {  // one step down
            const int id = hit((short)LOWORD(l), (short)HIWORD(l));
            if (id >= B_OPT0 && optClick(id, -1)) InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            POINT pt = {(short)LOWORD(l), (short)HIWORD(l)};
            ScreenToClient(h, &pt);
            const int id = hit(pt.x, pt.y);
            bool ok = id >= B_FX0 && id < B_FX0 + 80;
            if (id >= B_OPT0 && id < B_OPT0 + 80) {  // value boxes only (not toggles or device lists)
                int n = 0;
                const FOpt *o = tabOpts((id - B_OPT0) / 40, n);
                const int r = ((id - B_OPT0) % 40) / 4;
                ok = r < n && o[r].kind != K_TOG && o[r].kind != K_WHEEL && o[r].kind != K_STICK;
            }
            if (ok && optClick(id, GET_WHEEL_DELTA_WPARAM(w) > 0 ? 1 : -1)) InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            const int vk = (int)w;
            if (g_capture < 0) {  // the tabs from the keyboard
                const bool ctab = vk == VK_TAB && GetKeyState(VK_CONTROL) < 0;
                if (m != WM_KEYDOWN || !(ctab || vk == VK_UP || vk == VK_DOWN)) break;
                stepTab(vk == VK_UP || (ctab && GetKeyState(VK_SHIFT) < 0) ? -1 : 1);
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
            if (vk == VK_ESCAPE) { g_capture = -1; setStatus(i18n::trWS("lc.st_cancelled", L"Cancelled.")); return 0; }
            if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN || vk == VK_CAPITAL || vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON) return 0;
            for (int i = 0; i < NKEYS; i++)
                if (i != g_capture && g_keys[i].vk == vk) { setStatus(i18n::trFmtW("lc.st_key_used", L"That key is already used for {0}.", {keyRowLabel(g_keys[i])}), true); return 0; }
            g_keys[g_capture].vk = vk;
            saveKey(g_keys[g_capture]);
            const std::wstring nm = keyRowLabel(g_keys[g_capture]);
            g_capture = -1;
            setStatus(i18n::trFmtW("lc.st_key_set", L"{0} set to {1}.", {nm, keyName(vk)}));
            return 0;
        }
        case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int show) {
    SetProcessDPIAware();
    CoInitialize(nullptr);
    GdiplusStartupInput gin;
    ULONG_PTR tok = 0;
    GdiplusStartup(&tok, &gin, nullptr);
    {
        FontFamily famP(L"Bahnschrift"), monoP(L"Consolas");
        g_fam = famP.IsAvailable() ? &famP : nullptr;
        g_mono = monoP.IsAvailable() ? &monoP : nullptr;
        FontFamily segoe(L"Segoe UI"), courier(L"Courier New");
        if (!g_fam) g_fam = &segoe;
        if (!g_mono) g_mono = &courier;

        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring e = exe;
        g_exeDir = e.substr(0, e.find_last_of(L'\\') + 1);
        g_pkgDir = dirExists(g_exeDir + L"mod") && hasModFiles(g_exeDir + L"mod\\") ? g_exeDir + L"mod\\" : g_exeDir;

        HDC sdc = GetDC(nullptr);
        g_scale = (float)GetDeviceCaps(sdc, LOGPIXELSX) / 96.0f;
        ReleaseDC(nullptr, sdc);
        if (g_scale < 1.0f) g_scale = 1.0f;
        {   // v0.9.98: shrink to fit the screen's work area (small screens, large display scaling)
            RECT wa;
            if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
                const float avail = (float)(wa.bottom - wa.top) - 48.0f;  // room for the title bar and frame
                if (avail > 400.0f && H * g_scale > avail) g_scale = avail / H;
                const float wide = (float)(wa.right - wa.left) - 16.0f;
                if (wide > 400.0f && W * g_scale > wide) g_scale = wide / W;
            }
        }

        findLibraries();
        g_forceXr = GetPrivateProfileIntW(L"launcher", L"force_steamvr_openxr", 1, launcherIni().c_str()) != 0;
        wchar_t gd[MAX_PATH] = L"";
        GetPrivateProfileStringW(L"launcher", L"game_dir", L"", gd, MAX_PATH, launcherIni().c_str());
        if (gd[0] && fileExists(slash(gd) + L"dirttown.exe")) g_gameDir = slash(gd);
        else if (fileExists(g_exeDir + L"dirttown.exe")) g_gameDir = g_exeDir;  // launcher placed in the game folder
        else g_gameDir = findGame();
        {   // a folder remembered from the demo: switch to the full game once it is installed
            const std::wstring full = findGame();
            if (lower(g_gameDir).find(L"dirt town demo") != std::wstring::npos && !full.empty() && lower(full).find(L"dirt town demo") == std::wstring::npos) { g_gameDir = full; saveGameDir(); }
        }
        if (!g_gameDir.empty()) saveGameDir();
        if (hasModFiles(g_gameDir)) g_modDir = g_gameDir;
        else if (hasModFiles(g_pkgDir)) g_modDir = g_pkgDir;
        loadLang();
        refresh();
        loadKeys();

        WNDCLASSW wc{};
        wc.lpfnWndProc = proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
#ifdef DT_FLAT
        wc.lpszClassName = L"DirtTownSimHubFFB";
#else
        wc.lpszClassName = L"DirtTownVRLauncher";
#endif
        wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));  // launcher.ico (launcher.rc)
        if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
        RegisterClassW(&wc);
        RECT r = {0, 0, (LONG)(W * g_scale), (LONG)(H * g_scale)};
        const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        AdjustWindowRect(&r, style, FALSE);
        g_hwnd = CreateWindowW(wc.lpszClassName, APP_TITLE, style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
        ShowWindow(g_hwnd, show);
#ifdef DT_FLAT
        SetTimer(g_hwnd, 1, 1000, nullptr);  // the game's status line
#else
        SetTimer(g_hwnd, 1, 2000, nullptr);
#endif
        if (g_gameDir.empty()) setStatus(i18n::trWS("lc.st_game_auto_fail", L"Dirt Town was not found automatically: press BROWSE."), true);
        else if (g_modDir.empty()) setStatus(i18n::trWS("lc.st_press_install_launch", L"Press INSTALL, then LAUNCH."));
        else setStatus(i18n::trWS("lc.st_ready", L"Ready."));
        if (wcsstr(GetCommandLineW(), L"/updated")) {
            Sleep(500);  // the old launcher is closing
            afterUpdate();
            if (!g_modDir.empty()) doInstall();
            if (!g_statusRed) setStatus(i18n::trFmtW(g_modDir.empty() ? "lc.st_updated_no_mod" : "lc.st_updated_ok",
                                                     g_modDir.empty() ? L"Updated to {0}. Press INSTALL, then LAUNCH." : L"Updated to {0}, and the mod files are installed in the game folder.",
                                                     {LAUNCHER_VERSION}));
        } else if (GetPrivateProfileIntW(L"launcher", L"check_updates", 1, launcherIni().c_str()) != 0) {
            WritePrivateProfileStringW(L"launcher", L"check_updates", L"1", launcherIni().c_str());
            CloseHandle(CreateThread(nullptr, 0, updThread, nullptr, 0, nullptr));
        }

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    GdiplusShutdown(tok);
    CoUninitialize();
    return 0;
}
