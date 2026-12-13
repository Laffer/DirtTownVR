// main.cpp - WinMain and the window procedure of the launcher.
// Dirt Town VR launcher and setup ("DirtTown vr launcher.exe"). Finds the game, installs the mod files, edits the key
// bindings in vrprobe.ini, checks SteamVR / OpenXR and starts the game with the mod. Drawn with GDI+ in the look of the
// game's menus. Part of the launcher; state and helpers shared between its files are declared in launcher_internal.h.
#include "launcher_internal.h"

// ---------------------------------------------------------------- window
static int hit(int px, int py) {
    const float x = static_cast<float>(px) / g_scale;
    const float y = static_cast<float>(py) / g_scale;
    for (auto const &b : g_btns) {
        if (x >= b.r.X && x <= b.r.X + b.r.Width && y >= b.r.Y && y <= b.r.Y + b.r.Height) {
            return b.id;
        }
    }
    return -1;
}

LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            paint(dc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_TIMER:
            if (g_capture < 0) {
                refresh();
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEMOVE: {
            const int id = hit(static_cast<short> LOWORD(l), static_cast<short> HIWORD(l));
            if (id != g_hover) {
                g_hover = id;
                SetCursor(LoadCursorW(nullptr, id >= 0 ? MAKEINTRESOURCEW(32649) : MAKEINTRESOURCEW(32512)));
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, g_hover >= 0 ? MAKEINTRESOURCEW(32649) : MAKEINTRESOURCEW(32512)));
                return TRUE;
            }
            break;
        case WM_LBUTTONDOWN: {
            const int id = hit(static_cast<short> LOWORD(l), static_cast<short> HIWORD(l));
            if (id < 0) {
                if (g_capture >= 0) {
                    g_capture = -1;
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;
            }
#ifdef DT_FLAT
            if (flatClick(id, 1)) {
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
#endif
            if (id >= B_KEY0 && id < B_KEY0 + NKEYS) {
                g_capture = id - B_KEY0;
                setStatus(L"Press the new key for " + std::wstring(g_keys[g_capture].label) + L". Esc cancels.");
                SetFocus(h);
                return 0;
            }
            g_capture = -1;
            if (id == B_BROWSE) {
                doBrowse();
            } else if (id == B_INSTALL) {
                doInstall();
            } else if (id == B_UNINSTALL) {
                doUninstall();
            } else if (id == B_LOG) {
                doLog();
            } else if (id == B_COLLECT) {
                doCollect();
            } else if (id == B_LAUNCH) {
                doLaunch();
            } else if (id == B_RESET) {
                doReset();
            } else if (id == B_NEWS) {
                showNews();
            } else if (id == B_SIMDEF) {
                doSimDef();
            } else if (id == B_MUSDIR) {
                doMusicFolder();
            } else if (id == B_RADIO) {
                doRadio();
            } else if (id == B_MATCH) {
                g_matchFov = !g_matchFov;
                WritePrivateProfileStringW(L"vr", L"match_headset_fov", g_matchFov ? L"1" : L"0", modIni().c_str());
                setStatus(g_matchFov ? L"Match headset projection ON (applies next time the game starts)."
                                     : L"Match headset projection OFF (applies next time the game starts).");
            } else if (id == B_MLOCK) {
                g_mouseLock = !g_mouseLock;
                WritePrivateProfileStringW(L"vr", L"cockpit_mouse_lock", g_mouseLock ? L"1" : L"0", modIni().c_str());
                setStatus(
                    g_mouseLock
                        ? L"Mouse look locked in the cockpit (applies next time the game starts; also in the VR menu, 1st pers. tab)."
                        : L"Mouse look in the cockpit unlocked (applies next time the game starts).");
            } else if (id == B_FFB) {
                g_ffbOn = !g_ffbOn;
                WritePrivateProfileStringW(L"vr", L"ffb_on", g_ffbOn ? L"1" : L"0", modIni().c_str());
                setStatus(
                    g_ffbOn
                        ? L"Force feedback ON (applies next time the game starts). Close other FFB software (Pit House, SimHub wheel FFB) first."
                        : L"Force feedback OFF (applies next time the game starts).");
            } else if (id == B_FFBSTR || id == B_FFBSTR2) {
                int &v = id == B_FFBSTR ? g_ffbStr : g_ffbStr2;
                v = v >= 200 ? 20 : (v / 10) * 10 + 10;
                WritePrivateProfileStringW(L"vr", id == B_FFBSTR ? L"ffb_strength_pct" : L"ffb_stick_strength_pct",
                                           std::to_wstring(v).c_str(), modIni().c_str());
                setStatus(std::wstring(id == B_FFBSTR ? L"Wheel" : L"Joystick") + L" force feedback strength " +
                          std::to_wstring(v) + L" % (click to step 20..200 %; also in the VR menu, FFB tab).");
            } else if (id == B_FFBWHEEL || id == B_FFBSTICK) {
                // choices: auto, every device the mod found last time (vrprobe_ffb_devices.txt), none
                std::vector<std::wstring> opt{L""};
                FILE *f = _wfopen((workDir() + L"vrprobe_ffb_devices.txt").c_str(), L"rb");
                if (f) {
                    char line[256];
                    while (fgets(line, sizeof line, f)) {
                        std::string ln = line;
                        while (!ln.empty() && (ln.back() == '\n' || ln.back() == '\r')) {
                            ln.pop_back();
                        }
                        if (!ln.empty()) {
                            opt.push_back(utf8w(ln));
                        }
                    }
                    fclose(f);
                }
                opt.push_back(L"none");
                std::wstring &cur = id == B_FFBWHEEL ? g_ffbWheel : g_ffbStick;
                size_t k = 0;
                for (size_t i = 0; i < opt.size(); i++) {
                    if (opt[i] == cur) {
                        k = i;
                        break;
                    }
                }
                cur = opt[(k + 1) % opt.size()];
                WritePrivateProfileStringW(L"vr", id == B_FFBWHEEL ? L"ffb_wheel" : L"ffb_stick", cur.c_str(),
                                           modIni().c_str());
                setStatus(
                    std::wstring(id == B_FFBWHEEL ? L"Wheel: " : L"Joystick: ") + (cur.empty() ? L"auto" : cur) +
                    (opt.size() <= 2 ? L"  (no device list yet: start the game once with force feedback ON)" : L""));
            } else if (id == B_DIAG) {
                g_diagOff = !g_diagOff;
                WritePrivateProfileStringW(L"vr", L"diagnostics", g_diagOff ? L"0" : L"1", modIni().c_str());
                setStatus(g_diagOff ? L"Diagnostics OFF: no debug traces (applies next time the game starts)."
                                    : L"Diagnostics ON (applies next time the game starts).");
            } else if (id == B_OVR) {
                g_useOvr = !g_useOvr;
                WritePrivateProfileStringW(L"vr", L"backend_openvr", g_useOvr ? L"1" : L"0", modIni().c_str());
                setStatus(
                    g_useOvr
                        ? L"OpenVR backend ON (applies next time the game starts). Needs openvr_api.dll next to vrprobe.dll: press INSTALL AND UPDATE."
                        : L"OpenXR backend (default) ON (applies next time the game starts).");
            } else if (id == B_XRFORCE) {
                g_forceXr = !g_forceXr;
                WritePrivateProfileStringW(L"launcher", L"force_steamvr_openxr", g_forceXr ? L"1" : L"0",
                                           launcherIni().c_str());
                refresh();
                setStatus(g_forceXr ? L"The game will use SteamVR's OpenXR runtime."
                                    : L"The game will use the system's default OpenXR runtime.");
            }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
#ifdef DT_FLAT
        case WM_RBUTTONDOWN: {  // one step down
            const int id = hit(static_cast<short> LOWORD(l), static_cast<short> HIWORD(l));
            if (id >= 0 && flatClick(id, -1)) {
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            POINT pt = {static_cast<short> LOWORD(l), static_cast<short> HIWORD(l)};
            ScreenToClient(h, &pt);
            const int id = hit(pt.x, pt.y);
            bool ok = id >= B_FX0 && id < B_FX0 + 80;
            if (id >= B_OPT0 && id < B_OPT0 + 80) {  // value boxes only (not toggles or device lists)
                int n = 0;
                const FOpt *o = tabOpts((id - B_OPT0) / 40, n);
                const int r = ((id - B_OPT0) % 40) / 4;
                ok = r < n && o[r].kind != K_TOG && o[r].kind != K_WHEEL && o[r].kind != K_STICK;
            }
            if (ok && flatClick(id, GET_WHEEL_DELTA_WPARAM(w) > 0 ? 1 : -1)) {
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        }
#endif
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            if (g_capture < 0) {
                break;
            }
            const int vk = static_cast<int>(w);
            if (vk == VK_ESCAPE) {
                g_capture = -1;
                setStatus(L"Cancelled.");
                return 0;
            }
            if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN ||
                vk == VK_CAPITAL || vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON) {
                return 0;
            }
            for (int i = 0; i < NKEYS; i++) {
                if (i != g_capture && g_keys[i].vk == vk) {
                    setStatus(L"That key is already used for " + std::wstring(g_keys[i].label) + L".", true);
                    return 0;
                }
            }
            g_keys[g_capture].vk = vk;
            saveKey(g_keys[g_capture]);
            const std::wstring nm = g_keys[g_capture].label;
            g_capture = -1;
            setStatus(nm + L" set to " + keyName(vk) + L".");
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int show) {
    SetProcessDPIAware();
    CoInitialize(nullptr);
    GdiplusStartupInput const gin;
    ULONG_PTR tok = 0;
    GdiplusStartup(&tok, &gin, nullptr);
    {
        FontFamily famP(L"Bahnschrift");
        FontFamily monoP(L"Consolas");
        g_fam = (famP.IsAvailable() != 0) ? &famP : nullptr;
        g_mono = (monoP.IsAvailable() != 0) ? &monoP : nullptr;
        FontFamily segoe(L"Segoe UI");
        FontFamily courier(L"Courier New");
        if (!g_fam) {
            g_fam = &segoe;
        }
        if (!g_mono) {
            g_mono = &courier;
        }

        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring const e = exe;
        g_exeDir = e.substr(0, e.find_last_of(L'\\') + 1);
        g_pkgDir = dirExists(g_exeDir + L"mod") && hasModFiles(g_exeDir + L"mod\\") ? g_exeDir + L"mod\\" : g_exeDir;

        HDC sdc = GetDC(nullptr);
        g_scale = static_cast<float>(GetDeviceCaps(sdc, LOGPIXELSX)) / 96.0f;
        ReleaseDC(nullptr, sdc);
        if (g_scale < 1.0f) {
            g_scale = 1.0f;
        }
        {  // v0.9.98: shrink to fit the screen's work area (the window is taller than a 1080p screen at 100 %)
            RECT wa;
            if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0) != 0) {
                const float avail = static_cast<float>(wa.bottom - wa.top) - 48.0f;  // room for the title bar and frame
                if (avail > 400.0f && H * g_scale > avail) {
                    g_scale = avail / H;
                }
            }
        }

        findLibraries();
        g_forceXr = GetPrivateProfileIntW(L"launcher", L"force_steamvr_openxr", 1, launcherIni().c_str()) != 0;
        wchar_t gd[MAX_PATH] = L"";
        GetPrivateProfileStringW(L"launcher", L"game_dir", L"", gd, MAX_PATH, launcherIni().c_str());
        if ((gd[0] != 0u) && fileExists(slash(gd) + L"dirttown.exe")) {
            g_gameDir = slash(gd);
        } else if (fileExists(g_exeDir + L"dirttown.exe")) {
            g_gameDir = g_exeDir;  // launcher placed in the game folder
        } else {
            g_gameDir = findGame();
        }
        {  // a folder remembered from the demo: switch to the full game once it is installed
            const std::wstring full = findGame();
            if (lower(g_gameDir).find(L"dirt town demo") != std::wstring::npos && !full.empty() &&
                lower(full).find(L"dirt town demo") == std::wstring::npos) {
                g_gameDir = full;
                saveGameDir();
            }
        }
        if (!g_gameDir.empty()) {
            saveGameDir();
        }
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
        if (!wc.hIcon) {
            wc.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
        }
        RegisterClassW(&wc);
        RECT r = {0, 0, static_cast<LONG>(W * g_scale), static_cast<LONG>(H * g_scale)};
        const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        AdjustWindowRect(&r, style, FALSE);
        g_hwnd = CreateWindowW(wc.lpszClassName, APP_TITLE, style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                               r.bottom - r.top, nullptr, nullptr, inst, nullptr);
        ShowWindow(g_hwnd, show);
#ifdef DT_FLAT
        SetTimer(g_hwnd, 1, 1000, nullptr);  // the game's status line
#else
        SetTimer(g_hwnd, 1, 2000, nullptr);
#endif
        if (g_gameDir.empty()) {
            setStatus(L"Dirt Town was not found automatically: press BROWSE.", true);
        } else if (g_modDir.empty()) {
            setStatus(L"Press INSTALL, then LAUNCH.");
        } else {
            setStatus(L"Ready.");
        }

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    GdiplusShutdown(tok);
    CoUninitialize();
    return 0;
}
