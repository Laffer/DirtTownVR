// telemetry/ffb_devices.inl - force feedback devices and SDL haptic effects.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// Direct force feedback: SDL haptic effects on a wheel and / or an FFB joystick, from the vehicle motion (same source
// as SimHub). The game itself never sends force feedback. Runs on its own thread at 100 Hz so slow USB effect updates
// never stall a frame. Effects per device: spring (centring, heavier with speed), damper, constant force (slope pull,
// sideways load, jolts), sine (rumble).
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
    SDL_HapticEffect spr{}, dmp{}, con{}, sin{};
    float lSpr = -1, lDmp = -1, lCx = 9, lCy = 9, lSm = -1, lSp = -1;
    double tCon = 0, tSin = 0, tCnd = 0;
};

static std::string lowerStr(const std::string &s) {
    std::string o = s;
    for (char &c : o) {
        c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    }
    return o;
}

static bool ffbStickName(const std::string &n) {
    const std::string l = lowerStr(n);
    static const char *k[] = {"ab9",   "ab6",     "stick", "joystick", "flight",
                              "hotas", "vpforce", "rhino", "brunner",  "fssb"};
    for (const char *w : k) {
        if (l.find(w) != std::string::npos) {
            return true;
        }
    }
    return false;
}

static bool ffbVirtual(const std::string &n) {
    return lowerStr(n).find("vjoy") != std::string::npos;
}

static void ffbDir(SDL_HapticDirection &d, const FfbDev &v, float x, float y) {
    memset(&d, 0, sizeof d);
    if (v.steer) {
        d.type = SDL_HAPTIC_STEERING_AXIS;
        return;
    }
    d.type = SDL_HAPTIC_CARTESIAN;
    if (v.role == 2 && v.axes >= 2) {
        const float l = std::sqrt(x * x + y * y);
        if (l < 1e-4f) {
            d.dir[0] = 10000;
            return;
        }
        d.dir[0] = static_cast<Sint32>(10000.0f * x / l);
        d.dir[1] = static_cast<Sint32>(10000.0f * y / l);
    } else {
        d.dir[0] = 10000;
    }
}

static void ffbCond(SDL_HapticEffect &e, const FfbDev &v, Uint16 type, float k) {
    memset(&e, 0, sizeof e);
    e.condition.type = type;
    ffbDir(e.condition.direction, v, 1.0f, 0.0f);
    e.condition.length = SDL_HAPTIC_INFINITY;
    const Sint16 c = static_cast<Sint16>(clampf(k, 0.0f, 1.0f) * 32767.0f);
    for (int a = 0; a < 3; a++) {
        if (a > 0 && !(v.role == 2 && v.axes >= 2 && a == 1)) {
            continue;
        }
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
        e.constant.level = static_cast<Sint16>(clampf(std::sqrt(x * x + y * y), 0.0f, 1.0f) * 32767.0f);
    } else {
        ffbDir(e.constant.direction, v, 1.0f, 0.0f);
        e.constant.level = static_cast<Sint16>(clampf(x, -1.0f, 1.0f) * 32767.0f);
    }
}

static void ffbSine(SDL_HapticEffect &e, const FfbDev &v, float mag, float periodMs) {
    memset(&e, 0, sizeof e);
    e.periodic.type = SDL_HAPTIC_SINE;
    ffbDir(e.periodic.direction, v, 1.0f, 0.0f);
    e.periodic.length = SDL_HAPTIC_INFINITY;
    e.periodic.period = static_cast<Uint16>(clampf(periodMs, 10.0f, 1000.0f));
    e.periodic.magnitude = static_cast<Sint16>(clampf(mag, 0.0f, 1.0f) * 32767.0f);
}

static void ffbClose(FfbDev &v) {
    if (!v.h) {
        return;
    }
    g_real.SDL_StopHapticEffects(v.h);
    for (SDL_HapticEffectID const e : {v.eSpr, v.eDmp, v.eCon, v.eSin}) {
        if (e >= 0) {
            g_real.SDL_DestroyHapticEffect(v.h, e);
        }
    }
    g_real.SDL_CloseHaptic(v.h);
    logf("ffb: released %s", v.name.c_str());
    v = FfbDev();
}

static SDL_HapticEffectID ffbMake(FfbDev const &v, SDL_HapticEffect const &e, const char *what) {
    const SDL_HapticEffectID id = g_real.SDL_CreateHapticEffect(v.h, &e);
    if (id < 0) {
        logf("ffb: %s: %s effect not created: %s", v.name.c_str(), what, g_real.SDL_GetError());
        return -1;
    }
    if (!g_real.SDL_RunHapticEffect(v.h, id, 1)) {
        logf("ffb: %s: %s effect did not start: %s", v.name.c_str(), what, g_real.SDL_GetError());
    }
    return id;
}

static bool ffbOpen(FfbDev &v, SDL_HapticID id, const std::string &name, int role) {
    v = FfbDev();
    v.h = g_real.SDL_OpenHaptic(id);
    if (!v.h) {
        logf("ffb: could not open %s: %s", name.c_str(), g_real.SDL_GetError());
        return false;
    }
    v.id = id;
    v.name = name;
    v.role = role;
    v.feat = g_real.SDL_GetHapticFeatures(v.h);
    v.axes = g_real.SDL_GetNumHapticAxes(v.h);
    v.steer = (role == 1);
    if ((v.feat & SDL_HAPTIC_GAIN) != 0u) {
        g_real.SDL_SetHapticGain(v.h, 100);
    }
    if ((v.feat & SDL_HAPTIC_AUTOCENTER) != 0u) {
        g_real.SDL_SetHapticAutocenter(v.h, 0);
    }
    if ((v.feat & SDL_HAPTIC_CONSTANT) != 0u) {
        ffbConst(v.con, v, 0.0f, 0.0f);
        v.eCon = ffbMake(v, v.con, "constant");
        if (v.eCon < 0 && v.steer) {  // driver refuses the single steering axis: address the first axis instead
            v.steer = false;
            ffbConst(v.con, v, 0.0f, 0.0f);
            v.eCon = ffbMake(v, v.con, "constant (axis 1)");
        }
    }
    if ((v.feat & SDL_HAPTIC_SPRING) != 0u) {
        ffbCond(v.spr, v, SDL_HAPTIC_SPRING, 0.0f);
        v.eSpr = ffbMake(v, v.spr, "spring");
    }
    if ((v.feat & SDL_HAPTIC_DAMPER) != 0u) {
        ffbCond(v.dmp, v, SDL_HAPTIC_DAMPER, 0.0f);
        v.eDmp = ffbMake(v, v.dmp, "damper");
    }
    if ((v.feat & SDL_HAPTIC_SINE) != 0u) {
        ffbSine(v.sin, v, 0.0f, 50.0f);
        v.eSin = ffbMake(v, v.sin, "sine");
    }
    logf("ffb: %s opened as the %s: %d axes, features 0x%x, %s, effects: spring %s, damper %s, constant %s, sine %s",
         name.c_str(), role == 1 ? "wheel" : "joystick", v.axes, static_cast<unsigned>(v.feat),
         v.steer ? "steering axis" : "cartesian axes", v.eSpr >= 0 ? "ok" : "-", v.eDmp >= 0 ? "ok" : "-",
         v.eCon >= 0 ? "ok" : "-", v.eSin >= 0 ? "ok" : "-");
    return true;
}

// Sends an effect only when its value moved enough, and not more often than the given interval (USB writes are slow on
// some bases).
static void ffbApply(FfbDev &v, double now, float spr, float dmp, float cx, float cy, float sm, float sp) {
    if (!v.h) {
        return;
    }
    if (now - v.tCnd > 0.1 && (std::fabs(spr - v.lSpr) > 0.01f || std::fabs(dmp - v.lDmp) > 0.01f)) {
        v.tCnd = now;
        if (v.eSpr >= 0 && std::fabs(spr - v.lSpr) > 0.01f) {
            ffbCond(v.spr, v, SDL_HAPTIC_SPRING, spr);
            g_real.SDL_UpdateHapticEffect(v.h, v.eSpr, &v.spr);
            v.lSpr = spr;
        }
        if (v.eDmp >= 0 && std::fabs(dmp - v.lDmp) > 0.01f) {
            ffbCond(v.dmp, v, SDL_HAPTIC_DAMPER, dmp);
            g_real.SDL_UpdateHapticEffect(v.h, v.eDmp, &v.dmp);
            v.lDmp = dmp;
        }
    }
    if (v.eCon >= 0 && now - v.tCon > 0.015 && (std::fabs(cx - v.lCx) > 0.008f || std::fabs(cy - v.lCy) > 0.008f)) {
        v.tCon = now;
        ffbConst(v.con, v, cx, cy);
        g_real.SDL_UpdateHapticEffect(v.h, v.eCon, &v.con);
        v.lCx = cx;
        v.lCy = cy;
    }
    if (v.eSin >= 0 && now - v.tSin > 0.05 && (std::fabs(sm - v.lSm) > 0.01f || std::fabs(sp - v.lSp) > 2.0f)) {
        v.tSin = now;
        ffbSine(v.sin, v, sm, sp);
        g_real.SDL_UpdateHapticEffect(v.h, v.eSin, &v.sin);
        v.lSm = sm;
        v.lSp = sp;
    }
}
