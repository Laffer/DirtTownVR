// ui/options_panel.inl - the VR options menu.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// In-VR options panel (GDI text -> RGBA -> OpenXR quad). Open with F4 (panel_key). Numpad: 8/2 select, 4/6 change,
// 5 = action. (NumLock must be on.)
// ---------------------------------------------------------------------------
static const int PANEL_W = 780, PANEL_H = 700;
// Mouse in the VR menu: a virtual cursor (the real mouse is captured while the menu is open), clickable tabs, rows and arrows.
struct PanelHit { float x0, y0, x1, y1; int kind; int a; };  // kind: 0 tab, 1 row, 2 left arrow, 3 right arrow, 4 action, 5 toggle
static std::vector<PanelHit> g_panelHits;
static float g_mcx = 390.0f, g_mcy = 350.0f;
static int g_mcClick = 0, g_mcWheel = 0;
// v0.9.99: which binding / key a row of the Bindings and Buttons tabs is for
static int btnRowBind(int id) {  // button rows -> g_bind index
    if (id >= 45 && id <= 48) return id - 45;
    if (id == 65) return 4;
    if (id == 69) return 5;
    if (id == 108) return 6;
    if (id >= 138 && id <= 142) return id - 131;  // music: 7-11
    return -1;
}
static int holdRowBind(int id) {  // hold time rows -> g_bind index
    if (id >= 49 && id <= 52) return id - 49;
    if (id == 66) return 4;
    if (id == 109) return 6;
    return -1;
}
static int *keyRowPtr(int id) {  // key rows -> the key
    switch (id) {
        case 10: return &g_keyRecenter;
        case 12: return &g_keyFp;
        case 29: return &g_keyPanel;
        case 44: return &g_keyMouseBlk;
        case 78: return &g_keyShot;
        case 107: return &g_keyFlat;
        case 133: case 134: case 135: case 136: case 137: return &g_keyMus[id - 133];
        default: return nullptr;
    }
}
static const char *keyName(const int *k) {
    if (k == &g_keyFp) return "first person";
    if (k == &g_keyPanel) return "panel";
    if (k == &g_keyMouseBlk) return "mouse block";
    if (k == &g_keyShot) return "screenshot";
    if (k == &g_keyFlat) return "VR / flat switch";
    if (k >= g_keyMus && k < g_keyMus + 5) return kMusKeyName[k - g_keyMus];
    return "recenter";
}
static bool rowAdjustable(int id) {
    if (keyRowPtr(id) || btnRowBind(id) >= 0) return false;
    switch (id) { case 11: case 19: case 60: case 61: case 77: case 121: case 122: case 123: case 127: case 128: case 132: return false; default: return true; }
}
static std::vector<unsigned char> g_panelPix;
static HDC g_pdc = nullptr;
static HBITMAP g_pbmp = nullptr;
static void *g_pbits = nullptr;
static HFONT g_pfont = nullptr, g_pfontB = nullptr;
static bool g_panelDirty = true, g_rebind = false, g_keyPanelState = false;
static int *g_rebindPtr = nullptr;
static int g_panelSel = 0;  // row within the current tab
static int g_panelTab = 0;
static const int NTAB = 11;
static int g_panelSelTab[NTAB] = {};
static HFONT g_pfontS = nullptr, g_pfontBig = nullptr;
static const char *TAB_NAMES[NTAB] = {"View", "1st pers.", "Comfort", "UI/input", "SimHub", "FFB", "FFB fx", "Bindings", "Buttons", "Foveated", "Music"};
static const int TAB_MAX = 24;  // v0.9.98: rows per tab (tabs with more rows than fit scroll)
static int g_panelScroll[NTAB] = {};  // first row shown, per tab
static int g_panelVis = 99;        // rows that fit on the current tab (set when the panel is drawn)
static int g_panelSelShown = -1, g_panelTabShown = -1;  // selection at the last draw: the list follows the selection only when it moves
static const int TAB_ITEMS[NTAB][TAB_MAX] = {
    {1, 101, 2, 4, 13, 9, 26, 40, 62, 106, -1},         // pitch offset, eye height, world scale, both eyes, mirror, loading screen, render scale, headset projection
    {3, 14, 15, 16, 41, 80, 64, 103, -1, -1, -1},     // first person toggle/eye height/forward/pitch, cockpit position lock, cab rotation lock, cockpit mouse lock, face cab forward on entering
    {17, 27, 19, 70, 71, 105, 72, 73, 104, 102, -1}, // head coupling on, axes, recalibrate, vignette mode / strength / turn threshold, dynamic resolution on / minimum, steady game clock, performance overlay
    {5, 6, 7, 8, 11, 20, 21, 79, -1, -1, -1},         // UI width/distance, cursor, recenter now, auto-recenter, mouse smoothing
    {22, 23, 24, 42, 43, 74, 76, 77, -1, -1, -1},     // SimHub output on, port, smoothing, view switch smoothing, vehicle, motion strength, tilt limit, test sweep
    {81, 83, 82, 84, 89, 68, 87, 67, 88, -1, -1}, // force feedback on, third person, wheel device / strength, joystick device / strength, test pulse, debug overlay, status
    {100, 90, 91, 92, 93, 94, 95, 96, 97, 98, 99}, // which device, then its per-effect strengths (wheel: the first 6)
    {10, 29, 12, 44, 78, 107, 133, 134, 135, 136, 137, -1},  // recenter key, panel key, first person key, mouse block key, screenshot key, VR / flat switch key, music keys
    {45, 49, 46, 50, 47, 51, 48, 52, 65, 66, 69, 108, 109, 138, 139, 140, 141, 142, -1},  // button bindings and their hold times: VR menu, recenter, first person, mouse block, motion output on/off, bucket dump, VR / flat switch; music buttons
    {54, 55, 56, 57, 58, 59, 63, 60, -1, -1, -1},     // foveation: mode, sharp zone, blend zone, strength, centre X/Y, debug zones, status (with gaze)
    {120, 121, 122, 123, 125, 126, 129, 130, 131, 152, 143, 132, 144, 146, 147, 148, 149, 150, 151, 145, 127, 128, -1},  // music: source, play/pause (now playing), next, previous, volume, shuffle, popup, popup time, autoplay, player in the cab, place it, its size, placing distance, folder, stations
};
static int tabCount(int t) { int n = 0; while (n < TAB_MAX && TAB_ITEMS[t][n] > 0) n++; return (t == 6 && g_fxDev == 0 && n > 7) ? 7 : n; }  // FFB fx: the wheel has no tool effects. Ends at -1 or 0 (unfilled slots of a row are 0; no item has id 0)
static int panelCurItem() { return TAB_ITEMS[g_panelTab][g_panelSel]; }
static bool arActive() { return g_autoRecenter && !g_arDone && g_arStartMs != 0; }
static bool g_rbHeld[256];
static float g_fps = 0.0f, g_waitAvg = 0.0f;

// Steps a device choice through Auto, each force feedback device found, None.
static void ffbCycle(char *sel, size_t n, int d) {
    std::vector<std::string> opt;
    opt.push_back("");
    { std::lock_guard<std::mutex> lk(g_ffbNameMx); for (auto &s : g_ffbNames) opt.push_back(s); }
    opt.push_back("none");
    int cur = 0;
    for (int i = 0; i < (int)opt.size(); i++) if (opt[i] == sel) { cur = i; break; }
    cur = (cur + (int)opt.size() + (d < 0 ? -1 : 1)) % (int)opt.size();
    snprintf(sel, n, "%s", opt[cur].c_str());
}
static void applyRenderScale();
static int musCabSlot();
static bool musCabOk();
static void musicPlaceStart();
static void panelItem(int i, char *name, size_t ns, char *val, size_t vs) {
    static const char *cur[] = {"Auto-hide", "Always", "Never"};
    static const char *mir[] = {"Off", "Current eye", "Side by side"};
    val[0] = 0;
    switch (i) {
        case 1: snprintf(name, ns, "Pitch offset"); snprintf(val, vs, "%+.0f deg", g_pitchOff); break;
        case 102: snprintf(name, ns, "Performance overlay"); snprintf(val, vs, "%s", g_perfHud ? "On" : "Off"); break;
        case 103: snprintf(name, ns, "Face cab forward on entering"); snprintf(val, vs, "%s", g_vehRecenter ? "On" : "Off"); break;
        case 104: snprintf(name, ns, "Steady game clock"); snprintf(val, vs, "%s", g_gameClock ? "On" : "Off"); break;
        case 101: snprintf(name, ns, "Horizon roll"); snprintf(val, vs, "%+.1f deg", g_rollOff); break;
        case 2: snprintf(name, ns, "Eye height offset"); snprintf(val, vs, "%+.2f m", g_heightOff); break;
        case 3: snprintf(name, ns, "First person on foot  [5 = toggle]"); snprintf(val, vs, "%s", g_fpOn ? "On" : "Off"); break;
        case 4: snprintf(name, ns, "World scale"); snprintf(val, vs, "%.2f x", g_xrScale); break;
        case 5: snprintf(name, ns, "UI panel width"); snprintf(val, vs, "%.1f m", g_uiWidth); break;
        case 6: snprintf(name, ns, "UI panel distance"); snprintf(val, vs, "%.1f m", g_uiDist); break;
        case 7: snprintf(name, ns, "Mouse cursor"); snprintf(val, vs, "%s", cur[g_cursorMode]); break;
        case 8: snprintf(name, ns, "Cursor hide delay"); snprintf(val, vs, "%.1f s", g_cursorHide); break;
        case 9: snprintf(name, ns, "Desktop mirror"); snprintf(val, vs, "%s", mir[g_mirror]); break;
        case 10: snprintf(name, ns, "Recenter key  [5 = rebind]"); snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyRecenter) ? "press a key..." : vkDisplay(g_keyRecenter).c_str()); break;
        case 11: snprintf(name, ns, "Recenter now  [5]"); break;
        case 12: snprintf(name, ns, "First person key  [5 = rebind]"); snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyFp) ? "press a key..." : vkDisplay(g_keyFp).c_str()); break;
        case 13: snprintf(name, ns, "Both eyes every frame  [5]"); snprintf(val, vs, "%s", g_dualSetting ? "On" : "Off (alternate)"); break;
        case 14: snprintf(name, ns, "First person: eye height"); snprintf(val, vs, "%+.2f m", g_fpUp); break;
        case 15: snprintf(name, ns, "First person: eye forward"); snprintf(val, vs, "%+.2f m", g_fpFwd); break;
        case 19: snprintf(name, ns, "Recalibrate mouse sensitivity  [5]"); snprintf(val, vs, "%s", g_cplCal >= 0 ? "calibrating..." : (g_kY != 0.0f ? "calibrated" : "pending")); break;
        case 20: snprintf(name, ns, "Auto-recenter at start  [5]"); snprintf(val, vs, "%s", g_autoRecenter ? "On" : "Off"); break;
        case 21: snprintf(name, ns, "Auto-recenter countdown"); snprintf(val, vs, "%.0f s", g_arSecs); break;
        case 29: snprintf(name, ns, "VR panel key  [5 = rebind]"); snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyPanel) ? "press a key..." : vkDisplay(g_keyPanel).c_str()); break;
        case 133: case 134: case 135: case 136: case 137: {
            const int m = i - 133;
            snprintf(name, ns, "%s key  [5 = rebind, 4 = clear]", kMusKeyName[m]);
            snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyMus[m]) ? "press a key..." : vkDisplay(g_keyMus[m]).c_str());
            break;
        }
        case 120: snprintf(name, ns, "Source"); snprintf(val, vs, "%s", g_musSource ? "Internet radio" : "Local music"); break;
        case 121: case 127: case 128: {
            const music::Info mi = g_musStarted ? music::info() : music::Info();
            auto u8 = [](const std::wstring &w) { char b[200]; const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, b, sizeof b, nullptr, nullptr); if (n <= 0) b[0] = 0; b[sizeof b - 1] = 0; return std::string(b); };
            if (i == 121) {
                snprintf(name, ns, "Play / pause  [5]");
                static const char *st[] = {"Stopped", "Playing", "Paused", "Connecting...", "Error"};
                std::string what = mi.source == music::SRC_RADIO ? u8(mi.station) : u8(mi.title);
                if (mi.source == music::SRC_RADIO && !mi.title.empty()) what = u8(mi.title);
                if (!g_musStarted) what = "press 5 to start";
                else if (mi.state == music::ST_ERROR) what = u8(mi.error);
                if (what.size() > 34) { size_t k = 31; while (k > 0 && ((unsigned char)what[k] & 0xC0) == 0x80) k--; what = what.substr(0, k) + "..."; }
                snprintf(val, vs, "%s%s%s", g_musStarted ? st[mi.state < 0 || mi.state > 4 ? 0 : mi.state] : "Off", what.empty() ? "" : ": ", what.c_str());
            } else if (i == 127) {
                snprintf(name, ns, "Music folder  [5 = rescan]");
                std::wstring f = musicFolder();
                while (!f.empty() && (f.back() == L'\\' || f.back() == L'/')) f.pop_back();
                const size_t sl = f.find_last_of(L"\\/");
                std::string v = u8(sl == std::wstring::npos ? f : f.substr(sl + 1));
                if (g_musStarted && mi.source == music::SRC_LOCAL) { char c[32]; snprintf(c, sizeof c, " (%d files)", mi.count); v += c; }
                snprintf(val, vs, "%s", v.c_str());
            } else {
                snprintf(name, ns, "Radio stations  [5 = reload]");
                if (g_musStarted && mi.source == music::SRC_RADIO) snprintf(val, vs, "%d in radio.txt", mi.count); else snprintf(val, vs, "radio.txt");
            }
            break;
        }
        case 122: snprintf(name, ns, "Next track / station  [5]"); break;
        case 143: { static const char *m[] = {"Off", "On changes", "Always"}; snprintf(name, ns, "Player in the cab"); snprintf(val, vs, "%s", m[g_musCab < 0 || g_musCab > 2 ? 0 : g_musCab]); break; }
        case 132: {
            snprintf(name, ns, "Place player in this cab  [5, 4 = clear]");
            if (g_musPlaceSlot >= 0) snprintf(val, vs, "look at the spot...");
            else if (!musCabOk()) snprintf(val, vs, "get in a vehicle first");
            else if (g_musSpotCur >= 0) snprintf(val, vs, "cab %d of %d: placed", g_musSpotCur + 1, (int)g_musSpots.size());
            else snprintf(val, vs, "not placed (%d cabs saved)", (int)g_musSpots.size());
            break;
        }
        case 144:
            if (g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size()) { snprintf(name, ns, "Cab player size (this cab)"); snprintf(val, vs, "%.1f cm", g_musSpots[g_musSpotCur].W * 100.0f); }
            else { snprintf(name, ns, "Cab player size (new spots)"); snprintf(val, vs, "%.0f cm", g_musCabW * 100.0f); }
            break;
        case 146: case 147: case 148: case 149: case 150: case 151: {  // v0.10.4: fine adjustment of this cab's spot, in the card's own axes
            static const char *nm[] = {"Move left / right", "Move down / up", "Move away / nearer", "Turn left / right", "Tilt back / forward", "Roll left / right"};
            snprintf(name, ns, "  %s", nm[i - 146]);
            if (g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size()) snprintf(val, vs, i <= 148 ? "4 / 6: 0.5 cm" : "4 / 6: 1 deg");
            else snprintf(val, vs, "place it first");
            break;
        }
        case 145: snprintf(name, ns, "Placing distance"); snprintf(val, vs, "%.0f cm", g_musPlaceD * 100.0f); break;
        case 123: snprintf(name, ns, "Previous track / station  [5]"); break;
        case 125: snprintf(name, ns, "Volume"); snprintf(val, vs, "%d %%", g_musVol); break;
        case 126: snprintf(name, ns, "Shuffle  [5]"); snprintf(val, vs, "%s", g_musShuffle ? "On" : "Off"); break;
        case 152: snprintf(name, ns, "Player opacity"); snprintf(val, vs, "%d %%", g_musAlpha); break;
        case 129: snprintf(name, ns, "Player popup on changes  [5]"); snprintf(val, vs, "%s", g_musPopup ? "On" : "Off"); break;
        case 130: snprintf(name, ns, "Popup time"); snprintf(val, vs, "%d s", g_musPopupS); break;
        case 131: snprintf(name, ns, "Play music when the game starts  [5]"); snprintf(val, vs, "%s", g_musAutoplay ? "On" : "Off"); break;
        case 107: snprintf(name, ns, "VR / flat switch key  [5 = rebind]"); snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyFlat) ? "press a key..." : vkDisplay(g_keyFlat).c_str()); break;
        case 78: snprintf(name, ns, "Screenshot key  [5 = rebind]"); snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyShot) ? "press a key..." : vkDisplay(g_keyShot).c_str()); break;
        case 44: snprintf(name, ns, "Mouse block while driving key  [5 = rebind]"); snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyMouseBlk) ? "press a key..." : vkDisplay(g_keyMouseBlk).c_str()); break;
        case 45: case 46: case 47: case 48: case 65: case 69: case 108: case 138: case 139: case 140: case 141: case 142: {
            const int a = btnRowBind(i);
            snprintf(name, ns, "%s button  [5 = set, 4 = clear]", kBindName[a]);
            if (g_padCap == a) snprintf(val, vs, a == 5 ? "press it / move the axis..." : "press a button...");
            else if (g_bind[a].ax > 0) {
                char d[20];
                snprintf(d, sizeof d, "%.17s", g_bind[a].dev);
                snprintf(val, vs, "%s axis %d %c", d, g_bind[a].ax - 1, g_bind[a].axDir > 0 ? '+' : '-');
            } else if (g_bind[a].nb > 0) {
                char b[48] = "";
                for (int j = 0; j < g_bind[a].nb; j++) { char t[8]; snprintf(t, sizeof t, "%s%d", j ? "+" : "", g_bind[a].btn[j]); strncat(b, t, sizeof b - strlen(b) - 1); }
                char d[20];
                snprintf(d, sizeof d, "%.17s", g_bind[a].dev);
                snprintf(val, vs, "%s #%s", d, b);
            } else snprintf(val, vs, "%s", a == 0 ? "LB+RB (default)" : (a == 1 ? "LB (default)" : (a == 5 ? "None (guessed from the soil)" : "None")));
            break;
        }
        case 49: case 50: case 51: case 52: case 66: case 109: {
            const int a = holdRowBind(i);
            snprintf(name, ns, "%s hold time", kBindName[a]);
            if (g_bind[a].hold <= 0.0f) snprintf(val, vs, "Instant");
            else snprintf(val, vs, "%.1f s", g_bind[a].hold);
            break;
        }
        case 62: snprintf(name, ns, "Match headset projection  [5]"); snprintf(val, vs, "%s", g_matchFov ? "On" : "Off (symmetric)"); break;
        case 54: snprintf(name, ns, "Foveated rendering  [5]"); snprintf(val, vs, "%s", g_fovMode == 0 ? "Off" : (g_fovMode == 1 ? "Fixed" : "Tracked (eyes)")); break;
        case 55: snprintf(name, ns, "Sharp zone"); snprintf(val, vs, "%d %%", g_fovInner); break;
        case 56: snprintf(name, ns, "Blend zone ends at"); snprintf(val, vs, "%d %%", g_fovOuter); break;
        case 57: { static const char *st[] = {"Mild", "Balanced", "Aggressive"}; snprintf(name, ns, "Strength"); snprintf(val, vs, "%s", st[g_fovStrength]); break; }
        case 63: snprintf(name, ns, "Show foveated zones (debug)  [5]"); snprintf(val, vs, "%s", g_fovDebug ? "On" : "Off"); break;
        case 58: snprintf(name, ns, "Sharp zone centre X"); snprintf(val, vs, "%+d %%", g_fovX); break;
        case 59: snprintf(name, ns, "Sharp zone centre Y"); snprintf(val, vs, "%+d %%", g_fovY); break;
        case 60:
            snprintf(name, ns, "Foveated status");
            if (!g_fovMode) snprintf(val, vs, "off");
            else if (!g_xrOk) snprintf(val, vs, "waiting for the headset");
            else if (!g_vrsSet) snprintf(val, vs, "SDL3_real.dll is old, rebuild");
            else if (g_vrsTier >= 0 && g_vrsTier < 2) snprintf(val, vs, "GPU lacks VRS tier 2");
            else if (g_vrsBuilt) snprintf(val, vs, "%s", g_fovMode == 2 ? (g_vrsTracking ? "following your eyes" : "no gaze data, fixed") : "active");
            if (g_vrsBuilt && g_fovMode == 2 && g_vrsTracking) snprintf(val, vs, "eyes %+.0f / %+.0f deg", g_gazeHeadYaw, g_gazeHeadPitch);
            else snprintf(val, vs, "starting...");
            break;
        case 61: {
            snprintf(name, ns, "Eye tracking");
            const int gs = vrxr::gazeStatus();
            if (gs == 2) snprintf(val, vs, "live %+.0f / %+.0f deg", g_gazeHeadYaw, g_gazeHeadPitch);
            else snprintf(val, vs, "%s", gs == 0 ? "not offered" : "no data");
            break;
        }
        case 40: snprintf(name, ns, g_dynOn ? "Render scale (maximum)  [5 = apply now]" : "Render scale  [5 = apply now]"); snprintf(val, vs, "%d %%%s", g_renderScale, effScale() != g_scaleApplied ? " *" : ""); break;
        case 70: {
            static const char *vm[] = {"Off", "Dynamic", "Always"};
            snprintf(name, ns, "Comfort vignette");
            snprintf(val, vs, "%s", vm[g_vigMode]);
            break;
        }
        case 79: snprintf(name, ns, "Mouse smoothing"); if (g_msSmoothMs) snprintf(val, vs, "%d ms", g_msSmoothMs); else snprintf(val, vs, "Off"); break;
        case 71: snprintf(name, ns, "Vignette strength"); snprintf(val, vs, "%d %%", g_vigPct); break;
        case 105: snprintf(name, ns, "Vignette turn threshold (dynamic)"); snprintf(val, vs, "%d deg/s", g_vigDeg); break;
        case 72: snprintf(name, ns, "Dynamic resolution  [5]"); snprintf(val, vs, "%s", g_dynOn ? "On" : "Off"); break;
        case 73:
            snprintf(name, ns, "Dynamic resolution minimum");
            if (g_dynOn && g_dynCur > 0) snprintf(val, vs, "%d %%  (now %d %%)", g_dynMin, effScale());
            else snprintf(val, vs, "%d %%", g_dynMin);
            break;
        case 74: snprintf(name, ns, "Motion strength"); snprintf(val, vs, "%d %%", g_simStrength); break;
        case 76: snprintf(name, ns, "Tilt limit"); snprintf(val, vs, "%d deg", g_simTiltMax); break;
        case 77:
            snprintf(name, ns, g_simTestMs ? "Rig test: RUNNING (5 = stop)" : "Rig test sweep, 12 s  [5]");
            break;
        case 27: snprintf(name, ns, "Head coupling axes  [5]"); snprintf(val, vs, "%s", g_cplAxes ? "Horizontal only" : "Both"); break;
        case 41: snprintf(name, ns, "Cockpit position lock (sway)"); snprintf(val, vs, "%d %%", g_posLock); break;
        case 80: snprintf(name, ns, "Cockpit rotation lock  [5]"); snprintf(val, vs, "%s", g_rotLock ? (g_rotLockOn ? "On (active)" : "On") : "Off"); break;
        case 106: snprintf(name, ns, "Play flat on the monitor  [5]"); snprintf(val, vs, "%s = back to VR", vkDisplay(g_keyFlat).c_str()); break;
        case 26: snprintf(name, ns, "Loading screen  [5]"); snprintf(val, vs, "%s", g_loadScr ? "On" : "Off"); break;
        case 90: case 91: case 92: case 93: case 94: case 95: case 96: case 97: case 98: case 99:
            snprintf(name, ns, "%s", kFxName[i - 90]); snprintf(val, vs, "%d %%", g_fx[g_fxDev][i - 90]); break;
        case 100: snprintf(name, ns, "Adjusting  [5 = switch]"); snprintf(val, vs, "%s", g_fxDev ? "Joystick" : "Wheel"); break;
        case 68: snprintf(name, ns, "Force feedback in third person  [5]"); snprintf(val, vs, "%s", g_ffbTp ? "On (tool effects)" : "Off (light centring)"); break;
        case 67: { static const char *dm[] = {"Off", "Wheel", "Joystick", "Both"}; snprintf(name, ns, "Debug overlay"); snprintf(val, vs, "%s", dm[g_ffbDbgMode & 3]); break; }
        case 64: snprintf(name, ns, "Lock mouse look in the cockpit  [5]"); snprintf(val, vs, "%s", g_mouseBlock ? "On" : "Off"); break;
        case 81: snprintf(name, ns, "Force feedback  [5]"); snprintf(val, vs, "%s", g_ffbOn ? "On" : "Off"); break;
        case 82: snprintf(name, ns, "Wheel strength"); snprintf(val, vs, "%d %%", g_ffbGain); break;
        case 89: snprintf(name, ns, "Joystick strength"); snprintf(val, vs, "%d %%", g_ffbStickPct); break;
        case 85: snprintf(name, ns, "Centring spring / damper"); snprintf(val, vs, "%d %%", g_ffbSpring); break;
        case 86: snprintf(name, ns, "Effects (slope, jolts, rumble)"); snprintf(val, vs, "%d %%", g_ffbFx); break;
        case 83: snprintf(name, ns, "Wheel"); snprintf(val, vs, "%.40s", !g_ffbWheel[0] ? "Auto" : (!strcmp(g_ffbWheel, "none") ? "None" : g_ffbWheel)); break;
        case 84: snprintf(name, ns, "Joystick (2 axes)"); snprintf(val, vs, "%.40s", !g_ffbStick[0] ? "Auto" : (!strcmp(g_ffbStick, "none") ? "None" : g_ffbStick)); break;
        case 87: snprintf(name, ns, g_ffbTestMs ? "Test: RUNNING (5 = stop)" : "Test: push right, left, rumble  [5]"); break;
        case 88: snprintf(name, ns, "Status"); snprintf(val, vs, "%.60s", g_ffbStatus); break;
        case 22: snprintf(name, ns, "SimHub motion output  [5]"); snprintf(val, vs, "%s", g_simOn ? "On" : "Off"); break;
        case 23: snprintf(name, ns, "SimHub UDP port"); snprintf(val, vs, "%d", g_simPort); break;
        case 43: {
            snprintf(name, ns, "Vehicle for SimHub profile");
            if (g_vehSel > 0) snprintf(val, vs, "%s", kVehName[g_vehSel - 1]);
            else if (g_vehDet >= 0) snprintf(val, vs, "Auto: %s", kVehName[g_vehDet]);
            else snprintf(val, vs, "Auto");
            break;
        }
        case 53: snprintf(name, ns, "Third person motion (experimental)  [5]"); snprintf(val, vs, "%s", g_tpTrack ? "On" : "Off (held)"); break;
        case 42: snprintf(name, ns, "View switch smoothing"); snprintf(val, vs, "%.1f s", g_simRampS); break;
        case 24: snprintf(name, ns, "Motion smoothing"); snprintf(val, vs, "%.0f ms", g_simSmoothMs); break;
        case 25: snprintf(name, ns, "Status"); snprintf(val, vs, "%s", g_simStatus == 0 ? "Disabled" : (g_simStatus == 1 ? "Idle, not in a vehicle" : "Sending motion")); break;
        case 17: snprintf(name, ns, "Head-coupled camera (culling)  [5]"); snprintf(val, vs, "%s", g_couple ? "On" : "Off"); break;
        default: snprintf(name, ns, "First person: pitch"); snprintf(val, vs, "%+.0f deg", g_fpPitch); break;
    }
}
static void panelAdjust(int i, int d) {
    switch (i) {
        case 1: g_pitchOff = clampf(g_pitchOff + 1.0f * d, -60.0f, 60.0f); break;
        case 101: g_rollOff = clampf(std::round((g_rollOff + 0.5f * d) * 2.0f) / 2.0f, -15.0f, 15.0f); break;
        case 2: g_heightOff = clampf(g_heightOff + 0.05f * d, -2.0f, 3.0f); break;
        case 3: g_fpOn = !g_fpOn; break;
        case 4: g_xrScale = clampf(std::round((g_xrScale + 0.05f * d) * 20.0f) / 20.0f, 0.1f, 10.0f); break;
        case 5: g_uiWidth = clampf(g_uiWidth + 0.1f * d, 0.5f, 6.0f); break;
        case 6: g_uiDist = clampf(g_uiDist + 0.1f * d, 0.4f, 6.0f); break;
        case 7: g_cursorMode = (g_cursorMode + 3 + d) % 3; break;
        case 8: g_cursorHide = clampf(g_cursorHide + 0.5f * d, 0.3f, 30.0f); break;
        case 9: g_mirror = (g_mirror + 3 + d) % 3; break;
        case 14: g_fpUp = clampf(g_fpUp + 0.05f * d, -2.0f, 3.0f); break;
        case 15: g_fpFwd = clampf(g_fpFwd + 0.05f * d, -2.0f, 2.0f); break;
        case 16: g_fpPitch = clampf(g_fpPitch + 1.0f * d, -45.0f, 45.0f); break;
        case 13: g_dualSetting = !g_dualSetting; break;
        case 17: g_couple = !g_couple; break;
        case 20: g_autoRecenter = !g_autoRecenter; break;
        case 21: g_arSecs = clampf(g_arSecs + 1.0f * d, 1.0f, 30.0f); break;
        case 22: g_simOn = !g_simOn; break;
        case 81: g_ffbOn = !g_ffbOn; break;
        case 90: case 91: case 92: case 93: case 94: case 95: case 96: case 97: case 98: case 99: g_fx[g_fxDev][i - 90] = (int)clampf((float)(g_fx[g_fxDev][i - 90] + 10 * d), 0.0f, 300.0f); break;
        case 100: g_fxDev = 1 - g_fxDev; if (g_panelSel >= tabCount(g_panelTab)) g_panelSel = tabCount(g_panelTab) - 1; break;
        case 67: g_ffbDbgMode = (g_ffbDbgMode + 4 + d) % 4; break;
        case 68: g_ffbTp = !g_ffbTp; break;
        case 102: g_perfHud = !g_perfHud; break;
        case 103: g_vehRecenter = !g_vehRecenter; break;
        case 104: g_gameClock = !g_gameClock; break;
        case 64: g_mouseBlock = !g_mouseBlock; g_cockpitMouseLock = g_mouseBlock; break;
        case 82: g_ffbGain = (int)clampf((float)(g_ffbGain + 10 * d), 0.0f, 200.0f); break;
        case 89: g_ffbStickPct = (int)clampf((float)(g_ffbStickPct + 10 * d), 0.0f, 200.0f); break;
        case 85: g_ffbSpring = (int)clampf((float)(g_ffbSpring + 10 * d), 0.0f, 200.0f); break;
        case 86: g_ffbFx = (int)clampf((float)(g_ffbFx + 10 * d), 0.0f, 200.0f); break;
        case 83: ffbCycle(g_ffbWheel, sizeof g_ffbWheel, d); break;
        case 84: ffbCycle(g_ffbStick, sizeof g_ffbStick, d); break;
        case 23: g_simPort = (int)clampf((float)(g_simPort + d), 1024.0f, 65535.0f); break;
        case 24: g_simSmoothMs = clampf(g_simSmoothMs + 10.0f * d, 20.0f, 500.0f); break;
        case 43: g_vehSel = (g_vehSel + kVehN + 1 + d) % (kVehN + 1); break;
        case 53: g_tpTrack = !g_tpTrack; break;
        case 42: g_simRampS = clampf(g_simRampS + 0.1f * d, 0.1f, 3.0f); break;
        case 27: g_cplAxes = 1 - g_cplAxes; break;
        case 41: g_posLock = (int)clampf((float)(g_posLock + 5 * d), 0.0f, 100.0f); break;
        case 80: g_rotLock = !g_rotLock; break;
        case 45: case 46: case 47: case 48: case 65: case 69: case 108: case 138: case 139: case 140: case 141: case 142: if (d < 0) bindReset(btnRowBind(i)); break;
        case 49: case 50: case 51: case 52: case 66: case 109: { float &h = g_bind[holdRowBind(i)].hold; h = clampf(std::round((h + 0.5f * d) * 2.0f) / 2.0f, 0.0f, 10.0f); break; }
        case 133: case 134: case 135: case 136: case 137: if (d < 0) { g_keyMus[i - 133] = 0; logf("key %s cleared", kMusKeyName[i - 133]); } break;
        case 120: musicCmd(3); break;
        case 125: g_musVol = (int)clampf((float)(g_musVol + 5 * d), 0.0f, 100.0f); musicEnsure(); music::setVolume(g_musVol); musicShow(); break;
        case 126: g_musShuffle = !g_musShuffle; if (g_musStarted) music::setShuffle(g_musShuffle); break;
        case 129: g_musPopup = !g_musPopup; break;
        case 152: g_musAlpha = (int)clampf((float)(g_musAlpha + 5 * d), 10.0f, 100.0f); break;
        case 143: g_musCab = (g_musCab + 3 + d) % 3; break;
        case 144:
            if (g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size()) {
                float &w = g_musSpots[g_musSpotCur].W;
                w = clampf(std::round(w * 200.0f + d) / 200.0f, 0.04f, 0.60f);
                saveSettings();
            } else g_musCabW = clampf(std::round(g_musCabW * 50.0f + d) / 50.0f, 0.08f, 0.60f);
            break;
        case 146: case 147: case 148: case 149: case 150: case 151:
            if (g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size()) {
                MusSpot &sp = g_musSpots[g_musSpotCur];
                float Rl[9];
                quatToMat(sp.Q, Rl);  // card -> cab axes: card x right, y up, z out of its face (towards you)
                if (i <= 148) {
                    const int ax = i - 146;
                    const float st = 0.005f * g_xrScale * (float)d;  // 0.5 cm in game units
                    for (int k = 0; k < 3; k++) sp.A[k] += Rl[k * 3 + ax] * st;
                } else {
                    const int ax = i == 149 ? 1 : (i == 150 ? 0 : 2);  // turn about the card's up axis, tilt about its right axis, roll about its face normal
                    const float ang = (i == 149 ? -1.0f : 1.0f) * 0.0174533f * (float)d, s2 = std::sin(ang * 0.5f);
                    float dq[4] = {0, 0, 0, std::cos(ang * 0.5f)}, nq[4];
                    dq[ax] = s2;
                    quatMul(sp.Q, dq, nq);
                    quatNormalize(nq);
                    memcpy(sp.Q, nq, sizeof nq);
                }
                g_musMatchNeed = true;  // the offset from the cab reference part is worked out again
                saveSettings();
            }
            break;
        case 145: g_musPlaceD = clampf(std::round(g_musPlaceD * 20.0f + d) / 20.0f, 0.25f, 1.50f); break;
        case 132:
            if (d < 0 && g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size()) {
                logf("music: cab %d spot cleared", g_musSpotCur + 1);
                g_musSpots.erase(g_musSpots.begin() + g_musSpotCur);
                g_musSpotCur = -1;
                saveSettings();
            }
            break;
        case 130: g_musPopupS = (int)clampf((float)(g_musPopupS + d), 1.0f, 30.0f); break;
        case 131: g_musAutoplay = !g_musAutoplay; break;
        case 40: g_renderScale = (int)clampf((float)(g_renderScale + 5 * d), 50.0f, 150.0f); break;
        case 62: g_matchFov = !g_matchFov; break;
        case 70: g_vigMode = (g_vigMode + 3 + d) % 3; break;
        case 79: g_msSmoothMs = (int)clampf((float)(g_msSmoothMs + 5 * d), 0.0f, 100.0f); break;
        case 71: g_vigPct = (int)clampf((float)(g_vigPct + 10 * d), 10.0f, 300.0f); break;
        case 105: {  // 2 deg/s steps up to 20, then 5, then 10 above 100
            const int st = (d > 0 ? g_vigDeg >= 100 : g_vigDeg > 100) ? 10 : (d > 0 ? g_vigDeg >= 20 : g_vigDeg > 20) ? 5 : 2;
            g_vigDeg = (int)clampf((float)(g_vigDeg + st * d), 0.0f, 360.0f);
            break;
        }
        case 72: g_dynOn = !g_dynOn; if (!g_dynOn) { g_dynCur = 0; applyRenderScale(); } break;
        case 73: g_dynMin = (int)clampf((float)(g_dynMin + 5 * d), 50.0f, 95.0f); break;
        case 74: g_simStrength = (int)clampf((float)(g_simStrength + 10 * d), 0.0f, 200.0f); break;
        case 76: g_simTiltMax = (int)clampf((float)(g_simTiltMax + 5 * d), 10.0f, 90.0f); break;
        case 54: g_fovMode = (g_fovMode + 3 + d) % 3; break;
        case 55: g_fovInner = (int)clampf((float)(g_fovInner + 5 * d), 10.0f, 95.0f); if (g_fovOuter < g_fovInner + 5) g_fovOuter = g_fovInner + 5; break;
        case 56: g_fovOuter = (int)clampf((float)(g_fovOuter + 5 * d), (float)g_fovInner + 5.0f, 150.0f); break;
        case 57: g_fovStrength = (g_fovStrength + 3 + d) % 3; break;
        case 63: g_fovDebug = 1 - g_fovDebug; break;
        case 58: g_fovX = (int)clampf((float)(g_fovX + d), -40.0f, 40.0f); break;
        case 59: g_fovY = (int)clampf((float)(g_fovY + d), -40.0f, 40.0f); break;
        default: break;
    }
    g_panelDirty = true;
}
static void panelAction(int i) {
    if (btnRowBind(i) >= 0) {
        g_padCap = btnRowBind(i);
        g_padCapT0 = GetTickCount64();
        g_padCapArmed = false;
    } else if (keyRowPtr(i)) {
        g_rebindPtr = keyRowPtr(i);
        g_rebind = true;
        for (int k = 1; k < 255; k++) g_rbHeld[k] = (GetAsyncKeyState(k) & 0x8000) != 0;
    } else if (i == 11) g_recenter = true;
    else if (i == 13) g_dualSetting = !g_dualSetting;
    else if (i == 120) musicCmd(3);
    else if (i == 121) musicCmd(0);
    else if (i == 122) musicCmd(1);
    else if (i == 123) musicCmd(2);
    else if (i == 126) { g_musShuffle = !g_musShuffle; if (g_musStarted) music::setShuffle(g_musShuffle); }
    else if (i == 127) { if (g_musStarted) music::rescan(musicFolder()); else musicEnsure(); }
    else if (i == 128) { if (g_musStarted) music::reloadStations(); else musicEnsure(); }
    else if (i == 129) g_musPopup = !g_musPopup;
    else if (i == 132) musicPlaceStart();
    else if (i == 143) g_musCab = (g_musCab + 1) % 3;
    else if (i == 131) g_musAutoplay = !g_musAutoplay;
    else if (i == 106) { if (g_xrOk) { g_flatReq = true; logf("flat mode: on requested (VR menu)"); } }
    else if (i == 3) g_fpOn = !g_fpOn;
    else if (i == 17) g_couple = !g_couple;
    else if (i == 19) {  // recalibrate the mouse sensitivity (also forgets the adapted per-mode values)
        g_kY = g_kP = 0.0f;
        memset(g_modeK, 0, sizeof g_modeK);
        g_cplI[0] = g_cplI[1] = 0.0f;
        g_fpOver = 0.0f;
        g_cplRecal = true;
    } else if (i == 20) g_autoRecenter = !g_autoRecenter;
    else if (i == 22) g_simOn = !g_simOn;
    else if (i == 81) g_ffbOn = !g_ffbOn;
    else if (i == 100) { g_fxDev = 1 - g_fxDev; if (g_panelSel >= tabCount(g_panelTab)) g_panelSel = tabCount(g_panelTab) - 1; }
    else if (i == 67) g_ffbDbgMode = (g_ffbDbgMode + 1) % 4;
    else if (i == 68) g_ffbTp = !g_ffbTp;
    else if (i == 102) g_perfHud = !g_perfHud;
    else if (i == 103) g_vehRecenter = !g_vehRecenter;
    else if (i == 104) g_gameClock = !g_gameClock;
    else if (i == 64) { g_mouseBlock = !g_mouseBlock; g_cockpitMouseLock = g_mouseBlock; }
    else if (i == 87) g_ffbTestMs = g_ffbTestMs ? 0 : (g_ffbOn ? GetTickCount64() : 0);
    else if (i == 83) ffbCycle(g_ffbWheel, sizeof g_ffbWheel, 1);
    else if (i == 84) ffbCycle(g_ffbStick, sizeof g_ffbStick, 1);
    else if (i == 53) g_tpTrack = !g_tpTrack;
    else if (i == 27) g_cplAxes = 1 - g_cplAxes;
    else if (i == 40) applyRenderScale();
    else if (i == 72) { g_dynOn = !g_dynOn; if (!g_dynOn) { g_dynCur = 0; applyRenderScale(); } }
    else if (i == 70) g_vigMode = (g_vigMode + 1) % 3;
    else if (i == 77) g_simTestMs = g_simTestMs ? 0 : (g_simOn ? GetTickCount64() : 0);
    else if (i == 54) g_fovMode = (g_fovMode + 1) % 3;
    else if (i == 63) g_fovDebug = 1 - g_fovDebug;
    else if (i == 62) g_matchFov = !g_matchFov;
    else if (i == 26) { g_loadScr = !g_loadScr; vrxr::setLoadingEnabled(g_loadScr || g_flat); }
    g_panelDirty = true;
}

// Paper-and-stationery look to match the game's own menus (cream sheets, ink rules, red stamps), drawn with GDI+.
static ULONG_PTR g_gdipTok = 0;
static float g_arFrac = 1.0f;
static std::wstring wide(const char *s) {  // v0.9.99: UTF-8 when the text is valid UTF-8 (song titles), else Latin-1
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, nullptr, 0);
    if (n > 1) { std::wstring w((size_t)n, L'\0'); MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, &w[0], n); w.resize((size_t)n - 1); return w; }
    std::wstring w;
    while (*s) w.push_back((wchar_t)(unsigned char)*s++);
    return w;
}

static void ensureGdip() {
    static std::mutex m;
    std::lock_guard<std::mutex> lk(m);
    if (g_gdipTok) return;
    Gdiplus::GdiplusStartupInput gin;
    Gdiplus::GdiplusStartup(&g_gdipTok, &gin, nullptr);
}

static const wchar_t *kLoadTips[] = {
    L"Packing the dirt, one lap at a time...", L"Watering the track. Mud is a feature.", L"Checking tyre pressure. Mostly guessing.",
    L"Sliding sideways is still a form of forward.", L"Tightening the roll cage...", L"Warming up the engine and your nerves.",
    L"Brake late, pray early.", L"Loading dust. Lots of dust.", L"Finding grip. Please hold...", L"Polishing the trophy. It'll get dirty anyway.",
    L"The flagger is still looking for the flag.", L"Mud on the visor, smile on the face.", L"Tearing down the wall... again.",
    L"Digging deeper...", L"Moving dirt from here to there. Mostly there.", L"The hole is always bigger than you planned.",
    L"Sharpening the bucket teeth.", L"Dirt is just earth with an attitude.", L"Checking the dig site for buried regrets.",
    L"Dig first, ask questions later.", L"Hydraulics warming up. So is the coffee.", L"Shovel-ready since forever.",
    L"Dumping the load. Gently. Okay, not gently.", L"Digging a hole. Filling a different hole. Nobody asked why.",
    L"Moving the pile from the left pile to the right pile. Productivity!", L"If it's not buried, was it ever lost?",
    L"Excavating the answers. Found a boot.", L"Gravity does the heavy lifting. We just supervise.",
    L"Dirt under the nails, dirt on the screen, dirt in the soul.", L"Building a mountain, one scoop at a time.",
    L"Please do not dig up the cables. Again.", L"Local worm files complaint about the construction noise.",
    L"Dirt: now loading at 100% organic.",
};
// Loading screen (drawn on the watchdog thread, 640 x 320): a job ticket with a turning ring, same paper-and-ink style.
static void loadingRender(double t, uint8_t *rgba, uint32_t W, uint32_t H) {
    using namespace Gdiplus;
    ensureGdip();
    static HDC dc = nullptr;
    static void *bits = nullptr;
    if (!dc) {
        HDC sdc = GetDC(nullptr);
        dc = CreateCompatibleDC(sdc);
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = (LONG)W;
        bi.bmiHeader.biHeight = -(LONG)H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        HBITMAP bm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, sdc);
        if (!bm || !bits) { dc = nullptr; return; }
        SelectObject(dc, bm);
    }
    {
        Graphics g(dc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        std::unique_ptr<FontFamily> famP(new FontFamily(L"Bahnschrift"));
        if (!famP->IsAvailable()) famP.reset(new FontFamily(L"Segoe UI"));
        std::unique_ptr<FontFamily> monoP(new FontFamily(L"Consolas"));
        if (!monoP->IsAvailable()) monoP.reset(new FontFamily(L"Courier New"));
        FontFamily &fam = *famP, &mono = *monoP;
        const Color cInk(255, 38, 34, 30), cGrey(255, 118, 110, 98), cRed(255, 188, 50, 44), cTicket(255, 241, 228, 162);
        g.Clear(Color(255, 24, 26, 24));
        g.TranslateTransform((float)W / 2, (float)H / 2);
        g.RotateTransform(-1.2f);
        g.TranslateTransform(-(float)W / 2, -(float)H / 2);
        SolidBrush sh(Color(90, 0, 0, 0)), tk(cTicket), ink(cInk);
        g.FillRectangle(&sh, 38.0f, 38.0f, 568.0f, 250.0f);
        g.FillRectangle(&tk, 32.0f, 30.0f, 568.0f, 250.0f);
        Pen edge(Color(255, 206, 190, 120), 2.0f);
        g.DrawRectangle(&edge, 32.0f, 30.0f, 568.0f, 250.0f);
        SolidBrush bInk(cInk), bGrey(cGrey), bRed(cRed);
        StringFormat nf(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
        Font fTop(&mono, 20.0f, FontStyleBold, UnitPixel), fBig(&fam, 68.0f, FontStyleBold, UnitPixel), fSub(&fam, 22.0f, FontStyleBold, UnitPixel);
        g.DrawString(L"DIRT TOWN VR", -1, &fTop, PointF(60.0f, 50.0f), &nf, &bGrey);
        g.FillRectangle(&ink, 60.0f, 80.0f, 512.0f, 3.0f);
        // turning ring: a red arc of 100 degrees chasing round a pale track
        const float cx = 130.0f, cy = 185.0f, R = 52.0f;
        Pen track(Color(255, 214, 198, 134), 13.0f), arc(cRed, 13.0f);
        arc.SetStartCap(LineCapRound);
        arc.SetEndCap(LineCapRound);
        g.DrawEllipse(&track, cx - R, cy - R, 2 * R, 2 * R);
        const float a0 = (float)std::fmod(t * 240.0, 360.0);
        g.DrawArc(&arc, cx - R, cy - R, 2 * R, 2 * R, a0 - 90.0f, 100.0f);
        if (g_flat) {  // v0.9.97: flat mode panel instead of the loading text
            g.DrawString(L"FLAT MODE", -1, &fBig, PointF(206.0f, 116.0f), &nf, &bInk);
            Font fTip(&fam, 19.0f, FontStyleBold, UnitPixel);
            StringFormat wf;
            const std::string k8 = vkDisplay(g_keyFlat);
            const std::wstring msg = L"Playing on the monitor. Press " + std::wstring(k8.begin(), k8.end()) + L" or the VR menu key to return to VR.";
            g.DrawString(msg.c_str(), -1, &fTip,
                         RectF(206.0f, 208.0f, 372.0f, 64.0f), &wf, &bGrey);
            goto done;
        }
        {
        const int dots = (int)(t * 2.5) % 4;
        std::wstring lt = L"LOADING";
        for (int i = 0; i < dots; i++) lt += L".";
        g.DrawString(lt.c_str(), -1, &fBig, PointF(206.0f, 116.0f), &nf, &bInk);
        static double lastT = 1e9;
        static int tipBase = -1;
        const int nTips = (int)(sizeof kLoadTips / sizeof kLoadTips[0]);
        if (t < lastT || tipBase < 0) tipBase = (tipBase < 0 ? (int)(GetTickCount64() / 7 % (unsigned)nTips) : tipBase + 1 + (int)(t * 1000.0) % 3);  // a new loading started: begin on a different phrase
        lastT = t;
        const int tip = (tipBase + (int)(t / 5.0)) % nTips;  // then a new phrase every 5 s
        Font fTip(&fam, 19.0f, FontStyleBold, UnitPixel);
        StringFormat wf;
        g.DrawString(kLoadTips[tip], -1, &fTip, RectF(206.0f, 208.0f, 372.0f, 64.0f), &wf, &bGrey);
        }
    done:;
    }
    GdiFlush();
    const uint8_t *src = (const uint8_t *)bits;
    for (size_t i = 0; i < (size_t)W * H; i++) {
        rgba[4 * i + 0] = src[4 * i + 2];
        rgba[4 * i + 1] = src[4 * i + 1];
        rgba[4 * i + 2] = src[4 * i + 0];
        rgba[4 * i + 3] = 255;
    }
}

static bool ffbOverlayOn() { return g_ffbOn && g_ffbDbgMode != 0; }
static void drawPanel() {
    using namespace Gdiplus;
    if (!g_pdc) {
        ensureGdip();
        HDC sdc = GetDC(nullptr);
        g_pdc = CreateCompatibleDC(sdc);
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = PANEL_W;
        bi.bmiHeader.biHeight = -PANEL_H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        g_pbmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &g_pbits, nullptr, 0);
        ReleaseDC(nullptr, sdc);
        if (!g_pbmp || !g_pbits) return;
        SelectObject(g_pdc, g_pbmp);
        g_panelPix.assign((size_t)PANEL_W * PANEL_H * 4, 255);
    }
    if (!g_pbits) return;
    {
        Graphics g(g_pdc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);

        std::unique_ptr<FontFamily> fh(new FontFamily(L"Bahnschrift"));
        if (!fh->IsAvailable()) fh.reset(new FontFamily(L"Segoe UI"));
        std::unique_ptr<FontFamily> fm(new FontFamily(L"Consolas"));
        if (!fm->IsAvailable()) fm.reset(new FontFamily(L"Courier New"));
        std::vector<std::unique_ptr<Font>> fontPool;
        auto F = [&](bool mono, float px, bool bold) -> Font & {
            fontPool.emplace_back(new Font(mono ? fm.get() : fh.get(), px, bold ? FontStyleBold : FontStyleRegular, UnitPixel));
            return *fontPool.back();
        };
        const Color cPaper(255, 238, 231, 208), cInk(255, 38, 34, 30), cGrey(255, 118, 110, 98), cRed(255, 188, 50, 44), cDot(255, 160, 152, 136),
            cTable(255, 60, 66, 54), cTicket(255, 241, 228, 162);
        auto text = [&](const std::wstring &t, const Font &f, const Color &c, float x, float y, float w, StringAlignment al, float h = 80.0f) {
            StringFormat sf(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
            sf.SetAlignment(al);
            SolidBrush br(c);
            g.DrawString(t.c_str(), -1, &f, RectF(x, y, w, h), &sf, &br);
        };
        auto textW = [&](const std::wstring &t, const Font &f) {
            StringFormat sf(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
            RectF bb;
            g.MeasureString(t.c_str(), -1, &f, PointF(0, 0), &sf, &bb);
            return bb.Width;
        };
        auto rrect = [&](GraphicsPath &gp, float x, float y, float w, float h, float r) {
            gp.AddArc(x, y, 2 * r, 2 * r, 180, 90);
            gp.AddArc(x + w - 2 * r, y, 2 * r, 2 * r, 270, 90);
            gp.AddArc(x + w - 2 * r, y + h - 2 * r, 2 * r, 2 * r, 0, 90);
            gp.AddArc(x, y + h - 2 * r, 2 * r, 2 * r, 90, 90);
            gp.CloseFigure();
        };
        auto stamp = [&](float cx, float cy, float w, float h, float ang, const std::wstring &t, float fpx) {
            g.TranslateTransform(cx, cy);
            g.RotateTransform(ang);
            GraphicsPath o, i;
            rrect(o, -w / 2, -h / 2, w, h, 6);
            rrect(i, -w / 2 + 5, -h / 2 + 5, w - 10, h - 10, 3);
            SolidBrush tint(Color(255, 240, 218, 208));
            g.FillPath(&tint, &o);
            Pen p1(cRed, 3.0f), p2(cRed, 1.5f);
            g.DrawPath(&p1, &o);
            g.DrawPath(&p2, &i);
            Font &f = F(false, fpx, true);
            text(t, f, cRed, -w / 2, -h / 2 + (h - fpx * 1.25f) / 2, w, StringAlignmentCenter);
            g.ResetTransform();
        };

        g.Clear(cTable);
        const bool countdown = !g_panelOpen && arActive();
        if (countdown) {  // job ticket with a ring that empties
            g.TranslateTransform(390, 350);
            g.RotateTransform(-1.2f);
            g.TranslateTransform(-390, -350);
            SolidBrush sh(Color(90, 0, 0, 0)), tk(cTicket);
            g.FillRectangle(&sh, 78.0f, 82.0f, 640.0f, 560.0f);
            g.FillRectangle(&tk, 70.0f, 70.0f, 640.0f, 560.0f);
            Pen edge(Color(255, 206, 190, 120), 2.0f);
            g.DrawRectangle(&edge, 70.0f, 70.0f, 640.0f, 560.0f);
            Font &fHead = F(false, 32, true), &fSmall = F(true, 18, false);
            SolidBrush ink(cInk);
            g.FillRectangle(&ink, 100.0f, 150.0f, 580.0f, 4.0f);
            Pen ringBg(Color(255, 214, 198, 134), 16.0f), ring(cRed, 16.0f);
            ring.SetStartCap(LineCapRound);
            ring.SetEndCap(LineCapRound);
            g.DrawEllipse(&ringBg, 240.0f, 230.0f, 300.0f, 300.0f);
            const float frac = g_arFrac < 0 ? 0 : (g_arFrac > 1 ? 1 : g_arFrac);
            if (frac > 0.004f) g.DrawArc(&ring, 240.0f, 230.0f, 300.0f, 300.0f, -90.0f, 360.0f * frac);
            char num[16];
            snprintf(num, sizeof num, "%d", g_arShown > 0 ? g_arShown : 1);
            Font &fBig = F(false, 190, true);
            {   // outline the digits and centre their bounding box on the ring (390, 380)
                FontFamily fam;
                fBig.GetFamily(&fam);
                GraphicsPath np;
                StringFormat nsf(StringFormatFlagsNoWrap);
                np.AddString(wide(num).c_str(), -1, &fam, FontStyleBold, 190.0f, PointF(0.0f, 0.0f), &nsf);
                RectF bb;
                np.GetBounds(&bb);
                Matrix mv;
                mv.Translate(390.0f - (bb.X + bb.Width / 2.0f), 380.0f - (bb.Y + bb.Height / 2.0f));
                np.Transform(&mv);
                SolidBrush numInk(cInk);
                g.FillPath(&numInk, &np);
            }
            stamp(560, 214, 230, 46, -5.0f, L"RECENTERING", 24);
            Font &fTxt = F(true, 17, true);
            text(L"SIT IN YOUR DRIVING POSITION, LOOK STRAIGHT AHEAD.", fTxt, cInk, 80, 548, 620, StringAlignmentCenter);
            text(L"PRESS THE RECENTER KEY TO SKIP THE WAIT.", fTxt, cGrey, 80, 578, 620, StringAlignmentCenter);
            g.ResetTransform();
        } else if (!g_panelOpen && ffbOverlayOn()) {  // force feedback debug overlay (v0.9.70): live output per device
            SolidBrush bg(Color(235, 24, 26, 22));
            g.FillRectangle(&bg, 0.0f, 0.0f, (float)PANEL_W, (float)PANEL_H);
            Font &fH = F(false, 26, true), &fL = F(false, 19, false), &fV = F(true, 17, true), &fS = F(true, 15, false);
            const Color cTxt(255, 232, 226, 208), cDim(255, 150, 146, 132), cBar(255, 214, 160, 60), cTool(255, 120, 190, 120), cNeg(255, 110, 170, 230);
            text(L"FORCE FEEDBACK  DEBUG", fH, cTxt, 20, 10, 740, StringAlignmentNear);
            int shown[2], ns = 0;
            if (g_ffbDbgMode & 1) shown[ns++] = 0;
            if (g_ffbDbgMode & 2) shown[ns++] = 1;
            const float colW = (float)(PANEL_W - 40) / (float)ns;
            for (int c = 0; c < ns; c++) {
                const int r = shown[c];
                const FfbDbg d = g_ffbDbg[r];
                const float x0 = 20.0f + c * colW, bx = x0 + 150.0f, bw = colW - 175.0f;
                std::wstring title = r ? L"JOYSTICK" : L"WHEEL";
                text(title, fH, r ? cTool : cBar, x0, 52, colW - 10, StringAlignmentNear);
                text(d.on ? wide(d.name) : std::wstring(L"(no device)"), fS, cDim, x0, 86, colW - 10, StringAlignmentNear);
                text(d.test ? L"TEST" : (d.tp ? (g_ffbTp ? L"THIRD PERSON (tool effects)" : L"THIRD PERSON (off, light centring)") : (d.live ? L"DRIVING" : L"IDLE (light centring)")), fS, d.test ? cRed : cDim, x0, 106, colW - 10, StringAlignmentNear);
                float y = 138.0f;
                auto bar = [&](const wchar_t *lab, float v, bool sgn, const Color &col, const wchar_t *extra) {
                    text(lab, fL, cTxt, x0, y, 150, StringAlignmentNear);
                    SolidBrush back(Color(255, 52, 54, 48)), fill(col), neg(cNeg);
                    g.FillRectangle(&back, bx, y + 4.0f, bw, 18.0f);
                    if (sgn) {
                        const float m = bx + bw * 0.5f, w = clampf(v, -1.0f, 1.0f) * bw * 0.5f;
                        if (w >= 0) g.FillRectangle(&fill, m, y + 4.0f, w, 18.0f); else g.FillRectangle(&neg, m + w, y + 4.0f, -w, 18.0f);
                        Pen mid(cDim, 1.0f);
                        g.DrawLine(&mid, m, y + 2.0f, m, y + 24.0f);
                    } else g.FillRectangle(&fill, bx, y + 4.0f, clampf(v, 0.0f, 1.0f) * bw, 18.0f);
                    wchar_t num[48];
                    if (extra) swprintf(num, 48, L"%+.2f %s", v, extra); else swprintf(num, 48, sgn ? L"%+.2f" : L"%.2f", v);
                    text(num, fV, cTxt, bx + 4.0f, y + 3.0f, bw - 8.0f, StringAlignmentFar);
                    y += 34.0f;
                };
                if (!d.on) continue;
                bar(L"Centring", d.spring, false, cBar, nullptr);
                bar(L"Damper", d.damper, false, cBar, nullptr);
                bar(r ? L"Push X" : L"Push", d.x, true, cBar, nullptr);
                if (r) bar(L"Push Y", d.y, true, cBar, nullptr);
                wchar_t hz[16];
                swprintf(hz, 16, L"%.0f Hz", d.hz);
                bar(L"Rumble", d.rumble, false, cBar, hz);
                bar(L"  slope", d.slope, false, cDim, nullptr);
                bar(L"  load", d.load, false, cDim, nullptr);
                bar(L"  jolt", d.jolt, false, cDim, nullptr);
                if (r) {
                    wchar_t en[24];
                    swprintf(en, 24, L"%.0f ent.", d.entries);
                    bar(L"Tool", d.tool, false, cTool, en);
                    bar(L"  grinding", d.grind, false, cTool, nullptr);
                    bar(L"  thud", d.thud, false, cTool, nullptr);
                    bar(L"  emptying", d.dump, false, cTool, nullptr);
                }
            }
            text(L"VR menu > FFB > Debug overlay to switch off", fS, cDim, 20, (float)PANEL_H - 30.0f, 740, StringAlignmentNear);
        } else {
            SolidBrush sh(Color(90, 0, 0, 0)), paper(cPaper), ink(cInk);
            g.FillRectangle(&sh, 24.0f, 38.0f, 736.0f, 650.0f);
            g.FillRectangle(&paper, 16.0f, 28.0f, 736.0f, 650.0f);
            Pen edge(Color(255, 205, 197, 172), 2.0f);
            g.DrawRectangle(&edge, 16.0f, 28.0f, 736.0f, 650.0f);
            {   // clipboard clip
                GraphicsPath cp;
                rrect(cp, 318, 6, 132, 46, 8);
                SolidBrush metal(Color(255, 150, 152, 148)), slot(Color(255, 96, 98, 96));
                g.FillPath(&metal, &cp);
                g.FillRectangle(&slot, 340.0f, 24.0f, 88.0f, 9.0f);
            }
            Font &fTitle = F(false, 40, true), &fSmall = F(false, 16, true), &fTab = F(false, NTAB > 10 ? 11 : 12, true);
            text(L"VR OPTIONS", fTitle, cInk, 48, 58, 420, StringAlignmentNear);
            text(L"DIRT TOWN", fSmall, cGrey, 500, 84, 232, StringAlignmentFar);
            text(g_menuDrag ? L"MOVING..." : L"DRAG TITLE: MOVE   RIGHT CLICK: CENTRE", F(false, 11, true), g_menuDrag ? cRed : cGrey, 300, 62, 432, StringAlignmentFar);
            g.FillRectangle(&ink, 48.0f, 116.0f, 684.0f, 4.0f);
            g_panelHits.clear();
            auto mcIn = [&](float x0, float y0, float x1, float y1) { return g_mcx >= x0 && g_mcx <= x1 && g_mcy >= y0 && g_mcy <= y1; };
            for (int t = 0; t < NTAB; t++) {
                std::string up = TAB_NAMES[t];
                for (char &ch : up) ch = (char)toupper((unsigned char)ch);
                const float w = 684.0f / (float)NTAB, x0 = 48.0f + t * w;
                g_panelHits.push_back({x0, 134.0f, x0 + w, 182.0f, 0, t});
                if (t == g_panelTab) stamp(x0 + w / 2, 156, w - 4, 40, -2.0f, wide(up.c_str()), NTAB > 10 ? 12 : 13);
                else text(wide(up.c_str()), fTab, cGrey, x0, 144, w, StringAlignmentCenter);
            }
            Font &fLab = F(false, 24, false), &fLabSel = F(false, 24, true), &fVal = F(true, 22, true), &fHint = F(true, 14, true);
            const int n = tabCount(g_panelTab);
            // SimHub tab: tighter rows, the info lines below need the room. Other tabs: 46 px, tighter when more than 8 rows (v0.9.89:
            // rows past 8 ran into the footer at y 598). v0.9.98: never below 34 px; a tab with more rows than fit scrolls.
            const float rowH = g_panelTab == 6 ? 34.0f : (g_panelTab == 8 ? 37.0f : ((g_panelTab == 4 || g_panelTab == 5) ? 40.0f : (n > 8 ? std::fmax(386.0f / (float)n, 34.0f) : 46.0f)));
            const int vis = (std::max)(1, (int)(394.0f / rowH));
            int &scr = g_panelScroll[g_panelTab];
            g_panelVis = vis;
            if (g_panelSel != g_panelSelShown || g_panelTab != g_panelTabShown) {  // the selection moved (keys / gamepad / click): keep it in view
                if (g_panelSel < scr) scr = g_panelSel;
                if (g_panelSel >= scr + vis) scr = g_panelSel - vis + 1;
                g_panelSelShown = g_panelSel;
                g_panelTabShown = g_panelTab;
            }
            if (scr > n - vis) scr = n - vis;
            if (scr < 0) scr = 0;
            if (n > vis) {
                wchar_t sr[96];
                swprintf(sr, 96, L"%ls ROWS %d-%d OF %d %ls  \x00B7  MOUSE WHEEL SCROLLS", scr > 0 ? L"\x25B2" : L"", scr + 1, scr + vis, n, scr + vis < n ? L"\x25BC" : L"");
                text(sr, fHint, cRed, 48, 184, 684, StringAlignmentFar);
            }
            for (int row = scr; row < n && row < scr + vis; row++) {
                const int id = TAB_ITEMS[g_panelTab][row];
                char name[96], val[96];
                panelItem(id, name, sizeof name, val, sizeof val);
                char *br = strchr(name, '[');
                if (br) { *br = 0; for (char *q = br - 1; q >= name && *q == ' '; --q) *q = 0; }
                const float y = 204.0f + (row - scr) * rowH;
                g_panelHits.push_back({58.0f, y - 7.0f, 742.0f, y + std::fmin(35.0f, rowH - 8.0f), 1, row});
                const bool sel = row == g_panelSel;
                const std::wstring lab = wide(name);
                const Font &fl = sel ? fLabSel : fLab;
                text(lab, fl, sel ? cInk : Color(255, 72, 66, 58), 72, y, 400, StringAlignmentNear);
                const float labEnd = 72 + textW(lab, fl);
                float valStart = 724;
                const std::string v = val;
                const bool isToggle = id != 9 && id != 54 && id != 70 && (v == "On" || v.rfind("Off", 0) == 0);
                if (isToggle) {
                    const bool on = v == "On";
                    Pen box(cInk, 2.5f);
                    g.DrawRectangle(&box, 702.0f, y + 1.0f, 26.0f, 26.0f);
                    if (on) {
                        Pen x(cRed, 3.6f);
                        x.SetStartCap(LineCapRound);
                        x.SetEndCap(LineCapRound);
                        g.DrawLine(&x, 705.0f, y + 5.0f, 727.0f, y + 25.0f);
                        g.DrawLine(&x, 727.0f, y + 3.0f, 706.0f, y + 26.0f);
                    }
                    g_panelHits.push_back({694.0f, y - 3.0f, 738.0f, y + 31.0f, 5, row});
                    valStart = 694;
                    if (id == 3 && g_fpOn && g_inVeh) {
                        const std::wstring w = L"PAUSED IN VEHICLE";
                        text(w, fHint, cRed, 694 - 240, y + 6, 240, StringAlignmentFar);
                        valStart = 694 - textW(w, fHint) - 6;
                    }
                } else if (v.empty()) {  // plain action: a button
                    GraphicsPath bp;
                    rrect(bp, 620, y - 1, 108, 30, 4);
                    SolidBrush dark(cInk);
                    g.FillPath(&dark, &bp);
                    text(L"PRESS 5", fHint, cPaper, 620, y + 6, 108, StringAlignmentCenter);
                    g_panelHits.push_back({620.0f, y - 1.0f, 728.0f, y + 29.0f, 4, row});
                    valStart = 610;
                } else if (keyRowPtr(id)) {  // key cap
                    const std::wstring kv = wide(val);
                    const float w = textW(kv, fVal) + 26;
                    GraphicsPath bp;
                    rrect(bp, 728 - w, y - 1, w, 30, 4);
                    SolidBrush cap(Color(255, 248, 243, 226));
                    Pen cp(cInk, 2.5f);
                    g.FillPath(&cap, &bp);
                    g.DrawPath(&cp, &bp);
                    text(kv, fVal, cInk, 728 - w, y + 1, w, StringAlignmentCenter);
                    g_panelHits.push_back({728.0f - w, y - 1.0f, 728.0f, y + 29.0f, 4, row});
                    valStart = 728 - w - 8;
                } else {
                    const std::wstring vv = wide(val);
                    const bool adj = rowAdjustable(id);
                    const float rx1 = adj ? 690.0f : 728.0f;
                    text(vv, fVal, cInk, rx1 - 300, y + 1, 300, StringAlignmentFar);
                    const float tw = textW(vv, fVal);
                    valStart = rx1 - tw - 4;
                    if (adj) {
                        const float lx = valStart - 30.0f, rx = 698.0f;
                        g_panelHits.push_back({lx, y - 3.0f, rx + 30.0f, y + 31.0f, 6, row});  // v0.9.98: the value control (wheel changes it here only)
                        auto arrowBtn = [&](float x0, bool left, int kind) {
                            const bool hot = mcIn(x0, y - 3.0f, x0 + 30.0f, y + 31.0f);
                            SolidBrush ab(hot ? cRed : cInk);
                            PointF tri[3];
                            if (left) { tri[0] = PointF(x0 + 19.0f, y + 3.0f); tri[1] = PointF(x0 + 6.0f, y + 14.0f); tri[2] = PointF(x0 + 19.0f, y + 25.0f); }
                            else { tri[0] = PointF(x0 + 11.0f, y + 3.0f); tri[1] = PointF(x0 + 24.0f, y + 14.0f); tri[2] = PointF(x0 + 11.0f, y + 25.0f); }
                            g.FillPolygon(&ab, tri, 3);
                            g_panelHits.push_back({x0, y - 3.0f, x0 + 30.0f, y + 31.0f, kind, row});
                        };
                        arrowBtn(lx, true, 2);
                        arrowBtn(rx, false, 3);
                        valStart = lx - 4;
                    }
                    if (id == 40 || btnRowBind(id) >= 0 || id == 121 || id == 127 || id == 128 || id == 132) g_panelHits.push_back({id == 40 ? rx1 - tw - 6.0f : 380.0f, y - 3.0f, id == 40 ? rx1 + 2.0f : 736.0f, y + 31.0f, 4, row});
                }
                Pen dots(cDot, 1.6f);
                dots.SetDashStyle(DashStyleDot);
                if (valStart - 10 > labEnd + 12) g.DrawLine(&dots, labEnd + 12, y + 27, valStart - 10, y + 27);
                if (sel) {  // hand-drawn red box around the whole row (padding clear of the text) plus a pencil arrow in the margin
                    const float bx0 = 58.0f, bx1 = 742.0f, by0 = y - 7.0f, by1 = y + 35.0f;
                    auto wob = [&](float seed, float amp) {
                        std::vector<PointF> pts;
                        auto add = [&](float px, float py, int k) {
                            pts.push_back(PointF(px + amp * std::sin(seed + k * 1.7f), py + amp * std::sin(seed * 1.3f + k * 2.3f)));
                        };
                        int k = 0;
                        const float c = 9.0f;
                        add(bx0 + c, by0, k++);
                        for (float px = bx0 + 140.0f; px < bx1 - 140.0f; px += 140.0f) add(px, by0, k++);
                        add(bx1 - c, by0, k++);
                        add(bx1, by0 + c, k++);
                        add(bx1, by1 - c, k++);
                        add(bx1 - c, by1, k++);
                        for (float px = bx1 - 140.0f; px > bx0 + 140.0f; px -= 140.0f) add(px, by1, k++);
                        add(bx0 + c, by1, k++);
                        add(bx0, by1 - c, k++);
                        add(bx0, by0 + c, k++);
                        return pts;
                    };
                    Pen red(cRed, 3.2f);
                    red.SetLineJoin(LineJoinRound);
                    std::vector<PointF> p1 = wob((float)row * 0.9f + 0.3f, 1.6f);
                    g.DrawClosedCurve(&red, p1.data(), (INT)p1.size(), 0.18f);
                    Pen red2(Color(140, 188, 50, 44), 1.7f);
                    std::vector<PointF> p2 = wob((float)row * 0.9f + 2.1f, 2.0f);
                    for (PointF &q : p2) { q.X += 1.0f; q.Y += 1.2f; }
                    g.DrawClosedCurve(&red2, p2.data(), (INT)p2.size(), 0.18f);
                    Pen arrow(cRed, 3.4f);
                    arrow.SetStartCap(LineCapRound);
                    AdjustableArrowCap cap(4.0f, 4.5f, true);
                    arrow.SetCustomEndCap(&cap);
                    g.DrawLine(&arrow, 22.0f, y + 13.0f, 46.0f, y + 14.5f);
                }
            }
            Pen dots(cDot, 1.6f);
            dots.SetDashStyle(DashStyleDot);
            g.DrawLine(&dots, 48.0f, 590.0f, 732.0f, 590.0f);
            if (g_panelTab == 4) {
                text(g_simStatus == 0 ? L"STATUS:  DISABLED" : (g_simStatus == 1 ? L"STATUS:  IDLE, NOT IN A VEHICLE" : L"STATUS:  SENDING MOTION"), fHint, cInk, 48, 524, 684, StringAlignmentNear);
                text(L"EXPERIMENTAL: data may be jumpy. Keep the rig safe to stop.", fHint, cRed, 48, 544, 684, StringAlignmentNear);
                {
                    char lv[120];
                    snprintf(lv, sizeof lv, "LIVE   PITCH %+.1f   ROLL %+.1f   SPEED %.0f KM/H", g_livePitch, g_liveRoll, g_liveSpeed);
                    text(wide(lv), fHint, cInk, 48, 564, 684, StringAlignmentNear);
                }
            }
            char st[200];
            snprintf(st, sizeof st, "%.0f GAME FPS  |  HEADSET WAIT %.1f MS", g_fps, g_waitAvg);
            for (char *q = st; *q; ++q) *q = (char)toupper((unsigned char)*q);
            text(wide(st), fHint, Color(255, 70, 110, 70), 48, 598, 690, StringAlignmentNear);
            text(L"NUMPAD  7 / 9  TAB   \x00B7   8 / 2  SELECT   \x00B7   4 / 6  CHANGE   \x00B7   5  ACTION", fHint, cGrey, 48, 626, 690, StringAlignmentNear);
            text(L"DIRT TOWN VR " VR_VERSION_W L"  \x00B7  MOD BY LAFFER", fHint, cGrey, 48, 598, 684, StringAlignmentFar);
            text(L"F4  CLOSE + SAVE   \x00B7   MOUSE: CLICK / ARROWS / WHEEL   \x00B7   NUMLOCK ON", fHint, cGrey, 48, 648, 690, StringAlignmentNear);
            {   // mouse cursor
                PointF cp[7] = {PointF(g_mcx, g_mcy), PointF(g_mcx, g_mcy + 24.0f), PointF(g_mcx + 6.0f, g_mcy + 18.5f), PointF(g_mcx + 11.0f, g_mcy + 29.0f),
                                PointF(g_mcx + 15.0f, g_mcy + 27.0f), PointF(g_mcx + 10.5f, g_mcy + 17.0f), PointF(g_mcx + 18.0f, g_mcy + 17.0f)};
                SolidBrush cf(Color(255, 255, 255, 255));
                Pen co(Color(255, 20, 18, 16), 2.2f);
                co.SetLineJoin(LineJoinRound);
                g.FillPolygon(&cf, cp, 7);
                g.DrawPolygon(&co, cp, 7);
            }
        }
    }
    GdiFlush();
    const unsigned char *src = (const unsigned char *)g_pbits;
    for (size_t i = 0; i < (size_t)PANEL_W * PANEL_H; i++) {
        g_panelPix[4 * i + 0] = src[4 * i + 2];
        g_panelPix[4 * i + 1] = src[4 * i + 1];
        g_panelPix[4 * i + 2] = src[4 * i + 0];
        g_panelPix[4 * i + 3] = 255;
    }
    g_panelDirty = false;
}

