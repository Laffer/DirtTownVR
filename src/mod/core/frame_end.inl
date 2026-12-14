// core/frame_end.inl - vehicle detection and the end of a game frame.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// Frame boundary
// ---------------------------------------------------------------------------
// Vehicle from the HUD panel in the bottom-left corner (sizes at 3840 x 2160, scaled to the render size): dozer
// 627x167, loaders 400x167, hauler 385x133, excavator 374x165 (full game), no panel = truck. The result must hold for
// about a second.
static void vehDetect() {
    const ULONGLONG now = GetTickCount64();
    static bool hudLogged = false;
    if (!g_inVeh) {
        g_vehDet = -1;
        g_vehCand = -2;
        g_vehCandT = 0;
        g_vehEnterT = 0;
        g_excavSeen = false;
        g_excavN = 0;
        hudLogged = false;
        return;
    }
    if (g_vehEnterT == 0u) {
        g_vehEnterT = now;
    }
    if (!hudLogged &&
        now - g_vehEnterT > 2500) {  // full game: learn its HUD panel sizes (the demo's sizes do not show up there)
        hudLogged = true;
        char b[1024];
        int o = 0;
        int k = 0;
        for (int i = 0; i < g_hudN && o < 960 && k < 24; i++) {
            const SDL_Rect &r = g_hud[i].r;
            if (r.w <= 0 || r.h <= 0) {
                continue;
            }
            bool dup = false;
            for (int j = 0; j < i && !dup; j++) {
                dup = g_hud[j].r.x == r.x && g_hud[j].r.y == r.y && g_hud[j].r.w == r.w && g_hud[j].r.h == r.h;
            }
            if (dup) {
                continue;
            }
            o += snprintf(b + o, sizeof b - o, " %dx%d@%d,%d", r.w, r.h, r.x, r.y);
            k++;
        }
        b[o] = 0;
        logf("vehicle: HUD rects this frame (%d draws, render %dx%d):%s", g_hudN, static_cast<int>(g_swapW),
             static_cast<int>(g_swapH), (o != 0) ? b : " none");
    }
    // The swing check (cab turning on its tracks) only decides when no panel is recognised: it also fired on the dozer.
    if (g_excavSeen && g_vehCand == -1 && now - g_vehEnterT > 1500) {
        if (g_vehDet != 4) {
            g_vehDet = 4;
            logf("vehicle detected: %s (cab swings on its tracks)", kVehName[4]);
            g_panelDirty = true;
        }
        return;
    }
    if (g_hudN <= 0 || g_swapH == 0) {
        return;
    }
    // Bottom-left HUD panel size at 3840 x 2160 -> vehicle. Demo: dozer 627x167, loaders 400x167, hauler 385x133. Full
    // game (v0.9.61 drive-through): excavator 374x165, large loader 371x165, hauler 277x141, dozer 456x117, truck
    // 281x75. The loader and excavator differ by 3 px, so the closest size wins, not the first within the tolerance.
    static const int sz[][3] = {{627, 167, 3}, {400, 167, 1}, {385, 133, 2}, {374, 165, 4},
                                {371, 165, 1}, {277, 141, 2}, {456, 117, 3}, {281, 75, 0}};
    const int nSz = static_cast<int>(sizeof sz / sizeof sz[0]);
    const double sc = static_cast<double>(g_swapH) / 2160.0;
    const int tol = static_cast<int>(std::fmax(2.0, 6.0 * sc + 0.5));
    int cand = -1;
    int cw = 0;
    int ch = 0;
    int bestE = 1 << 30;
    for (int i = 0; i < g_hudN; i++) {
        const SDL_Rect &r = g_hud[i].r;
        if (r.x > static_cast<int>(60.0 * sc) || r.y < static_cast<int>(g_swapH / 2)) {
            continue;  // bottom-left corner only
        }
        for (int k = 0; k < nSz; k++) {
            const int ew = std::abs(r.w - static_cast<int>(std::lround(sz[k][0] * sc)));
            const int eh = std::abs(r.h - static_cast<int>(std::lround(sz[k][1] * sc)));
            if (ew <= tol && eh <= tol && ew + eh < bestE) {
                bestE = ew + eh;
                cand = sz[k][2];
                cw = r.w;
                ch = r.h;
            }
        }
    }
    {  // an unknown bottom-left panel: log it once per vehicle entry, to learn the remaining machines
        static ULONGLONG loggedEnter = 0;
        if (cand < 0 && loggedEnter != g_vehEnterT && now - g_vehEnterT > 2500) {
            for (int i = 0; i < g_hudN; i++) {
                const SDL_Rect &r = g_hud[i].r;
                if (r.x > static_cast<int>(60.0 * sc) || r.y < static_cast<int>(g_swapH / 2)) {
                    continue;
                }
                loggedEnter = g_vehEnterT;
                logf("vehicle: unknown HUD panel %dx%d at %d,%d (render %dx%d): reported as %s", r.w, r.h, r.x, r.y,
                     static_cast<int>(g_swapW), static_cast<int>(g_swapH), kVehName[0]);
                break;
            }
        }
    }
    if (cand != g_vehCand) {
        g_vehCand = cand;
        g_vehCandT = now;
        if (cand >= 0) {
            g_panelW = cw;
            g_panelH = ch;
        }
        return;
    }
    if (now - g_vehCandT < 1000) {
        return;
    }
    if (cand < 0 && (g_vehDet >= 0 || now - g_vehEnterT < 1500)) {
        return;  // no panel only counts as the truck while still undecided
    }
    if ((cand < 0 ? 0 : cand) != g_vehDet) {
        g_vehDet = cand < 0 ? 0 : cand;
        if (cand < 0) {
            logf("vehicle detected: %s (no HUD panel)", kVehName[0]);
        } else {
            logf("vehicle detected: %s (HUD panel %dx%d)", kVehName[g_vehDet], g_panelW, g_panelH);
        }
        g_panelDirty = true;
    }
}

static void toolSummary();

static void endFrame() {
    vehDetect();
    toolSummary();
    waterFrameEnd();
    g_uiPassPtr = nullptr;
    g_frame++;
    if ((g_frame % 1800) == 60 && g_obsF5 > 0.2f && g_obsF0 > 0.2f) {
        logf(
            "game camera FOV: vertical %.1f deg, horizontal %.1f deg (projection scale %.3f / %.3f), camera mode %d, distance param %.2f",
            2.0 * std::atan(1.0 / g_obsF5) * 57.29578, 2.0 * std::atan(1.0 / g_obsF0) * 57.29578, g_obsF5, g_obsF0,
            g_cplMode, g_camF27);
    }
    if ((g_frame % 600) == 0 && ((g_padAxisCalls != 0u) || (g_padBtnCalls != 0u))) {
        logf("gamepad: the game read %llu axes and %llu buttons in the last 600 frames", g_padAxisCalls, g_padBtnCalls);
        g_padAxisCalls = g_padBtnCalls = 0;
    }
    const bool summarize = (g_frame <= 60) || (g_frame % 300 == 0) || g_tracing;
    if (summarize) {
        logf("=== frame %llu: %zu passes (swapchain %ux%u) ===", static_cast<unsigned long long>(g_frame),
             g_passes.size(), g_swapW, g_swapH);
        for (const PassRec &p : g_passes) {
            logf(
                "  pass %d: color0=%ux%u fmt=%d%s ncolor=%u load=%d depth=%s(fmt %d) pipelines=%u draws=%u matrices=%u",
                p.index, p.w, p.h, p.fmt, p.swapTarget ? " [SWAPCHAIN]" : "", p.ncolor, p.loadOp,
                p.hasDepth ? "yes" : "no", p.depthFmt, p.pipelineBinds, p.draws, p.matrices);
        }
        for (auto const &kv : g_uniformSigs) {
            logf("  uniform: %s x%u", kv.first.c_str(), kv.second);
        }
    }
    if (summarize && g_stereo) {
        logf("  stereo: eye=%d camera_blocks=%u draw_blocks=%u total_camera=%llu ipd=%.1fmm xr=%s", g_eye,
             g_patchedThisFrame, g_patchedDrawsThisFrame, g_patchedTotal, g_ipd * 1000.0f,
             (g_xrOk && g_xrFrameValid) ? "ON" : (g_xrOk ? "waiting" : "off"));
    }
    if (summarize && g_stereo) {
        logf("  stereo 240-byte blocks in scene passes: vertex ok=%u not-MVP=%u | fragment ok=%u not-MVP=%u",
             g_ok240[0], g_fail240[0], g_ok240[1], g_fail240[1]);
    }
    g_ok240[0] = g_ok240[1] = g_fail240[0] = g_fail240[1] = 0;
    if (summarize && g_xrOk) {
        logf("  xr ui: ui_passes=%u", g_uiPassesThisFrame);
    }
    if (summarize && g_fpAct) {
        logf("  first person: valid=%d camera f[27]=%.3f pivot=(%.2f %.2f %.2f) hidden draws so far=%u",
             static_cast<int>(g_fpValid), g_fpDist, g_fpPiv[0], g_fpPiv[1], g_fpPiv[2], g_fpHidden);
    }
    if (summarize && g_dual) {
        logf("  dual eye: replayed passes=%u ops=%u right-eye image=%s", g_statPasses, g_statOps,
             g_replayOk ? "ok" : "NONE");
    }
    g_statPasses = 0;
    g_statOps = 0;
    g_replay.clear();
    g_recByPass.clear();
    g_recPassPtr = nullptr;
    g_recIdx = -1;
    g_replayOk = false;
    g_uiPassesThisFrame = 0;
    if (g_tracing) {
        g_failDumps = 0;
    }
    g_patchedThisFrame = 0;
    g_patchedDrawsThisFrame = 0;
    g_haveM = false;  // M / D belong to one eye of one frame
    g_passes.clear();
    g_passByPtr.clear();
    g_uniformSigs.clear();

    if (g_tracing) {
        if (g_trace) {
            fclose(g_trace);
            g_trace = nullptr;
        }
        g_tracing = false;
        logf("trace written (%zu bytes)", g_traceBytes);
    }
    if (g_traceNext) {
        g_traceNext = false;
        char path[MAX_PATH + 64];
        snprintf(path, sizeof path, "%svrprobe_frame_%d.txt", g_dir, ++g_traceCount);
        g_trace = fopen(path, "w");
        g_traceBytes = 0;
        g_dumpCount.clear();
        g_tracing = g_trace != nullptr;
        logf("tracing next frame to %s", path);
    }

    const bool down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (down && !g_f9Down) {
        g_traceNext = true;
    }
    g_f9Down = down;

    if (g_flatOnly) {
    } else if (g_xrOk) {  // v0.9.97: VR <-> flat on the monitor (v0.9.98: rebindable key, default F10)
        if ((g_keyFlat != 0) && !g_rebind && keyEdge(g_keyFlat, g_keyFlatState)) {
            g_flatReq = !g_flat;
            logf("flat mode: %s requested (key %s)", g_flatReq ? "on" : "off", vkToText(g_keyFlat).c_str());
        }
    } else if (keyEdge(VK_F10, g_keyF10)) {
        g_stereo = !g_stereo;
        logf("stereo %s", g_stereo ? "ON" : "OFF");
    }  // no headset: side-by-side preview on/off
    if (!g_flatOnly && keyEdge(VK_F11, g_keyF11)) {
        g_swapEyes = !g_swapEyes;
        logf("eyes swapped=%d", static_cast<int>(g_swapEyes));
    }
    // Hold PgUp/PgDn: eye separation grows/shrinks about 2x per second (from 64 mm up to several metres).
    // F8: jump between 64 mm / 1 m / 3 m (1 m and 3 m make the left/right difference unmistakable). F12: 64 mm.
    {
        const bool up = (GetAsyncKeyState(VK_PRIOR) & 0x8000) != 0;
        const bool dn = (GetAsyncKeyState(VK_NEXT) & 0x8000) != 0;
        if (g_xrOk) {  // headset mode: PgUp/PgDn scale the head movement/IPD relative to the game world
            if (up) {
                g_xrScale *= 1.01f;
            }
            if (dn) {
                g_xrScale /= 1.01f;
            }
            if ((up || dn) && (g_frame % 20 == 0)) {
                logf("xr world scale=%.3f", g_xrScale);
            }
            if ((g_keyRecenter != 0) && !g_rebind && keyEdge(g_keyRecenter, g_keyF7)) {
                g_recenter = true;
                g_arDone = true;
                g_panelDirty = true;
            }
            if ((g_keyShot != 0) && !g_rebind && keyEdge(g_keyShot, g_keyShotState)) {
                g_shotReq = true;
            }
            if (keyEdge(VK_F5, g_keyF5)) {
                g_uiWidth /= 1.15f;
                logf("xr ui width=%.2fm", g_uiWidth);
            }
            if (keyEdge(VK_F6, g_keyF6)) {
                g_uiWidth *= 1.15f;
                logf("xr ui width=%.2fm", g_uiWidth);
            }
            panelKeys();
        } else {
            if (up) {
                g_ipd = (g_ipd < 0.001f ? 0.001f : g_ipd) * 1.03f;
            }
            if (dn) {
                g_ipd = g_ipd / 1.03f;
            }
            if (g_ipd > 20.0f) {
                g_ipd = 20.0f;
            }
            if ((up || dn) && (g_frame % 20 == 0)) {
                logf("ipd=%.1fmm", g_ipd * 1000.0f);
            }
        }
    }
    g_eye = observeOnly()
                ? 0
                : static_cast<int>((g_frame & 1) ^ (g_swapEyes ? 1 : 0));  // eye for the frame that starts now
    g_collect = g_tracing || (g_frame + 1) <= 60 || (g_diag && (g_frame + 1) % 300 == 0);
}
