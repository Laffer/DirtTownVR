// Draws every tab of the launcher in every language to PNG files, reports texts that do not fit, and clicks the settings on every tab.
// No window is shown and nothing outside the work folder is changed: the "game folder" is <work>\game\.
// Usage: launcher_shots_vr <work folder> <folder that holds lang\>     (exit code 1: a text does not fit or a click did nothing)
#define LAUNCHER_TEST 1
#define WinMain launcherMain
#include "../src/launcher.cpp"
#undef WinMain
#include <cstdio>
#include <set>

static int encoder(const wchar_t *mime, CLSID &id) {
    UINT n = 0, size = 0;
    GetImageEncodersSize(&n, &size);
    std::vector<char> buf(size);
    auto *e = (ImageCodecInfo *)buf.data();
    GetImageEncoders(n, size, e);
    for (UINT i = 0; i < n; i++) if (!wcscmp(e[i].MimeType, mime)) { id = e[i].Clsid; return 1; }
    return 0;
}
static HDC g_dc;
static HBITMAP g_bm;
static void draw() { g_clipped.clear(); paint(g_dc); }
static void click(int id) {
    draw();
    for (auto &b : g_btns) if (b.id == id) {
        const int x = (int)((b.r.X + b.r.Width / 2) * g_scale), y = (int)((b.r.Y + b.r.Height / 2) * g_scale);
        proc(g_hwnd, WM_LBUTTONDOWN, 0, MAKELPARAM(x, y));
        return;
    }
}
static std::string iniText() {
    std::string s;
    for (auto &p : {modIni(), launcherIni()}) if (FILE *f = _wfopen(p.c_str(), L"rb")) { char b[4096]; size_t n; while ((n = fread(b, 1, sizeof b, f)) > 0) s.append(b, n); fclose(f); }
    return s;
}

int wmain(int argc, wchar_t **argv) {
    if (argc < 3) return 2;
    CoInitialize(nullptr);
    GdiplusStartupInput gin;
    ULONG_PTR tok = 0;
    GdiplusStartup(&tok, &gin, nullptr);
    int bad = 0;
    {
        FontFamily fam(L"Bahnschrift"), mono(L"Consolas");
        g_fam = &fam; g_mono = &mono;
        g_scale = 1.25f;
        g_exeDir = slash(argv[1]);
        g_gameDir = g_exeDir + L"game\\";
        g_pkgDir = g_exeDir + L"mod\\";
        if (hasModFiles(g_gameDir)) g_modDir = g_gameDir;
        findLibraries();
        g_hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 10, 10, HWND_MESSAGE, nullptr, nullptr, nullptr);
        const int pw = (int)(W * g_scale), ph = (int)(H * g_scale);
        HDC s = GetDC(nullptr);
        g_dc = CreateCompatibleDC(s);
        g_bm = CreateCompatibleBitmap(s, pw, ph);
        ReleaseDC(nullptr, s);
        SelectObject(g_dc, g_bm);
        CLSID png;
        encoder(L"image/png", png);
        const std::vector<std::wstring> dirs = {slash(argv[2])};
        g_updTag = L"v1.2.10";
        for (const char *lang : {"en", "de", "fr", "es", "it"}) {
            if (!i18n::load(lang, dirs)) { printf("LANGUAGE %s not found\n", lang); bad++; }
            for (int state = 0; state < 2; state++) {      // 0: as it is; 1: every check with its longest hint, an update ready, a long status
                refresh();
                g_updReady = state == 1;
                g_status.clear();
                if (state == 1) {
                    if (g_checks.size() > 1) { g_checks[1].state = 1; g_checks[1].hint = i18n::trFmtW("lc.chk_mod_outdated", L"", {L"v1.1.8-test5", L"v1.1.8-test6"}); }
#ifndef DT_FLAT
                    for (auto &c : g_checks) if (c.btn == B_TAB0 + T_HEADSET) { c.label = i18n::trWS("lc.chk_xr", L""); c.hint = i18n::trWS("lc.xr_none_hint", L""); c.state = 2; }
#endif
                    g_status = i18n::trFmtW("lc.st_started_vr", L"", {L"SteamVR", L" " + i18n::trWS("lc.as_openxr_rt", L""), g_gameDir});
                    g_gameRun = true;
                }
                for (int t = 0; t < NTABS; t++) {
                    setTab(kTabs[t].id);
                    draw();
                    std::set<std::wstring> once(g_clipped.begin(), g_clipped.end());
                    for (auto &c : once) { printf("DOES NOT FIT  %s tab %d state %d: %s\n", lang, kTabs[t].id, state, narrow(c).c_str()); bad++; }
                    for (auto &b : g_btns) if (b.r.X < 0 || b.r.Y < 0 || b.r.X + b.r.Width > W || b.r.Y + b.r.Height > H || (b.r.Y + b.r.Height > FY && b.r.X > PX && b.id != B_LAUNCH && b.id != B_LAUNCHFLAT)) { printf("OUTSIDE  %s tab %d button %d\n", lang, kTabs[t].id, b.id); bad++; }
                    for (size_t i = 0; i < g_btns.size(); i++) for (size_t j = i + 1; j < g_btns.size(); j++) if (g_btns[i].r.IntersectsWith(g_btns[j].r)) { printf("OVERLAP  %s tab %d buttons %d %d\n", lang, kTabs[t].id, g_btns[i].id, g_btns[j].id); bad++; }
                    Bitmap out(g_bm, nullptr);
                    const std::wstring name = g_exeDir + L"shot_" + widen(lang) + L"_" + std::to_wstring(state) + L"_" + std::to_wstring(kTabs[t].id) + L".png";
                    out.Save(name.c_str(), &png);
                }
            }
        }
        // every setting: a click must change a file (buttons that open a dialog, a folder or the game are left alone)
        i18n::load("en", dirs);
        g_updReady = false;
        refresh();
        int clicks = 0;
        for (int t = 0; t < NTABS; t++) {
            click(B_TAB0 + kTabs[t].id);
            if (g_tab != kTabs[t].id) { printf("TAB %d does not open\n", kTabs[t].id); bad++; continue; }
            draw();
            const std::vector<Btn> all = g_btns;
            for (auto &b : all) {
                const bool setting = b.id == B_MATCH || b.id == B_OVR || b.id == B_XRFORCE || b.id == B_MLOCK || b.id == B_DIAG || b.id == B_HIDESIM || b.id == B_HIDEFFB || b.id >= B_OPT0;
                if (!setting) continue;
                const std::string before = iniText();
                click(b.id);
                clicks++;
                if (iniText() == before) { printf("CLICK on %d (tab %d) changed nothing\n", b.id, kTabs[t].id); bad++; }
                if (b.id < B_OPT0) { const std::string mid = iniText(); click(b.id); if (iniText() == mid) { printf("CLICK back on %d changed nothing\n", b.id); bad++; } }
            }
        }
#ifndef DT_FLAT
        // a key: click it, press F9
        setTab(T_KEYS);
        click(B_KEY0 + 4);
        proc(g_hwnd, WM_KEYDOWN, VK_F9, 0);
        if (g_keys[4].vk != VK_F9 || g_capture >= 0 || iniText().find("screenshot_key=" + vkToText(VK_F9)) == std::string::npos) { printf("KEY not set\n"); bad++; }
        proc(g_hwnd, WM_KEYDOWN, VK_DOWN, 0);
        if (g_tab != T_HEADSET) { printf("arrow key does not change the tab\n"); bad++; }
#endif
        printf("%d setting clicks, %d problems\n", clicks, bad);
    }
    GdiplusShutdown(tok);
    return bad ? 1 : 0;
}
