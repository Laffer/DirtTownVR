// hooks/ffb_diagnostics.inl - logging the game's own joystick and haptic calls.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// Diagnostics for force feedback: log what the game itself does with joysticks, rumble and haptic (force feedback)
// effects. The first 25 calls of each kind are logged, then every 500th.
// ---------------------------------------------------------------------------
static unsigned g_dgN[16];

static bool dgShould(int k) {
    const unsigned n = ++g_dgN[k];
    return n <= 25 || n % 500 == 0;
}

static SDL_Joystick *SDLCALL H_SDL_OpenJoystick(SDL_JoystickID a) {
    SDL_Joystick *p = g_real.SDL_OpenJoystick(a);
    if (dgShould(0)) {
        Lock l;
        logf("game: SDL_OpenJoystick(%u) -> %p (%s)", (unsigned)a, (void *)p,
             p && g_real.SDL_GetJoystickName ? g_real.SDL_GetJoystickName(p) : "?");
    }
    return p;
}

static Sint16 SDLCALL H_SDL_GetJoystickAxis(SDL_Joystick *a, int b) {
    g_diagGameAxisCalls++;
    return g_real.SDL_GetJoystickAxis(a, b);
}

static bool SDLCALL H_SDL_RumbleJoystick(SDL_Joystick *a, Uint16 lo, Uint16 hi, Uint32 ms) {
    if (dgShould(1)) {
        Lock l;
        logf("game: SDL_RumbleJoystick(low %u, high %u, %u ms)", (unsigned)lo, (unsigned)hi, (unsigned)ms);
    }
    return g_real.SDL_RumbleJoystick(a, lo, hi, ms);
}

static bool SDLCALL H_SDL_RumbleGamepad(SDL_Gamepad *a, Uint16 lo, Uint16 hi, Uint32 ms) {
    if (dgShould(2)) {
        Lock l;
        logf("game: SDL_RumbleGamepad(low %u, high %u, %u ms)", (unsigned)lo, (unsigned)hi, (unsigned)ms);
    }
    return g_real.SDL_RumbleGamepad(a, lo, hi, ms);
}

static SDL_Haptic *SDLCALL H_SDL_OpenHaptic(SDL_HapticID a) {
    SDL_Haptic *p = g_real.SDL_OpenHaptic(a);
    if (dgShould(3)) {
        Lock l;
        logf("game: SDL_OpenHaptic(%u) -> %p", (unsigned)a, (void *)p);
    }
    return p;
}

static SDL_Haptic *SDLCALL H_SDL_OpenHapticFromJoystick(SDL_Joystick *a) {
    SDL_Haptic *p = g_real.SDL_OpenHapticFromJoystick(a);
    if (dgShould(4)) {
        Lock l;
        logf("game: SDL_OpenHapticFromJoystick -> %p", (void *)p);
    }
    return p;
}

static SDL_HapticEffectID SDLCALL H_SDL_CreateHapticEffect(SDL_Haptic *a, const SDL_HapticEffect *e) {
    const SDL_HapticEffectID id = g_real.SDL_CreateHapticEffect(a, e);
    if (dgShould(5)) {
        Lock l;
        logf("game: SDL_CreateHapticEffect type 0x%x -> id %d", e ? (unsigned)e->type : 0u, (int)id);
        if (e && e->type == SDL_HAPTIC_CONSTANT) {
            logf("  constant: level %d length %u ms", (int)e->constant.level, (unsigned)e->constant.length);
        } else if (e && e->type >= SDL_HAPTIC_SINE && e->type <= SDL_HAPTIC_SAWTOOTHDOWN) {
            logf("  periodic: magnitude %d period %u ms length %u ms", (int)e->periodic.magnitude,
                 (unsigned)e->periodic.period, (unsigned)e->periodic.length);
        }
    }
    return id;
}

static bool SDLCALL H_SDL_UpdateHapticEffect(SDL_Haptic *a, SDL_HapticEffectID id, const SDL_HapticEffect *e) {
    if (dgShould(6)) {
        Lock l;
        logf("game: SDL_UpdateHapticEffect id %d type 0x%x", (int)id, e ? (unsigned)e->type : 0u);
    }
    return g_real.SDL_UpdateHapticEffect(a, id, e);
}

static bool SDLCALL H_SDL_RunHapticEffect(SDL_Haptic *a, SDL_HapticEffectID id, Uint32 it) {
    if (dgShould(7)) {
        Lock l;
        logf("game: SDL_RunHapticEffect id %d iterations %u", (int)id, (unsigned)it);
    }
    return g_real.SDL_RunHapticEffect(a, id, it);
}

static bool SDLCALL H_SDL_PlayHapticRumble(SDL_Haptic *a, float str, Uint32 ms) {
    if (dgShould(8)) {
        Lock l;
        logf("game: SDL_PlayHapticRumble(strength %.2f, %u ms)", str, (unsigned)ms);
    }
    return g_real.SDL_PlayHapticRumble(a, str, ms);
}

static bool SDLCALL H_SDL_SetHapticGain(SDL_Haptic *a, int g) {
    if (dgShould(9)) {
        Lock l;
        logf("game: SDL_SetHapticGain(%d)", g);
    }
    return g_real.SDL_SetHapticGain(a, g);
}
