// telemetry/force_feedback.inl - force feedback on wheels and joysticks.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// Direct force feedback: SDL haptic effects on a wheel and / or an FFB joystick, from the vehicle motion (same source as SimHub).
// The game itself never sends force feedback. Runs on its own thread at 100 Hz so slow USB effect updates never stall a frame.
// Effects per device: spring (centring, heavier with speed), damper, constant force (slope pull, sideways load, jolts), sine (rumble).
// ---------------------------------------------------------------------------
struct FfbDev {
    SDL_Haptic *h = nullptr;
    SDL_HapticID id = 0;
    int role = 0;  // 1 wheel (one axis), 2 joystick (two axes)
    std::string name;
    int axes = 0;
    Uint32 feat = 0;
    bool steer = false;  // effects use the single steering axis
    SDL_HapticEffectID eSpr = -1, eDmp = -1, eCon = -1, eSin = -1;
    SDL_HapticEffect spr, dmp, con, sin;
    float lSpr = -1, lDmp = -1, lCx = 9, lCy = 9, lSm = -1, lSp = -1;
    double tCon = 0, tSin = 0, tCnd = 0;
};
static std::string lowerStr(const std::string &s) { std::string o = s; for (char &c : o) c = (char)tolower((unsigned char)c); return o; }
static bool ffbStickName(const std::string &n) {
    const std::string l = lowerStr(n);
    static const char *k[] = {"ab9", "ab6", "stick", "joystick", "flight", "hotas", "vpforce", "rhino", "brunner", "fssb"};
    for (const char *w : k) if (l.find(w) != std::string::npos) return true;
    return false;
}
static bool ffbVirtual(const std::string &n) { return lowerStr(n).find("vjoy") != std::string::npos; }

static void ffbDir(SDL_HapticDirection &d, const FfbDev &v, float x, float y) {
    memset(&d, 0, sizeof d);
    if (v.steer) { d.type = SDL_HAPTIC_STEERING_AXIS; return; }
    d.type = SDL_HAPTIC_CARTESIAN;
    if (v.role == 2 && v.axes >= 2) {
        const float l = std::sqrt(x * x + y * y);
        if (l < 1e-4f) { d.dir[0] = 10000; return; }
        d.dir[0] = (Sint32)(10000.0f * x / l);
        d.dir[1] = (Sint32)(10000.0f * y / l);
    } else d.dir[0] = 10000;
}
static void ffbCond(SDL_HapticEffect &e, const FfbDev &v, Uint16 type, float k) {
    memset(&e, 0, sizeof e);
    e.condition.type = type;
    ffbDir(e.condition.direction, v, 1.0f, 0.0f);
    e.condition.length = SDL_HAPTIC_INFINITY;
    const Sint16 c = (Sint16)(clampf(k, 0.0f, 1.0f) * 32767.0f);
    for (int a = 0; a < 3; a++) {
        if (a > 0 && !(v.role == 2 && v.axes >= 2 && a == 1)) continue;
        e.condition.right_sat[a] = e.condition.left_sat[a] = 0xFFFF;
        e.condition.right_coeff[a] = e.condition.left_coeff[a] = c;
    }
}
static void ffbConst(SDL_HapticEffect &e, const FfbDev &v, float x, float y) {
    memset(&e, 0, sizeof e);
    e.constant.type = SDL_HAPTIC_CONSTANT;
    e.constant.length = SDL_HAPTIC_INFINITY;
    if (v.role == 2 && v.axes >= 2 && !v.steer) {
        ffbDir(e.constant.direction, v, x, y);
        e.constant.level = (Sint16)(clampf(std::sqrt(x * x + y * y), 0.0f, 1.0f) * 32767.0f);
    } else {
        ffbDir(e.constant.direction, v, 1.0f, 0.0f);
        e.constant.level = (Sint16)(clampf(x, -1.0f, 1.0f) * 32767.0f);
    }
}
static void ffbSine(SDL_HapticEffect &e, const FfbDev &v, float mag, float periodMs) {
    memset(&e, 0, sizeof e);
    e.periodic.type = SDL_HAPTIC_SINE;
    ffbDir(e.periodic.direction, v, 1.0f, 0.0f);
    e.periodic.length = SDL_HAPTIC_INFINITY;
    e.periodic.period = (Uint16)clampf(periodMs, 10.0f, 1000.0f);
    e.periodic.magnitude = (Sint16)(clampf(mag, 0.0f, 1.0f) * 32767.0f);
}

static void ffbClose(FfbDev &v) {
    if (!v.h) return;
    g_real.SDL_StopHapticEffects(v.h);
    for (SDL_HapticEffectID e : {v.eSpr, v.eDmp, v.eCon, v.eSin}) if (e >= 0) g_real.SDL_DestroyHapticEffect(v.h, e);
    g_real.SDL_CloseHaptic(v.h);
    logf("ffb: released %s", v.name.c_str());
    v = FfbDev();
}

static SDL_HapticEffectID ffbMake(FfbDev &v, SDL_HapticEffect &e, const char *what) {
    const SDL_HapticEffectID id = g_real.SDL_CreateHapticEffect(v.h, &e);
    if (id < 0) { logf("ffb: %s: %s effect not created: %s", v.name.c_str(), what, g_real.SDL_GetError()); return -1; }
    if (!g_real.SDL_RunHapticEffect(v.h, id, 1)) logf("ffb: %s: %s effect did not start: %s", v.name.c_str(), what, g_real.SDL_GetError());
    return id;
}

static bool ffbOpen(FfbDev &v, SDL_HapticID id, const std::string &name, int role) {
    v = FfbDev();
    v.h = g_real.SDL_OpenHaptic(id);
    if (!v.h) { logf("ffb: could not open %s: %s", name.c_str(), g_real.SDL_GetError()); return false; }
    v.id = id; v.name = name; v.role = role;
    v.feat = g_real.SDL_GetHapticFeatures(v.h);
    v.axes = g_real.SDL_GetNumHapticAxes(v.h);
    v.steer = (role == 1);
    if (v.feat & SDL_HAPTIC_GAIN) g_real.SDL_SetHapticGain(v.h, 100);
    if (v.feat & SDL_HAPTIC_AUTOCENTER) g_real.SDL_SetHapticAutocenter(v.h, 0);
    if (v.feat & SDL_HAPTIC_CONSTANT) {
        ffbConst(v.con, v, 0.0f, 0.0f);
        v.eCon = ffbMake(v, v.con, "constant");
        if (v.eCon < 0 && v.steer) {  // driver refuses the single steering axis: address the first axis instead
            v.steer = false;
            ffbConst(v.con, v, 0.0f, 0.0f);
            v.eCon = ffbMake(v, v.con, "constant (axis 1)");
        }
    }
    if (v.feat & SDL_HAPTIC_SPRING) { ffbCond(v.spr, v, SDL_HAPTIC_SPRING, 0.0f); v.eSpr = ffbMake(v, v.spr, "spring"); }
    if (v.feat & SDL_HAPTIC_DAMPER) { ffbCond(v.dmp, v, SDL_HAPTIC_DAMPER, 0.0f); v.eDmp = ffbMake(v, v.dmp, "damper"); }
    if (v.feat & SDL_HAPTIC_SINE) { ffbSine(v.sin, v, 0.0f, 50.0f); v.eSin = ffbMake(v, v.sin, "sine"); }
    logf("ffb: %s opened as the %s: %d axes, features 0x%x, %s, effects: spring %s, damper %s, constant %s, sine %s", name.c_str(), role == 1 ? "wheel" : "joystick",
         v.axes, (unsigned)v.feat, v.steer ? "steering axis" : "cartesian axes", v.eSpr >= 0 ? "ok" : "-", v.eDmp >= 0 ? "ok" : "-", v.eCon >= 0 ? "ok" : "-", v.eSin >= 0 ? "ok" : "-");
    return true;
}

// Sends an effect only when its value moved enough, and not more often than the given interval (USB writes are slow on some bases).
static void ffbApply(FfbDev &v, double now, float spr, float dmp, float cx, float cy, float sm, float sp) {
    if (!v.h) return;
    if (now - v.tCnd > 0.1 && (std::fabs(spr - v.lSpr) > 0.01f || std::fabs(dmp - v.lDmp) > 0.01f)) {
        v.tCnd = now;
        if (v.eSpr >= 0 && std::fabs(spr - v.lSpr) > 0.01f) { ffbCond(v.spr, v, SDL_HAPTIC_SPRING, spr); g_real.SDL_UpdateHapticEffect(v.h, v.eSpr, &v.spr); v.lSpr = spr; }
        if (v.eDmp >= 0 && std::fabs(dmp - v.lDmp) > 0.01f) { ffbCond(v.dmp, v, SDL_HAPTIC_DAMPER, dmp); g_real.SDL_UpdateHapticEffect(v.h, v.eDmp, &v.dmp); v.lDmp = dmp; }
    }
    if (v.eCon >= 0 && now - v.tCon > 0.015 && (std::fabs(cx - v.lCx) > 0.008f || std::fabs(cy - v.lCy) > 0.008f)) {
        v.tCon = now;
        ffbConst(v.con, v, cx, cy);
        g_real.SDL_UpdateHapticEffect(v.h, v.eCon, &v.con);
        v.lCx = cx; v.lCy = cy;
    }
    if (v.eSin >= 0 && now - v.tSin > 0.05 && (std::fabs(sm - v.lSm) > 0.01f || std::fabs(sp - v.lSp) > 2.0f)) {
        v.tSin = now;
        ffbSine(v.sin, v, sm, sp);
        g_real.SDL_UpdateHapticEffect(v.h, v.eSin, &v.sin);
        v.lSm = sm; v.lSp = sp;
    }
}

static DWORD WINAPI ffbThread(LPVOID) {
    FfbDev dev[2];  // [0] wheel, [1] joystick
    HANDLE tm = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS);
    if (tm) { LARGE_INTEGER due; due.QuadPart = -100000LL; SetWaitableTimer(tm, &due, 10, nullptr, nullptr, FALSE); }
    double tScan = -10.0, tPrev = 0.0, tLog = 0.0;
    std::string selW, selS, lastList;
    float yawPrev = 0.0f, yawRate = 0.0f, aSlow[3] = {0, 0, 0}, kick[2] = {0, 0}, kickDecay = 0.0f, texture = 0.0f;
    bool haveYaw = false;
    unsigned kicks = 0;
    bool wasOn = false;
    for (;;) {
        if (tm) WaitForSingleObject(tm, 100); else Sleep(10);
        if (!g_ffbOn || !g_ffbHapReady) {
            if (wasOn) { ffbClose(dev[0]); ffbClose(dev[1]); wasOn = false; logf("ffb: off"); }
            snprintf(g_ffbStatus, sizeof g_ffbStatus, "%s", g_ffbOn ? "starting..." : "Off");
            tScan = -10.0;
            continue;
        }
        wasOn = true;
        const double now = qpcSeconds();
        const std::string wSel = g_ffbWheel, sSel = g_ffbStick;
        if (now - tScan > 3.0 || wSel != selW || sSel != selS) {  // device scan: pick the wheel and joystick, (re)open when the choice changed
            tScan = now;
            selW = wSel; selS = sSel;
            int n = 0;
            SDL_HapticID *ids = g_real.SDL_GetHaptics(&n);
            std::vector<std::pair<SDL_HapticID, std::string>> found;
            for (int i = 0; ids && i < n; i++) {
                const char *nm = g_real.SDL_GetHapticNameForID(ids[i]);
                found.push_back({ids[i], nm ? nm : "Force feedback device"});
            }
            if (ids) g_real.SDL_free(ids);
            std::string list;
            for (auto &f : found) list += f.second + "\n";
            if (list != lastList) {
                lastList = list;
                { std::lock_guard<std::mutex> lk(g_ffbNameMx); g_ffbNames.clear(); for (auto &f : found) g_ffbNames.push_back(f.second); }
                logf("ffb: %d force feedback device(s) found", (int)found.size());
                for (auto &f : found) logf("  ffb device: %s%s", f.second.c_str(), ffbVirtual(f.second) ? " (virtual, not used automatically)" : (ffbStickName(f.second) ? " (joystick)" : " (wheel)"));
                FILE *lf = fopen((std::string(g_dir) + "vrprobe_ffb_devices.txt").c_str(), "wb");  // the launcher lists these
                if (lf) { fwrite(list.data(), 1, list.size(), lf); fclose(lf); }
            }
            const std::string *want[2] = {&wSel, &sSel};
            for (int r = 0; r < 2; r++) {
                int pick = -1;
                if (*want[r] == "none") pick = -1;
                else if (!want[r]->empty()) { for (int i = 0; i < (int)found.size(); i++) if (found[i].second == *want[r]) { pick = i; break; } }
                else for (int i = 0; i < (int)found.size(); i++) {
                    const std::string &nm = found[i].second;
                    if (ffbVirtual(nm) || ffbStickName(nm) != (r == 1)) continue;
                    if (r == 0 && !sSel.empty() && nm == sSel) continue;
                    if (r == 1 && !wSel.empty() && nm == wSel) continue;
                    pick = i;
                    break;
                }
                if (pick >= 0 && dev[1 - r].h && dev[1 - r].id == found[pick].first) pick = -1;  // the same device cannot be both
                if (pick < 0) { if (dev[r].h) ffbClose(dev[r]); continue; }
                if (dev[r].h && dev[r].id == found[pick].first) continue;
                if (dev[r].h) ffbClose(dev[r]);
                ffbOpen(dev[r], found[pick].first, found[pick].second, r + 1);
            }
            std::string st;
            for (int r = 0; r < 2; r++) if (dev[r].h) { if (!st.empty()) st += ", "; st += (r ? "stick: " : "wheel: ") + dev[r].name; }
            snprintf(g_ffbStatus, sizeof g_ffbStatus, "%s", st.empty() ? (found.empty() ? "no force feedback device" : "no device chosen") : st.c_str());
        }
        double dt = now - tPrev;
        tPrev = now;
        if (dt <= 0.0 || dt > 0.2) dt = 0.01;
        const float fdt = (float)dt;

        SimShared sh;
        EnterCriticalSection(&g_simCs);
        sh = g_simSh;
        LeaveCriticalSection(&g_simCs);
        const bool fresh = sh.stamp > 0.0 && (now - sh.stamp) < 0.3;
        bool live = fresh && sh.inCtl && !g_panelOpen;
        // third person: the speed and attitude are the last cockpit values, held. With the option on, those driving effects fade
        // to neutral over a second while the tool effects stay live; with it off, force feedback idles as on foot.
        static float tpFade = 1.0f;
        const bool tp = live && sh.held;
        if (tp && !g_ffbTp) live = false;
        tpFade = tp ? (std::max)(0.0f, tpFade - fdt / 1.0f) : 1.0f;
        // yaw rate (deg/s), smoothed
        if (fresh) {
            if (haveYaw) {
                float dy = sh.yaw - yawPrev;
                while (dy > 180.0f) dy -= 360.0f;
                while (dy < -180.0f) dy += 360.0f;
                yawRate += (fdt / (0.12f + fdt)) * (dy / fdt - yawRate);
            }
            yawPrev = sh.yaw;
            haveYaw = true;
        } else { haveYaw = false; yawRate = 0.0f; }

        const float G = g_ffbGain * 0.01f, inv = g_ffbInvert ? -1.0f : 1.0f;
        const int veh = sh.veh;
        const bool tracked = (veh == 3 || veh == 4);  // dozer, excavator
        static const float base[kVehN] = {0.45f, 0.55f, 0.6f, 0.7f, 0.6f};
        const float b = (veh >= 0 && veh < kVehN) ? base[veh] : 0.5f;
        const float spd = live ? sh.speed * tpFade : 0.0f, sp01 = clampf(spd / 30.0f, 0.0f, 1.0f);

        // Effect components before the per-device effect settings (v0.9.70: each device has its own g_fx row).
        float sprB, dmpB, slope[2] = {0, 0}, load[2] = {0, 0}, jolt[2] = {0, 0}, rumB = 0.0f, sp = 50.0f;
        if (live) {
            sprB = b * (tracked ? 0.8f : (0.45f + 0.55f * sp01));
            dmpB = 0.15f + 0.25f * b + (tracked ? 0.1f : 0.2f * sp01);
            // jolts: acceleration far from its slow average (bumps, hitting things)
            const float a[3] = {sh.surge, sh.sway, sh.heave};
            float jerk = 0.0f, hp[3];
            for (int i = 0; i < 3; i++) { hp[i] = a[i] - aSlow[i]; aSlow[i] += (fdt / (0.25f + fdt)) * (a[i] - aSlow[i]); jerk += hp[i] * hp[i]; }
            jerk = std::sqrt(jerk);
            if (jerk > 4.0f && kickDecay < 0.3f) {
                const float m = clampf((jerk - 4.0f) / 12.0f + 0.25f, 0.0f, 1.0f);
                const float sx = std::fabs(hp[1]) > 0.5f ? (hp[1] > 0 ? 1.0f : -1.0f) : ((kicks & 1) ? 1.0f : -1.0f);
                kick[0] = m * sx;
                kick[1] = m * (hp[0] > 0 ? -1.0f : 1.0f);
                kickDecay = 1.0f;
                kicks++;
            }
            texture += (fdt / (0.3f + fdt)) * (std::fabs(hp[2]) - texture);
            const float kd = kickDecay * kickDecay;
            kickDecay = (std::max)(0.0f, kickDecay - fdt / 0.12f);
            slope[0] = 0.6f * tpFade * std::sin(sh.roll * 0.0174533f);
            slope[1] = 0.5f * tpFade * std::sin(sh.pitch * 0.0174533f);
            load[0] = 0.3f * clampf(sh.sway / 6.0f, -1.0f, 1.0f);
            load[1] = 0.25f * clampf(sh.surge / 6.0f, -1.0f, 1.0f);
            jolt[0] = 0.7f * kick[0] * kd;
            jolt[1] = 0.6f * kick[1] * kd;
            // rumble: engine idle, tracks or road, surface texture from the vertical acceleration, excavator swing
            const float swing = (veh == 4) ? clampf(std::fabs(yawRate) / 40.0f, 0.0f, 1.0f) : 0.0f;
            rumB = clampf(0.04f + (tracked ? 0.1f : 0.06f) * clampf(spd / 15.0f, 0.0f, 1.0f) + 0.03f * texture + 0.08f * swing, 0.0f, 0.35f);
            const float hz = tracked ? clampf(10.0f + spd * 1.6f, 10.0f, 40.0f) : clampf(18.0f + spd * 0.4f, 18.0f, 45.0f);
            sp = 1000.0f / hz;
        } else {  // on foot, menu open or no data: light centring only, no pushing
            sprB = 0.15f;
            dmpB = 0.1f;
            kickDecay = 0.0f;
        }
        // test: 1 s push right, 1 s push left, 1 s rumble (with the menu open); not affected by the effect settings
        const ULONGLONG tms = g_ffbTestMs;
        bool test = false;
        float tstX = 0.0f, tstR = 0.0f;
        if (tms) {
            const ULONGLONG el = GetTickCount64() - tms;
            if (el >= 3000) { g_ffbTestMs = 0; logf("ffb: test done"); }
            else {
                static ULONGLONG logged = 0;
                if (logged != tms) { logged = tms; logf("ffb: test: 1 s push right (positive), 1 s push left, 1 s rumble"); }
                test = true;
                tstX = el < 1000 ? 0.5f : (el < 2000 ? -0.5f : 0.0f);
                tstR = el >= 2000 ? 0.4f : 0.0f;
            }
        }
        // tool contact (joystick only): the bucket / blade in the soil stiffens the stick, grinds, and thuds on first contact
        static float toolC = 0.0f, toolSlow = 0.0f, thud = 0.0f;
        {
            const bool tf = live && (now - g_toolT) < 0.25;
            const float raw = tf ? clampf(std::pow(clampf((g_toolSlots - 1.0f) / 30.0f, 0.0f, 1.0f), 0.7f), 0.0f, 1.0f) : 0.0f;
            toolC += (fdt / ((raw > toolC ? 0.03f : 0.15f) + fdt)) * (raw - toolC);
            if (toolC - toolSlow > 0.2f && thud < 0.2f) thud = 1.0f;
            toolSlow += (fdt / (0.4f + fdt)) * (toolC - toolSlow);
            thud = (std::max)(0.0f, thud - fdt / 0.15f);
            static bool inC = false;
            static float peak = 0.0f;
            static double tC0 = 0.0;
            if (!inC && toolC > 0.1f) { inC = true; peak = 0.0f; tC0 = now; }
            if (inC) peak = (std::max)(peak, (float)g_toolSlots);
            if (inC && toolC < 0.03f) { inC = false; logf("ffb: tool contact %.1f s, peak %.0f entries", now - tC0, peak); }
        }
        // bucket emptying (v0.9.69): a load held for 1.5 s (steady contact entries, the "held level") that falls to under 65 % of it for
        // 0.15 s; ends when nearly empty or when the load comes back. Not for the dozer (blade, no bucket). v0.9.68 reacted to every
        // dip while digging (67 events of 0.0 to 0.3 s).
        static float dump = 0.0f;
        {
            static float slS = 0.0f, heldLvl = 0.0f, heldT = 0.0f, lowT = 0.0f;
            static bool dumping = false;
            static double tD0 = 0.0;
            static float dPeakLvl = 0.0f;
            const bool tf = live && (now - g_toolT) < 0.25 && veh != 3;
            const float sl = tf ? (float)g_toolSlots : 0.0f;
            slS += (fdt / (0.12f + fdt)) * (sl - slS);
            if (!dumping) {
                if (slS > 5.0f && std::fabs(slS - heldLvl) < 0.35f * (heldLvl > 1.0f ? heldLvl : 1.0f)) heldT += fdt;
                else if (slS > 5.0f && slS > heldLvl) heldT = 0.0f;
                if (slS >= 0.65f * heldLvl) heldLvl += (fdt / (0.6f + fdt)) * (slS - heldLvl);
                if (slS < 2.0f && heldLvl < 3.0f) heldT = 0.0f;
                if (heldT > 1.5f && heldLvl >= 6.0f && slS < 0.65f * heldLvl) lowT += fdt; else lowT = 0.0f;
                if (lowT > 0.15f) { dumping = true; tD0 = now; dPeakLvl = heldLvl; }
            } else if (slS < 1.0f || slS > 0.9f * dPeakLvl || now - tD0 > 6.0) {
                dumping = false; heldT = 0.0f; lowT = 0.0f; heldLvl = slS;
                logf("ffb: bucket emptying %.1f s (load %.0f entries)", now - tD0, dPeakLvl);
            }
            float target = dumping ? clampf(0.5f + 0.5f * (1.0f - slS / (dPeakLvl > 1.0f ? dPeakLvl : 1.0f)), 0.0f, 1.0f) : 0.0f;
            // v0.9.72: with a "Bucket dump control" bound (Buttons tab), emptying follows that control instead of the guess above:
            // the bucket counts as loaded after real digging contact (8+ entries for half a second), and holding the dump control
            // with a loaded bucket pours for up to 2.5 s (strong at first, fading), then the bucket counts as empty.
            static bool loaded = false;
            static float digT = 0.0f, pourT = 0.0f, loadLvl = 0.0f;
            static double tP0 = 0.0;
            const bool ctlBound = g_bind[5].nb > 0 || g_bind[5].ax > 0;
            if (ctlBound) {
                if (dumping) { dumping = false; heldT = 0.0f; lowT = 0.0f; }
                const float ent = (live && (now - g_toolT) < 0.25) ? (float)g_toolSlots : 0.0f;
                if (ent >= 8.0f && !g_dumpCtl) { digT += fdt; loadLvl = (std::max)(loadLvl, ent); } else if (ent < 3.0f) digT = 0.0f;
                if (digT > 0.5f && !loaded) { loaded = true; pourT = 0.0f; }
                target = 0.0f;
                if (loaded && g_dumpCtl && live) {
                    if (pourT == 0.0f) tP0 = now;
                    pourT += fdt;
                    target = clampf(1.0f - pourT / 2.5f, 0.0f, 1.0f) * (0.55f + 0.45f * clampf(loadLvl / 40.0f, 0.0f, 1.0f));
                    if (ent > 3.0f) target = (std::max)(target, 0.5f);  // soil still sliding over the edge
                    if (pourT >= 2.5f) { loaded = false; digT = 0.0f; logf("ffb: bucket emptying %.1f s (dump control, load %.0f entries)", now - tP0, loadLvl); loadLvl = 0.0f; }
                } else if (loaded && pourT > 0.3f && !g_dumpCtl) {  // let go part way: what was poured is gone
                    logf("ffb: bucket emptying %.1f s (dump control released early, load %.0f entries)", now - tP0, loadLvl);
                    loaded = false; digT = 0.0f; loadLvl = 0.0f; pourT = 0.0f;
                } else if (!g_dumpCtl) pourT = 0.0f;
            }
            dump += (fdt / (0.08f + fdt)) * (target - dump);
        }
        const float KT = g_ffbToolPct * 0.01f;
        // ease the pushing forces and rumble in / out (no snap when entering a vehicle or closing the menu)
        static float sSl[2], sLo[2], sJo[2], sRu = 0.0f;
        const float ea = fdt / (0.06f + fdt);
        for (int k = 0; k < 2; k++) { sSl[k] += ea * (slope[k] - sSl[k]); sLo[k] += ea * (load[k] - sLo[k]); sJo[k] += ea * (jolt[k] - sJo[k]); }
        sRu += ea * (rumB - sRu);
        for (int r = 0; r < 2; r++) {
            FfbDev &v = dev[r];
            FfbDbg &dbg = g_ffbDbg[r];
            dbg.on = v.h != nullptr;
            snprintf(dbg.name, sizeof dbg.name, "%.40s", v.h ? v.name.c_str() : "");
            if (!v.h) continue;
            const int *fx = g_fx[r];
            auto F = [&](int i) { return fx[i] * 0.01f; };
            const float g = clampf(r == 1 ? g_ffbStickPct * 0.01f : G, 0.0f, 2.0f);  // each device has its own strength
            // wheel: one axis, sideways forces; joystick: X sideways, Y forward / back. A joystick base moves a short lever,
            // so the same force reads much weaker there: the joystick gets 1.8x centring, 3x pushing and 2.5x rumble (v0.9.64).
            const float kS = r == 1 ? 1.8f : 1.0f, kP = r == 1 ? 3.0f : 1.0f, kR = r == 1 ? 2.5f : 1.0f;
            float spr = F(FX_SPRING) * sprB * kS, dmp = F(FX_DAMPER) * dmpB * kS;
            float cx = inv * kP * (F(FX_SLOPE) * sSl[0] + F(FX_LOAD) * sLo[0] + F(FX_JOLT) * sJo[0]);
            float cy = r == 1 ? inv * kP * (F(FX_SLOPE) * sSl[1] + F(FX_LOAD) * sLo[1] + F(FX_JOLT) * sJo[1]) : 0.0f;
            float rum = F(FX_RUMBLE) * sRu * kR, per = sp;
            float tSpr = 0.0f, tDmp = 0.0f, tSm = 0.0f, tSp = sp, grind = 0.0f, th = 0.0f, dmpOut = 0.0f;
            if (test) { spr = F(FX_SPRING) * 0.1f; dmp = 0.0f; cx = inv * tstX; cy = 0.0f; rum = tstR; per = 50.0f; }
            else if (r == 1 && KT > 0.0f && (toolC > 0.02f || thud > 0.0f || dump > 0.02f)) {
                tSpr = KT * F(FX_TSTIFF) * 0.45f * toolC;
                tDmp = KT * F(FX_TSTIFF) * 0.4f * toolC;
                grind = KT * F(FX_TGRIND) * 0.12f * toolC;
                th = KT * F(FX_TTHUD) * 0.5f * thud * thud;
                tSm = (std::max)(grind, th);
                tSp = th > grind ? 1000.0f / 22.0f : 1000.0f / 13.0f;
                dmpOut = KT * F(FX_DUMP) * 0.35f * dump;
                if (dmpOut > tSm) { tSm = dmpOut; tSp = 1000.0f / 30.0f; }  // load pouring out: a lighter, faster rumble
            }
            if (tSm > rum) { rum = tSm; per = tSp; }
            const float oSpr = clampf((spr + tSpr) * g, 0.0f, 1.0f), oDmp = clampf((dmp + tDmp) * g, 0.0f, 1.0f);
            const float oX = clampf(cx * g, -1.0f, 1.0f), oY = clampf(cy * g, -1.0f, 1.0f), oR = clampf(rum * g, 0.0f, 1.0f);
            ffbApply(v, now, oSpr, oDmp, oX, oY, oR, per);
            dbg.spring = oSpr; dbg.damper = oDmp; dbg.x = oX; dbg.y = oY; dbg.rumble = oR; dbg.hz = 1000.0f / per;
            dbg.slope = clampf(F(FX_SLOPE) * kP * g * std::sqrt(sSl[0] * sSl[0] + (r == 1 ? sSl[1] * sSl[1] : 0.0f)), 0.0f, 1.0f);
            dbg.load = clampf(F(FX_LOAD) * kP * g * std::sqrt(sLo[0] * sLo[0] + (r == 1 ? sLo[1] * sLo[1] : 0.0f)), 0.0f, 1.0f);
            dbg.jolt = clampf(F(FX_JOLT) * kP * g * std::sqrt(sJo[0] * sJo[0] + (r == 1 ? sJo[1] * sJo[1] : 0.0f)), 0.0f, 1.0f);
            dbg.tool = r == 1 ? toolC : 0.0f; dbg.grind = clampf(grind * g, 0.0f, 1.0f); dbg.thud = clampf(th * g, 0.0f, 1.0f); dbg.dump = clampf(dmpOut * g, 0.0f, 1.0f);
            dbg.entries = r == 1 ? (float)g_toolSlots : 0.0f;
            dbg.live = live; dbg.test = test; dbg.tp = tp;
        }
        if (live && now - tLog > 10.0 && (dev[0].h || dev[1].h)) {
            tLog = now;
            for (int r = 0; r < 2; r++)
                if (dev[r].h)
                    logf("ffb %s: spring %.2f damper %.2f push %+.2f / %+.2f rumble %.2f @ %.0f Hz | tool %.2f (%.0f entries) | speed %.1f km/h, yaw rate %.0f deg/s, jolts so far %u",
                         r ? "joystick" : "wheel", g_ffbDbg[r].spring, g_ffbDbg[r].damper, g_ffbDbg[r].x, g_ffbDbg[r].y, g_ffbDbg[r].rumble, g_ffbDbg[r].hz, g_ffbDbg[r].tool,
                         g_ffbDbg[r].entries, spd, yawRate, kicks);
        }
    }
    return 0;
}

