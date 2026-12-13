// hooks/input.inl - input hooks: events, mouse, mouse block.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// The block only acts in the vehicle cockpit view; in third person and on foot the mouse stays active.
static bool mouseBlockNow() {
    return !g_flat && !g_flatOnly && g_mouseBlock && g_inVeh && g_cplMode == 2 && !menuCursorNow();
}

static bool SDLCALL H_SDL_PollEvent(SDL_Event *a) {
    if (a) {  // injected mouse movement for the head-coupled camera
        Lock const l;
        if ((std::fabs(g_cplPend[0]) > 0.01f || std::fabs(g_cplPend[1]) > 0.01f || std::fabs(g_msOut[0]) > 0.001f ||
             std::fabs(g_msOut[1]) > 0.001f) &&
            menuCursorNow()) {
            g_cplPend[0] = g_cplPend[1] = 0;
            g_msOut[0] = g_msOut[1] = g_msAcc[0] = g_msAcc[1] = 0;
        }
        if (std::fabs(g_cplPend[0]) > 0.01f || std::fabs(g_cplPend[1]) > 0.01f || std::fabs(g_msOut[0]) > 0.001f ||
            std::fabs(g_msOut[1]) > 0.001f) {
            memset(a, 0, sizeof *a);
            a->type = SDL_EVENT_MOUSE_MOTION;
            a->motion.timestamp = g_real.SDL_GetTicksNS();
            SDL_Window *fw = g_real.SDL_GetKeyboardFocus();
            a->motion.windowID = fw ? g_real.SDL_GetWindowID(fw) : 0;
            {
                float mx = 0;
                float my = 0;
                g_real.SDL_GetMouseState(&mx, &my);
                a->motion.x = mx;
                a->motion.y = my;
            }  // keep the cursor where it is
            a->motion.xrel = g_cplPend[0] + g_msOut[0];
            a->motion.yrel = g_cplPend[1] + g_msOut[1];
            g_cplRealPx[0] += g_msOut[0];  // smoothed real mouse counts count as real movement once they reach the game
            g_cplRealPx[1] += g_msOut[1];
            g_cplPend[0] = g_cplPend[1] = 0;
            g_msOut[0] = g_msOut[1] = 0;
            return true;
        }
    }
    bool r = g_real.SDL_PollEvent(a);
    while (r && a) {
        bool drop = false;
        // NOLINTNEXTLINE(bugprone-branch-clone): several cases drop the event, each for its own reason
        if (g_panelOpen && a->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
            drop = true;  // menu open: presses stay in the menu
        } else if (g_panelOpen &&
                   a->type == SDL_EVENT_MOUSE_MOTION) {  // menu open: the mouse moves the menu cursor, not the game
            if (g_menuDrag) {  // dragging by the title: the menu moves, the cursor stays on it (1 panel pixel = 0.8 /
                               // PANEL_W of the distance)
                const float k = 1.2f * 0.8f / static_cast<float>(PANEL_W);
                g_menuX = clampf(g_menuX + a->motion.xrel * k, -1.2f, 1.2f);
                g_menuY = clampf(g_menuY - a->motion.yrel * k, -0.9f, 0.9f);
            } else {
                g_mcx = clampf(g_mcx + a->motion.xrel * 1.2f, 0.0f, static_cast<float>(PANEL_W) - 1.0f);
                g_mcy = clampf(g_mcy + a->motion.yrel * 1.2f, 0.0f, static_cast<float>(PANEL_H) - 1.0f);
                g_panelDirty = true;
            }
            drop = true;
        } else if (g_panelOpen && a->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            const bool title = g_mcy < 124.0f;  // the "VR OPTIONS" title bar (the tabs start below it)
            if (a->button.button == SDL_BUTTON_LEFT) {
                if (title) {
                    g_menuDrag = true;
                    g_panelDirty = true;
                } else {
                    g_mcClick = 1;
                }
            } else if (a->button.button == SDL_BUTTON_RIGHT && title) {
                g_menuReset = 1;
            }
            drop = true;
        } else if (g_panelOpen && (a->type == SDL_EVENT_MOUSE_BUTTON_UP)) {
            if (a->button.button == SDL_BUTTON_LEFT && g_menuDrag) {
                g_menuDrag = false;
                g_panelDirty = true;
                g_menuReset = 2;
            }  // 2 = save the new place
            drop = true;
        } else if (g_panelOpen && a->type == SDL_EVENT_MOUSE_WHEEL) {
            g_mcWheel += a->wheel.y > 0 ? 1 : (a->wheel.y < 0 ? -1 : 0);
            drop = true;
        } else if ((a->type == SDL_EVENT_MOUSE_MOTION || a->type == SDL_EVENT_MOUSE_WHEEL) && mouseBlockNow()) {
            drop = true;
        } else if ((a->type == SDL_EVENT_KEY_DOWN || a->type == SDL_EVENT_KEY_UP) && (a->key.raw != 0u) &&
                   (((g_keyMouseBlk != 0) &&
                     static_cast<int>(MapVirtualKeyW(a->key.raw, MAPVK_VSC_TO_VK)) == g_keyMouseBlk) ||
                    ((g_keyShot != 0) && g_xrOk &&
                     static_cast<int>(MapVirtualKeyW(a->key.raw, MAPVK_VSC_TO_VK)) == g_keyShot) ||
                    ((g_keyFlat != 0) && g_xrOk &&
                     static_cast<int>(MapVirtualKeyW(a->key.raw, MAPVK_VSC_TO_VK)) == g_keyFlat) ||
                    [&] {
                        const int vk = static_cast<int>(MapVirtualKeyW(a->key.raw, MAPVK_VSC_TO_VK));
                        for (int m = 0; m < 5; m++) {
                            if (g_keyMus[m] && vk == g_keyMus[m]) {
                                return true;
                            }
                        }
                        return false;
                    }())) {
            drop = true;  // the toggle / screenshot keys are not passed on to the game
        }
        if (!drop) {
            break;
        }
        r = g_real.SDL_PollEvent(a);
    }
    if (r && a && g_panelOpen && a->type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
        a->gaxis.value = 0;
    }
    g_inPoll++;
    bool swallow = false;
    if (r && a && a->type == SDL_EVENT_MOUSE_MOTION) {
        g_inMotion++;
        Lock const l;
        if (g_fpAct && g_fpOver != 0.0f &&
            g_kP != 0.0f) {  // looking back from the extra pitch: use it up before the game camera moves
            const float k = curK(1);
            const float dp = k * a->motion.yrel;
            if (g_fpOver * dp < 0.0f) {
                const float sgn = g_fpOver > 0.0f ? 1.0f : -1.0f;
                const float cut = std::fmin(std::fabs(g_fpOver), std::fabs(dp));
                g_fpOver -= sgn * cut;
                a->motion.yrel = (dp + sgn * cut) / k;
            }
        }
        if (g_msSmoothMs > 0 && g_xrOk && !g_panelOpen &&
            !menuCursorNow()) {  // not in the game's own menus (visible cursor): the cursor needs the raw events
                                 // keep the counts, hand them to the game spread over the next frames
            g_msAcc[0] += a->motion.xrel;
            g_msAcc[1] += a->motion.yrel;
            swallow = true;
        } else {
            g_cplRealPx[0] += a->motion.xrel;
            g_cplRealPx[1] += a->motion.yrel;
        }
    }
    if (swallow) {
        g_inMotion--;
        g_inPoll--;
        return H_SDL_PollEvent(a);
    }
    return r;
}

static SDL_MouseButtonFlags SDLCALL H_SDL_GetRelativeMouseState(float *a, float *b) {
    const SDL_MouseButtonFlags r = g_real.SDL_GetRelativeMouseState(a, b);
    g_inRelCalls++;
    if (mouseBlockNow()) {
        if (a) {
            *a = 0.0f;
        }
        if (b) {
            *b = 0.0f;
        }
        return r;
    }
    if ((a && *a != 0.0f) || (b && *b != 0.0f)) {
        g_inRelNonzero++;
    }
    return r;
}

static SDL_MouseButtonFlags SDLCALL H_SDL_GetMouseState(float *a, float *b) {
    g_inMouseState++;
    return g_real.SDL_GetMouseState(a, b);
}

static bool SDLCALL H_SDL_CancelGPUCommandBuffer(SDL_GPUCommandBuffer *a) {
    finishSubmit(a);
    return g_real.SDL_CancelGPUCommandBuffer(a);
}
