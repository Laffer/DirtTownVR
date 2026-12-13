// flat_options.cpp - flat edition only: the SimHub, force feedback and effects tabs.
// Part of the launcher; state and helpers shared between its files are declared in launcher_internal.h.
#include "launcher_internal.h"

#ifdef DT_FLAT
// ---------------------------------------------------------------- flat edition: options (vrprobe.ini keys of the VR
// menu's SimHub and FFB tabs)

static const FOpt kSimOpts[] = {
    {L"SIMHUB MOTION OUTPUT", L"Sends the vehicle's motion (tilt, acceleration, bumps) to SimHub.", "simhub_on", K_TOG,
     0, 0, 1, 1, L""},
    {L"UDP PORT", L"The port of the Dirt Town game in SimHub (default 30777).", "simhub_port", K_INT, 30777, 1024,
     65535, 1, L""},
    {L"MOTION STRENGTH", L"Scales all motion sent to SimHub.", "simhub_strength_pct", K_INT, 100, 0, 200, 10, L" %"},
    {L"TILT LIMIT", L"The largest pitch / roll sent; steeper slopes are clipped.", "simhub_tilt_max_deg", K_INT, 60, 10,
     90, 5, L" deg"},
    {L"MOTION SMOOTHING", L"Smooths the motion; more is softer but later.", "simhub_smooth_ms", K_INT, 100, 20, 500, 10,
     L" ms"},
    {L"VIEW SWITCH SMOOTHING", L"Easing when the view changes (cockpit / third person).", "simhub_ramp_s", K_F1, 0.8f,
     0.1f, 3.0f, 0.1f, L" s"},
    {L"VEHICLE FOR SIMHUB PROFILE", L"Auto follows the game; pick one if the wrong profile is used.", "simhub_vehicle",
     K_VEH, 0, 0, 5, 1, L""},
};
static const FOpt kFfbOpts[] = {
    {L"FORCE FEEDBACK", L"Close other FFB software first (Pit House, SimHub wheel FFB).", "ffb_on", K_TOG, 0, 0, 1, 1,
     L""},
    {L"WHEEL", L"Click to cycle; the list comes from the last game start.", "ffb_wheel", K_WHEEL, 0, 0, 0, 0, L""},
    {L"WHEEL STRENGTH", L"Overall wheel force.", "ffb_strength_pct", K_INT, 70, 0, 200, 5, L" %"},
    {L"JOYSTICK (2 AXES)", L"The FFB joystick for the excavator's and loaders' tools.", "ffb_stick", K_STICK, 0, 0, 0,
     0, L""},
    {L"JOYSTICK STRENGTH", L"Overall joystick force.", "ffb_stick_strength_pct", K_INT, 70, 0, 200, 5, L" %"},
    {L"INVERT DIRECTION", L"Turn on if the wheel pulls the wrong way.", "ffb_invert", K_TOG, 0, 0, 1, 1, L""},
    {L"FORCE FEEDBACK IN THIRD PERSON", L"On: tool effects in third person too. Off: light centring.",
     "ffb_third_person", K_TOG, 1, 0, 1, 1, L""},
};
static const wchar_t *kFxLabel[10] = {L"CENTRING SPRING",
                                      L"DAMPER",
                                      L"SLOPE PULL",
                                      L"SIDEWAYS / BRAKING LOAD",
                                      L"JOLTS (BUMPS, HITS)",
                                      L"RUMBLE (ENGINE, ROAD, TRACKS)",
                                      L"TOOL: STIFFNESS IN THE SOIL",
                                      L"TOOL: GRINDING",
                                      L"TOOL: THUD ON CONTACT",
                                      L"BUCKET EMPTYING"};
static const char *kFxIni[10] = {"ffb_fx_centring_pct",       "ffb_fx_damper_pct",     "ffb_fx_slope_pct",
                                 "ffb_fx_load_pct",           "ffb_fx_jolts_pct",      "ffb_fx_rumble_pct",
                                 "ffb_fx_tool_stiffness_pct", "ffb_fx_tool_grind_pct", "ffb_fx_tool_thud_pct",
                                 "ffb_fx_bucket_empty_pct"};
static const wchar_t *kVehLabel[6] = {L"AUTO", L"TRUCK", L"LOADERS", L"HAULER", L"DOZER", L"EXCAVATOR"};

static std::wstring iniGetW(const char *key, const wchar_t *def = L"") {
    wchar_t b[256];
    GetPrivateProfileStringW(L"vr", widen(key).c_str(), def, b, 256, modIni().c_str());
    return b;
}

static float iniGetF(const char *key, float def) {
    const std::wstring v = iniGetW(key);
    if (v.empty()) {
        return def;
    }
    return static_cast<float>(_wtof(v.c_str()));
}

static void iniSetF(const char *key, float v, bool oneDecimal) {
    wchar_t b[32];
    if (oneDecimal) {
        swprintf(b, 32, L"%.1f", v);
    } else {
        swprintf(b, 32, L"%d", static_cast<int>(v + (v >= 0 ? 0.5f : -0.5f)));
    }
    WritePrivateProfileStringW(L"vr", widen(key).c_str(), b, modIni().c_str());
}

static float
fxDefault(int i, int col) {  // as the mod: first time from the older group settings; the joystick starts as the wheel
    if (col == 1) {
        return iniGetF(kFxIni[i], fxDefault(i, 0));
    }
    const char *grp = i <= 1 ? "ffb_spring_pct" : (i <= 5 ? "ffb_effects_pct" : "ffb_tool_pct");
    return iniGetF(grp, 100.0f);
}

static std::string fxKey(int i, int col) {
    return col == 0 ? std::string(kFxIni[i]) : std::string("ffb_stick_") + (kFxIni[i] + 4);
}

static float fxGet(int i, int col) {
    return iniGetF(fxKey(i, col).c_str(), fxDefault(i, col));
}

static void cycleDevice(bool wheel, int dir) {
    // choices: auto, every device the mod found last time (vrprobe_ffb_devices.txt), none
    std::vector<std::wstring> opt{L""};
    if (FILE *f = _wfopen((workDir() + L"vrprobe_ffb_devices.txt").c_str(), L"rb")) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            std::string l = line;
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) {
                l.pop_back();
            }
            if (!l.empty()) {
                opt.push_back(widen(l));
            }
        }
        fclose(f);
    }
    opt.push_back(L"none");
    const std::wstring cur = iniGetW(wheel ? "ffb_wheel" : "ffb_stick");
    size_t k = 0;
    for (size_t i = 0; i < opt.size(); i++) {
        if (opt[i] == cur) {
            k = i;
            break;
        }
    }
    const std::wstring nv = opt[(k + opt.size() + (dir < 0 ? opt.size() - 1 : 1)) % opt.size()];
    WritePrivateProfileStringW(L"vr", wheel ? L"ffb_wheel" : L"ffb_stick", nv.c_str(), modIni().c_str());
    setStatus(std::wstring(wheel ? L"Wheel: " : L"Joystick: ") + (nv.empty() ? L"auto" : nv) +
              (opt.size() <= 2 ? L"  (no device list yet: start the game once with force feedback ON)" : L""));
}

const FOpt *tabOpts(int tab, int &n) {
    if (tab == 0) {
        n = static_cast<int>(sizeof kSimOpts / sizeof kSimOpts[0]);
        return kSimOpts;
    }
    n = static_cast<int>(sizeof kFfbOpts / sizeof kFfbOpts[0]);
    return kFfbOpts;
}

static std::wstring optText(const FOpt &o) {
    const float v = iniGetF(o.key, o.def);
    wchar_t b[64];
    if (o.kind == K_F1) {
        swprintf(b, 64, L"%.1f%s", v, o.unit);
    } else if (o.kind == K_VEH) {
        int k = static_cast<int>(v);
        if (k < 0 || k > 5) {
            k = 0;
        }
        return kVehLabel[k];
    } else {
        swprintf(b, 64, L"%d%s", static_cast<int>(std::lround(v)), o.unit);
    }
    return b;
}

// One step of an option: dir +1 / -1 (toggles and device lists ignore the sign of a click on their button).
static void optStep(const FOpt &o, int dir) {
    if (o.kind == K_WHEEL || o.kind == K_STICK) {
        cycleDevice(o.kind == K_WHEEL, dir);
        return;
    }
    float v = iniGetF(o.key, o.def);
    if (o.kind == K_TOG) {
        v = v != 0.0f ? 0.0f : 1.0f;
    } else if (o.kind == K_VEH) {
        v = static_cast<float>((static_cast<int>(v) + 6 + dir) % 6);
    } else {
        v += static_cast<float>(dir) * o.step;
        if (o.kind == K_F1) {
            v = std::round(v * 10.0f) / 10.0f;
        } else {
            v = std::round(v / o.step) * o.step;
        }
        if (v < o.lo) {
            v = o.lo;
        }
        if (v > o.hi) {
            v = o.hi;
        }
    }
    iniSetF(o.key, v, o.kind == K_F1);
    std::wstring t = std::wstring(o.label) + L": " + (o.kind == K_TOG ? (v != 0.0f ? L"ON" : L"OFF") : optText(o));
    t += g_live.empty() ? L"  (applies when the game starts)" : L"  (applied in game)";
    setStatus(t);
}

static void fxStep(int i, int col, int dir) {
    float v = fxGet(i, col) + static_cast<float>(dir) * 10.0f;
    v = std::round(v / 10.0f) * 10.0f;
    if (v < 0) {
        v = 0;
    }
    if (v > 300) {
        v = 300;
    }
    iniSetF(fxKey(i, col).c_str(), v, false);
    setStatus(std::wstring(kFxLabel[i]) + ((col != 0) ? L", joystick: " : L", wheel: ") +
              std::to_wstring(static_cast<int>(v)) + L" %" +
              (g_live.empty() ? L"  (applies when the game starts)" : L"  (applied in game)"));
}

// a value with - and + buttons; the value box takes the mouse wheel
static void stepper(Graphics &g, int idBase, const std::wstring &val, float x, float y, float w) {
    stampButton(g, idBase + 1, L"\x2212", x, y, 28, 26, false);
    g_btns.push_back({idBase, RectF(x + 32, y, w - 64, 26)});
    GraphicsPath p;
    roundRect(p, x + 32, y, w - 64, 26, 5);
    SolidBrush fb(g_hover == idBase ? Color(255, 250, 244, 226) : Color(255, 246, 240, 222));
    g.FillPath(&fb, &p);
    Pen const kp(cInk, 1.6f);
    g.DrawPath(&kp, &p);
    text(g, val, g_mono, 14.0f, FontStyleBold, cInk, x + 32, y + 4, w - 64, StringAlignmentCenter);
    stampButton(g, idBase + 2, L"+", x + w - 28, y, 28, 26, false);
}

void paintFlatTabs(Graphics &g, float y0) {
    static const wchar_t *tabs[3] = {L"SIMHUB", L"FORCE FEEDBACK", L"EFFECTS"};
    const float tw = (W - 104) / 3.0f;
    for (int t = 0; t < 3; t++) {
        stampButton(g, B_TAB0 + t, tabs[t], 52.0f + static_cast<float>(t) * tw + ((t != 0) ? 4.0f : 0.0f), y0,
                    tw - 4.0f, 32, g_tab == t);
    }
    float y = y0 + 44;
    {  // live status line
        std::wstring st;
        Color c = cGrey;
        if (!g_gameRun) {
            st = L"Game not running: changes apply when it starts.";
        } else if (g_live.empty()) {
            st =
                L"Game running, but not the Flat Earth Edition (started from the VR launcher or Steam?): changes apply on the next start.";
        } else if (g_tab == 0) {
            const std::string sh = liveVal("simhub");
            const std::string veh = liveVal("vehicle");
            st = L"In game: " +
                 std::wstring(sh == "2" ? L"sending motion"
                                        : (sh == "1" ? L"idle, not in a vehicle" : L"SimHub output off")) +
                 (veh != "-" && !veh.empty() ? L" (" + widen(veh) + L")" : L"");
            c = sh == "2" ? cGreen : cGrey;
        } else {
            const std::string f = liveVal("ffb");
            const bool dev = f.find("wheel: ") == 0 || f.find("stick: ") == 0;
            st = L"In game: " + (dev ? L"force feedback on " + widen(f) : L"force feedback " + widen(f));
            c = dev ? cGreen : (f == "Off" ? cGrey : cAmber);
        }
        text(g, st, g_fam, 12.5f, FontStyleBold, c, 52, y, W - 104 - (g_tab == 1 ? 130.0f : 0.0f));
        if (g_tab == 1) {
            stampButton(g, B_FFBTEST, liveVal("test") == "1" ? L"TESTING..." : L"TEST FORCES", W - 52 - 124, y - 4, 124,
                        24, false);
        }
        y += 28;
    }
    Pen dots(cDot, 1.4f);
    dots.SetDashStyle(DashStyleDot);
    if (g_tab < 2) {
        int n = 0;
        const FOpt *o = tabOpts(g_tab, n);
        for (int r = 0; r < n; r++) {
            const int id = B_OPT0 + g_tab * 40 + r * 4;
            text(g, o[r].label, g_fam, 15.0f, FontStyleBold, cInk, 52, y + 2, 420);
            hint(g, o[r].hint, cGrey, 52, y + 21, 430);
            const float cx = W - 52 - 214;
            if (o[r].kind == K_TOG) {
                const bool on = iniGetF(o[r].key, o[r].def) != 0.0f;
                stampButton(g, id, on ? L"ON" : L"OFF", W - 52 - 90, y + 4, 90, 28, on);
            } else if (o[r].kind == K_WHEEL || o[r].kind == K_STICK) {
                std::wstring v = iniGetW(o[r].key);
                v = v.empty() ? L"AUTO" : (v == L"none" ? L"NONE" : v);
                if (v.size() > 24) {
                    v = v.substr(0, 23) + L"\x2026";
                }
                stampButton(g, id, v.c_str(), cx, y + 4, 214, 28, false);
            } else {
                stepper(g, id, optText(o[r]), cx, y + 5, 214);
            }
            y += 52;
            g.DrawLine(&dots, 52.0f, y - 6, W - 52.0f, y - 6);
        }
        if (g_tab == 0) {
            stampButton(g, B_SIMDEF, L"INSTALL", W - 52 - 90, y + 4, 90, 28, false);
            text(g, L"INSTALL SIMHUB DEFINITION", g_fam, 15.0f, FontStyleBold, cInk, 52, y + 2, 420);
            hint(g, L"Copies the definition and icon to SimHub's ExternalSims folder.", cGrey, 52, y + 21, 430);
        }
        return;
    }
    text(g, L"WHEEL", g_fam, 13.0f, FontStyleBold, cRed, W - 52 - 290, y, 140, StringAlignmentCenter);
    text(g, L"JOYSTICK", g_fam, 13.0f, FontStyleBold, cRed, W - 52 - 140, y, 140, StringAlignmentCenter);
    hint(g, L"Each effect's share, 0..300 %.", cGrey, 52, y, 260);
    y += 24;
    for (int i = 0; i < 10; i++) {
        text(g, kFxLabel[i], g_fam, 14.0f, FontStyleBold, cInk, 52, y + 5, W - 104 - 300);
        for (int col = 0; col < 2; col++) {
            stepper(g, B_FX0 + i * 8 + col * 4, std::to_wstring(static_cast<int>(std::lround(fxGet(i, col)))) + L" %",
                    W - 52 - 290 + static_cast<float>(col) * 150.0f, y + 2, 140);
        }
        y += 36;
        g.DrawLine(&dots, 52.0f, y - 4, W - 52.0f, y - 4);
    }
}

// a click (dir +1, right click -1) or a wheel notch on a flat edition control; false: not one of them
bool flatClick(int id, int dir) {
    if (id >= B_TAB0 && id < B_TAB0 + 3) {
        g_tab = id - B_TAB0;
        return true;
    }
    if (id == B_FFBTEST) {
        if (g_live.empty()) {
            setStatus(L"Start the game from this launcher first: the test runs in the game.", true);
            return true;
        }
        if (FILE *f = _wfopen((workDir() + L"vrprobe_ffbtest.req").c_str(), L"wb")) {
            fclose(f);
        }
        setStatus(iniGetF("ffb_on", 0) != 0.0f ? L"Force test: push right, push left, rumble."
                                               : L"Force feedback is OFF: turn it on first.",
                  iniGetF("ffb_on", 0) == 0.0f);
        return true;
    }
    if (id >= B_FX0 && id < B_FX0 + 80) {
        const int k = id - B_FX0;
        const int i = k / 8;
        const int col = (k % 8) / 4;
        const int part = k % 4;
        fxStep(i, col, part == 1 ? -1 : (part == 2 ? 1 : dir));
        return true;
    }
    if (id >= B_OPT0 && id < B_OPT0 + 80) {
        const int k = id - B_OPT0;
        const int tab = k / 40;
        const int r = (k % 40) / 4;
        const int part = k % 4;
        int n = 0;
        const FOpt *o = tabOpts(tab, n);
        if (r >= n) {
            return false;
        }
        optStep(o[r], part == 1 ? -1 : (part == 2 ? 1 : dir));
        return true;
    }
    return false;
}
#endif
