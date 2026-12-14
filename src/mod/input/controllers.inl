// input/controllers.inl - gamepads, joysticks and button bindings.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// Gamepad: hold gestures (LB + RB = VR menu, LB = recenter) and VR menu navigation.
// While the menu is open the game gets no gamepad input (reads return 0, axis events are zeroed, presses are dropped).
// ---------------------------------------------------------------------------
static SDL_Gamepad *g_physPad[4] = {nullptr, nullptr, nullptr, nullptr};
static int g_nPhys = 0;
static ULONGLONG g_physNext = 0;
static ULONGLONG g_gestT0[2] = {0, 0};
static bool g_gestFired[2] = {false, false};
static ULONGLONG g_navNext = 0;
static bool g_navPrev[4] = {false, false, false, false};  // A, B, LB, RB

static void applyRenderScale() {
    if (effScale() == g_scaleApplied) {
        return;
    }
    g_scaleApplied = effScale();
    g_scaleMiss = 0;
    if (!g_window || (g_realSwapW == 0u) || (g_realSwapH == 0u) || !g_real.SDL_PushEvent) {
        logf("render scale: %d %% will apply on the next start", effScale());
        return;
    }
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
    ev.window.windowID = g_real.SDL_GetWindowID(g_window);
    ev.window.data1 = static_cast<Sint32>(scaledDim(g_realSwapW));
    ev.window.data2 = static_cast<Sint32>(scaledDim(g_realSwapH));
    g_real.SDL_PushEvent(&ev);
    logf("render scale: %d %% -> %d x %d (resize event sent; if the game does not react the scale returns to 100 %%)",
         effScale(), ev.window.data1, ev.window.data2);
}

static void togglePanelFromPad() {
    if (g_flat) {
        g_flatReq = false;
        logf("flat mode: off requested (gamepad)");
        return;
    }  // flat mode: back to VR
    g_panelOpen = !g_panelOpen;
    g_panelDirty = true;
    if (!g_panelOpen) {
        saveSettings();
        logf("settings saved");
    }
    logf("vr menu %s (gamepad)", g_panelOpen ? "opened" : "closed");
}

struct JoyDev {
    SDL_Joystick *j;
    char name[64];
};

static JoyDev g_joy[8];
static int g_nJoy = 0;

struct BMask {  // up to 128 buttons
    ULONGLONG w[2]{};

    BMask() {
        w[0] = w[1] = 0;
    }

    void set(int b) {
        w[b >> 6] |= 1ULL << (b & 63);
    }

    bool get(int b) const {
        return ((w[b >> 6] >> (b & 63)) & 1ULL) != 0u;
    }

    bool any() const {
        return (w[0] != 0u) || (w[1] != 0u);
    }

    BMask operator&(const BMask &o) const {
        BMask r;
        r.w[0] = w[0] & o.w[0];
        r.w[1] = w[1] & o.w[1];
        return r;
    }

    BMask operator|(const BMask &o) const {
        BMask r;
        r.w[0] = w[0] | o.w[0];
        r.w[1] = w[1] | o.w[1];
        return r;
    }

    BMask minus(const BMask &o) const {
        BMask r;
        r.w[0] = w[0] & ~o.w[0];
        r.w[1] = w[1] & ~o.w[1];
        return r;
    }
};

static ULONGLONG g_joyNext = 0;
static BMask g_joyMask[8];
static ULONGLONG g_bT0[kBindN];
static bool g_bFired[kBindN];
static char g_capName[64];
static BMask g_capMask;

static void fireBind(int a) {
    switch (a) {
        case 0:
            togglePanelFromPad();
            break;
        case 1:
            g_recenter = true;
            g_arDone = true;
            g_panelDirty = true;
            logf("recenter (button binding)");
            break;
        case 2:
            g_fpOn = !g_fpOn;
            g_panelDirty = true;
            logf("first person on foot: %s (button binding)", g_fpOn ? "ON" : "OFF");
            break;
        case 3:
            g_mouseBlock = !g_mouseBlock;
            g_panelDirty = true;
            logf("mouse motion block: %s (button binding)", g_mouseBlock ? "ON" : "OFF");
            break;
        case 7:
        case 8:
        case 9:
        case 10:
        case 11:
            logf("music: %s (button binding)", kBindName[a]);
            musicCmd(a - 7);
            g_panelDirty = true;
            break;
        case 6:
            if (g_xrOk) {
                g_flatReq = !g_flat;
                logf("flat mode: %s requested (button binding)", g_flatReq ? "on" : "off");
            }
            break;
        default:
            g_simOn = !g_simOn;
            g_panelDirty = true;
            saveSettings();
            logf("SimHub motion output: %s (button binding)", g_simOn ? "ON" : "OFF");
            break;
    }
}

// Raw buttons of every joystick (gamepads, wheels, button boxes): user bindings and the capture for the Buttons tab.
static void joysticksStep(ULONGLONG now) {
    if (!(g_real.SDL_WasInit && g_real.SDL_GetJoysticks && g_real.SDL_OpenJoystick && g_real.SDL_GetJoystickButton &&
          g_real.SDL_GetNumJoystickButtons)) {
        return;
    }
    static bool inited = false;
    if (!inited) {  // the game may not use joysticks at all: start the subsystem ourselves, and keep reading while the
                    // VR window is not focused
        inited = true;
        if (g_real.SDL_SetHint) {
            g_real.SDL_SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
        }
        if (((g_real.SDL_WasInit(SDL_INIT_JOYSTICK) & SDL_INIT_JOYSTICK) == 0u) && g_real.SDL_InitSubSystem) {
            const bool ok = g_real.SDL_InitSubSystem(SDL_INIT_JOYSTICK);
            logf("joystick subsystem started by the mod: %s", ok ? "ok" : "failed");
        }
    }
    if ((g_real.SDL_WasInit(SDL_INIT_JOYSTICK) & SDL_INIT_JOYSTICK) == 0u) {
        return;
    }
    if (g_ffbOn && !g_ffbHapReady) {  // force feedback: start SDL's haptic subsystem here (game thread); the FFB thread
                                      // does the rest
        static bool tried = false;
        if (!tried) {
            tried = true;
            if ((g_real.SDL_WasInit(SDL_INIT_HAPTIC) & SDL_INIT_HAPTIC) == 0u) {
                const bool ok = g_real.SDL_InitSubSystem(SDL_INIT_HAPTIC);
                logf("ffb: haptic subsystem started by the mod: %s%s",
                     ok ? "ok" : "failed: ", ok ? "" : g_real.SDL_GetError());
            }
            g_ffbHapReady = (g_real.SDL_WasInit(SDL_INIT_HAPTIC) & SDL_INIT_HAPTIC) != 0;
        }
    }
    if (g_real.SDL_UpdateJoysticks) {
        g_real.SDL_UpdateJoysticks();
    }
    if (now >= g_joyNext) {
        g_joyNext = now + 1500;
        for (int i = 0; i < g_nJoy; i++) {
            if (g_joy[i].j && g_real.SDL_CloseJoystick) {
                g_real.SDL_CloseJoystick(g_joy[i].j);
            }
        }
        g_nJoy = 0;
        int n = 0;
        SDL_JoystickID *ids = g_real.SDL_GetJoysticks(&n);
        if (ids) {
            for (int i = 0; i < n && g_nJoy < 8; i++) {
                SDL_Joystick *j = g_real.SDL_OpenJoystick(ids[i]);
                if (!j) {
                    continue;
                }
                JoyDev &d = g_joy[g_nJoy++];
                d.j = j;
                const char *nm = g_real.SDL_GetJoystickName ? g_real.SDL_GetJoystickName(j) : nullptr;
                snprintf(d.name, sizeof d.name, "%s", nm ? nm : "Joystick");
            }
            if (g_real.SDL_free) {
                g_real.SDL_free(ids);
            }
        }
        static int lastN = -1;
        if (g_nJoy != lastN) {
            lastN = g_nJoy;
            logf("joysticks found: %d", g_nJoy);
            for (int i = 0; i < g_nJoy; i++) {
                logf("  joystick %d: %s, %d buttons", i, g_joy[i].name, g_real.SDL_GetNumJoystickButtons(g_joy[i].j));
                if (g_real.SDL_GetNumJoystickAxes && g_real.SDL_GetNumJoystickHats && g_real.SDL_GetJoystickVendor &&
                    g_real.SDL_GetJoystickProduct && g_real.SDL_IsJoystickHaptic) {
                    logf("    usb %04x:%04x, %d axes, %d hats, force feedback (haptic) %s",
                         static_cast<unsigned>(g_real.SDL_GetJoystickVendor(g_joy[i].j)),
                         static_cast<unsigned>(g_real.SDL_GetJoystickProduct(g_joy[i].j)),
                         g_real.SDL_GetNumJoystickAxes(g_joy[i].j), g_real.SDL_GetNumJoystickHats(g_joy[i].j),
                         g_real.SDL_IsJoystickHaptic(g_joy[i].j) ? "YES" : "no");
                }
            }
        }
    }
    for (int i = 0; i < g_nJoy; i++) {
        BMask m;
        int nb = g_real.SDL_GetNumJoystickButtons(g_joy[i].j);
        if (nb > 128) {
            nb = 128;
        }
        for (int b = 0; b < nb; b++) {
            if (g_real.SDL_GetJoystickButton(g_joy[i].j, b)) {
                m.set(b);
            }
        }
        g_joyMask[i] = m;
    }
    if (g_diagJoy && g_real.SDL_GetNumJoystickAxes && g_real.SDL_GetJoystickAxis) {
        // Axis log for working out how stick input relates to digging: a line whenever an axis moved by more than 1500
        // (of 32767), at most 4 per second per stick and 3000 lines per session. t = seconds, v = speed in the cab
        // (km/h), veh = in a vehicle.
        static Sint16 last[8][16];
        static ULONGLONG lastT[8];
        static unsigned lines = 0;
        for (int i = 0; i < g_nJoy && i < 8; i++) {
            int na = g_real.SDL_GetNumJoystickAxes(g_joy[i].j);
            if (na > 16) {
                na = 16;
            }
            bool moved = false;
            Sint16 cur[16];
            for (int a = 0; a < na; a++) {
                cur[a] = g_real.SDL_GetJoystickAxis(g_joy[i].j, a);
                if (std::abs(static_cast<int>(cur[a]) - static_cast<int>(last[i][a])) > 1500) {
                    moved = true;
                }
            }
            if (moved && now - lastT[i] >= 250 && lines < 3000) {
                lastT[i] = now;
                lines++;
                char b[320];
                int n = snprintf(b, sizeof b, "joyaxis t=%.2f j%d:", static_cast<double>(now) / 1000.0, i);
                for (int a = 0; a < na && n < static_cast<int>(sizeof b) - 12; a++) {
                    n += snprintf(b + n, sizeof b - n, " %d", static_cast<int>(cur[a]));
                }
                logf("%s | veh=%d v=%.1f game_axis_calls=%u", b, g_inVeh ? 1 : 0, g_liveSpeed, g_diagGameAxisCalls);
                for (int a = 0; a < na; a++) {
                    last[i][a] = cur[a];
                }
            }
        }
    }
    if (g_padCap >= 0) {
        // Buttons already down when the capture starts (latching switches, stuck buttons) are ignored until they are
        // released.
        static BMask base[8];
        static Sint16 axBase[8][16];
        if (!g_padCapArmed) {
            for (int i = 0; i < 8; i++) {
                base[i] = i < g_nJoy ? g_joyMask[i] : BMask();
            }
            for (int i = 0; i < g_nJoy; i++) {
                const int na =
                    g_real.SDL_GetNumJoystickAxes ? (std::min)(16, g_real.SDL_GetNumJoystickAxes(g_joy[i].j)) : 0;
                for (int a = 0; a < na; a++) {
                    axBase[i][a] = g_real.SDL_GetJoystickAxis(g_joy[i].j, a);
                }
            }
            g_padCapArmed = true;
            g_capMask = BMask();
            g_capName[0] = 0;
        }
        if (g_padCap == 5 && !g_capMask.any() &&
            g_real.SDL_GetNumJoystickAxes) {  // the bucket dump control may also be an axis: half its range away from
                                              // where it rested
            for (int i = 0; i < g_nJoy; i++) {
                const int na = (std::min)(16, g_real.SDL_GetNumJoystickAxes(g_joy[i].j));
                for (int a = 0; a < na; a++) {
                    const int v = g_real.SDL_GetJoystickAxis(g_joy[i].j, a);
                    const int dv = v - axBase[i][a];
                    if (dv > 16000 || dv < -16000) {
                        PadBind &b = g_bind[5];
                        memset(&b, 0, sizeof b);
                        snprintf(b.dev, sizeof b.dev, "%s", g_joy[i].name);
                        b.ax = a + 1;
                        b.axDir = dv > 0 ? 1 : -1;
                        b.axRest = axBase[i][a];
                        logf("button binding: %s = %s axis %d %s (rests at %d)", kBindName[5], b.dev, a,
                             b.axDir > 0 ? "+" : "-", b.axRest);
                        g_padCap = -1;
                        g_panelDirty = true;
                        saveSettings();
                        return;
                    }
                }
            }
        }
        BMask fresh[8];
        bool any = false;
        for (int i = 0; i < g_nJoy; i++) {
            base[i] = base[i] & g_joyMask[i];
            fresh[i] = g_joyMask[i].minus(base[i]);
            any = any || fresh[i].any();
        }
        if (((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) || now - g_padCapT0 > 20000) {
            g_padCap = -1;
            g_panelDirty = true;
            logf("button binding cancelled");
            return;
        }
        if (any) {
            for (int i = 0; i < g_nJoy; i++) {
                if (!fresh[i].any()) {
                    continue;
                }
                if (g_capName[0] == 0) {
                    snprintf(g_capName, sizeof g_capName, "%s", g_joy[i].name);
                }
                if (strcmp(g_capName, g_joy[i].name) == 0) {
                    g_capMask = g_capMask | fresh[i];
                }
            }
        } else if (g_capMask.any()) {
            PadBind &b = g_bind[g_padCap];
            memset(&b, 0, sizeof b);
            snprintf(b.dev, sizeof b.dev, "%s", g_capName);
            for (int k = 0; k < 128 && b.nb < 3; k++) {
                if (g_capMask.get(k)) {
                    b.btn[b.nb++] = k;
                }
            }
            b.hold = 0.0f;
            logf("button binding: %s = %s, %d button(s) (hold instant)", kBindName[g_padCap], b.dev, b.nb);
            g_padCap = -1;
            g_panelDirty = true;
            saveSettings();
        }
        return;
    }
    for (int a = 0; a < kBindN; a++) {
        const PadBind &b = g_bind[a];
        bool down = false;
        if (b.ax > 0) {  // axis binding (bucket dump): a third of its travel from rest, in the captured direction
            for (int i = 0; i < g_nJoy && !down; i++) {
                if (strcmp(g_joy[i].name, b.dev) != 0 || !g_real.SDL_GetNumJoystickAxes ||
                    b.ax > g_real.SDL_GetNumJoystickAxes(g_joy[i].j)) {
                    continue;
                }
                const int v = g_real.SDL_GetJoystickAxis(g_joy[i].j, b.ax - 1);
                const int travel = b.axDir > 0 ? 32767 - b.axRest : b.axRest + 32768;
                down = (v - b.axRest) * b.axDir > (travel > 6000 ? travel : 6000) / 3;
            }
        }
        if (b.nb > 0) {
            for (int i = 0; i < g_nJoy && !down; i++) {
                if (strcmp(g_joy[i].name, b.dev) != 0) {
                    continue;
                }
                bool all = true;
                for (int k = 0; k < b.nb; k++) {
                    if (b.btn[k] > 127 || !g_joyMask[i].get(b.btn[k])) {
                        all = false;
                    }
                }
                down = all;
            }
        }
        if (a == 5) {  // bucket dump: a held state for the force feedback, not an action
            if (down != g_dumpCtl) {
                g_dumpCtl = down;
                if (g_diag) {
                    logf("bucket dump control %s", down ? "held" : "released");
                }
            }
            continue;
        }
        if (!down) {
            g_bT0[a] = 0;
            g_bFired[a] = false;
            continue;
        }
        if (g_bT0[a] == 0u) {
            g_bT0[a] = now;
        }
        if (!g_bFired[a] && static_cast<double>(now - g_bT0[a]) >= static_cast<double>(b.hold) * 1000.0) {
            g_bFired[a] = true;
            if (!g_panelOpen || a == 0) {
                fireBind(a);
            }
        }
    }
}

static void controllersStep() {
    const ULONGLONG now = GetTickCount64();
    joysticksStep(now);
    if (!(g_real.SDL_WasInit && ((g_real.SDL_WasInit(SDL_INIT_GAMEPAD) & SDL_INIT_GAMEPAD) != 0u) &&
          g_real.SDL_GetGamepads && g_real.SDL_OpenGamepad)) {
        return;
    }
    if (now >= g_physNext) {  // (re)open the connected gamepads
        g_physNext = now + 1500;
        for (int i = 0; i < g_nPhys; i++) {
            if (g_physPad[i] && g_real.SDL_CloseGamepad) {
                g_real.SDL_CloseGamepad(g_physPad[i]);
            }
        }
        g_nPhys = 0;
        int n = 0;
        SDL_JoystickID *ids = g_real.SDL_GetGamepads(&n);
        if (ids) {
            for (int i = 0; i < n && g_nPhys < 4; i++) {
                SDL_Gamepad *gp = g_real.SDL_OpenGamepad(ids[i]);
                if (gp) {
                    g_physPad[g_nPhys++] = gp;
                }
            }
            if (g_real.SDL_free) {
                g_real.SDL_free(ids);
            }
        }
    }
    bool up = false;
    bool dn = false;
    bool lf = false;
    bool rt = false;
    bool bA = false;
    bool bB = false;
    bool bL = false;
    bool bR = false;
    for (int i = 0; i < g_nPhys; i++) {
        SDL_Gamepad *p = g_physPad[i];
        auto const B = [&](SDL_GamepadButton b) {
            return g_real.SDL_GetGamepadButton(p, b);
        };
        up |= B(SDL_GAMEPAD_BUTTON_DPAD_UP);
        dn |= B(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
        lf |= B(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
        rt |= B(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
        bA |= B(SDL_GAMEPAD_BUTTON_SOUTH);
        bB |= B(SDL_GAMEPAD_BUTTON_EAST);
        bL |= B(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
        bR |= B(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        const Sint16 ax = g_real.SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTX);
        const Sint16 ay = g_real.SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTY);
        if (ay < -20000) {
            up = true;
        }
        if (ay > 20000) {
            dn = true;
        }
        if (ax < -20000) {
            lf = true;
        }
        if (ax > 20000) {
            rt = true;
        }
    }
    if (g_padCap >= 0) {
        up = dn = lf = rt = bA = bB = bL = bR = false;  // capturing a button: the menu pad controls stand still
    }

    // hold gestures: LB + RB = VR menu, LB alone = recenter (not while the menu is open)
    {
        const bool both = bL && bR && g_bind[0].nb == 0;
        const bool left = bL && !bR && !g_panelOpen && g_bind[1].nb == 0;
        if (both) {
            if (g_gestT0[0] == 0u) {
                g_gestT0[0] = now;
            }
            if (!g_gestFired[0] &&
                static_cast<double>(now - g_gestT0[0]) >= static_cast<double>(g_bind[0].hold) * 1000.0) {
                g_gestFired[0] = true;
                togglePanelFromPad();
            }
        } else {
            g_gestT0[0] = 0;
            g_gestFired[0] = false;
        }
        if (left) {
            if (g_gestT0[1] == 0u) {
                g_gestT0[1] = now;
            }
            if (!g_gestFired[1] &&
                static_cast<double>(now - g_gestT0[1]) >= static_cast<double>(g_bind[1].hold) * 1000.0) {
                g_gestFired[1] = true;
                g_recenter = true;
                g_arDone = true;
                g_panelDirty = true;
                logf("recenter (gamepad gesture)");
            }
        } else {
            g_gestT0[1] = 0;
            g_gestFired[1] = false;
        }
    }

    if (!g_panelOpen) {
        g_navPrev[0] = bA;
        g_navPrev[1] = bB;
        g_navPrev[2] = bL;
        g_navPrev[3] = bR;
        g_navNext = 0;
        return;
    }
    // menu navigation: D-pad / left stick = select + change, A = action, B = close + save, LB / RB = previous / next
    // tab
    const bool anyDir = up || dn || lf || rt;
    if (!anyDir) {
        g_navNext = 0;
    } else if (now >= g_navNext) {
        g_navNext = now + 260;
        const int n = tabCount(g_panelTab);
        if (up) {
            g_panelSel = (g_panelSel + n - 1) % n, g_panelDirty = true;
        } else if (dn) {
            g_panelSel = (g_panelSel + 1) % n, g_panelDirty = true;
        } else if (lf) {
            panelAdjust(panelCurItem(), -1);
        } else if (rt) {
            panelAdjust(panelCurItem(), +1);
        }
    }
    if (bA && !g_navPrev[0]) {
        panelAction(panelCurItem());
    }
    if (bB && !g_navPrev[1]) {
        togglePanelFromPad();
    }
    for (int k = 0; k < 2; k++) {
        const bool d = (k != 0) ? bR : bL;
        if (d && !g_navPrev[2 + k] && g_panelOpen) {
            g_panelSelTab[g_panelTab] = g_panelSel;
            g_panelTab = (g_panelTab + NTAB + ((k != 0) ? 1 : -1)) % NTAB;
            {
                const int cap = tabCount(g_panelTab) - 1;
                g_panelSel = g_panelSelTab[g_panelTab] < cap ? g_panelSelTab[g_panelTab] : cap;
            }
            g_panelDirty = true;
        }
    }
    g_navPrev[0] = bA;
    g_navPrev[1] = bB;
    g_navPrev[2] = bL;
    g_navPrev[3] = bR;
}

// mouse cursor: shown in menus (mouse moving, game not capturing the mouse), hidden while driving
static POINT g_lastPt = {-1, -1};
static ULONGLONG g_lastMove = 0;

// True while the game uses the mouse as a menu cursor (cursor visible, no relative camera-look mode): head coupling
// must not inject then.
static bool menuCursorNow() {
    if (!g_real.SDL_CursorVisible()) {
        return false;
    }
    if (g_window && g_real.SDL_GetWindowRelativeMouseMode(g_window)) {
        return false;
    }
    return true;
}

static bool cursorWanted(const POINT &pt) {
    const ULONGLONG now = GetTickCount64();
    if (pt.x != g_lastPt.x || pt.y != g_lastPt.y) {
        g_lastPt = pt;
        g_lastMove = now;
    }
    if (g_cursorMode == 2) {
        return false;
    }
    if (g_cursorMode == 1) {
        return true;
    }
    if (!g_real.SDL_CursorVisible()) {
        return false;
    }
    if (g_window && g_real.SDL_GetWindowRelativeMouseMode(g_window)) {
        return false;
    }
    return static_cast<double>(now - g_lastMove) < static_cast<double>(g_cursorHide) * 1000.0;
}
