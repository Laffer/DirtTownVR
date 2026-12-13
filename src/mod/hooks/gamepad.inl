// hooks/gamepad.inl - gamepad hooks.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
static SDL_Gamepad *SDLCALL H_SDL_OpenGamepad(SDL_JoystickID a) {
    SDL_Gamepad *p = g_real.SDL_OpenGamepad(a);
    logf("game: SDL_OpenGamepad(%u) -> %p (%s)", static_cast<unsigned>(a), reinterpret_cast<void *>(p),
         p && g_real.SDL_GetGamepadName ? g_real.SDL_GetGamepadName(p) : "?");
    return p;
}

static Sint16 SDLCALL H_SDL_GetGamepadAxis(SDL_Gamepad *a, SDL_GamepadAxis b) {
    g_padAxisCalls++;
    if (g_panelOpen) {
        return 0;
    }
    return g_real.SDL_GetGamepadAxis(a, b);
}

static bool SDLCALL H_SDL_GetGamepadButton(SDL_Gamepad *a, SDL_GamepadButton b) {
    g_padBtnCalls++;
    if (g_panelOpen) {
        return false;
    }
    return g_real.SDL_GetGamepadButton(a, b);
}
