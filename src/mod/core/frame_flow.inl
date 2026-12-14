// core/frame_flow.inl - flat mode and the work after each submitted frame.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
static void flatApply(bool on) {
    g_flat = on;
    g_stereo = !on;
    g_fpSkip = false;
    if (on) {
        g_xrFrameValid = false;
        if (g_panelOpen) {
            g_panelOpen = false;
            g_panelDirty = true;
            saveSettings();
        }
        g_dual = false;
    }
    vrxr::setLoadingEnabled(on || g_loadScr);
    applyRenderScale();  // flat: 100 %; back in VR: the render scale setting
    if (on) {
        setPresentMode(static_cast<SDL_GPUPresentMode>(g_gamePresent), "flat mode, as the game asked");
    } else if (g_forceImmediate) {
        setPresentMode(SDL_GPU_PRESENTMODE_IMMEDIATE, "VR mode");
    }
    logf(
        "flat mode: %s",
        on ? "ON (playing on the monitor; the VR / flat key or button, the VR menu key or the gamepad menu gesture returns to VR)"
           : "OFF (back in VR)");
}

// v0.10.3 flat edition, once per frame: the parts of the VR frame step that read the game (cab tracking, SimHub,
// controllers and force feedback), the live settings reload, and a status file the launcher shows.
static void flatOnlyFrame() {
    clockFrame();
    {
        Lock const l;
        labFrame();
        simUpdate();
    }
    memset(g_lockDbg, 0, sizeof g_lockDbg);
    controllersStep();
    static ULONGLONG next = 0;
    const ULONGLONG now = GetTickCount64();
    if (now < next) {
        return;
    }
    next = now + 500;
    static FILETIME seen = {0, 0};
    WIN32_FILE_ATTRIBUTE_DATA ad;
    if (GetFileAttributesExA(iniPath().c_str(), GetFileExInfoStandard, &ad) != 0) {
        if ((seen.dwLowDateTime | seen.dwHighDateTime) != 0u) {
            if (CompareFileTime(&ad.ftLastWriteTime, &seen) != 0) {
                const bool s0 = g_simOn;
                const bool f0 = g_ffbOn;
                loadSimFfb();
                logf(
                    "settings: SimHub / force feedback settings reloaded (SimHub %s, force feedback %s, wheel %d %%, joystick %d %%)%s",
                    g_simOn ? "on" : "off", g_ffbOn ? "on" : "off", g_ffbGain, g_ffbStickPct,
                    (s0 != g_simOn || f0 != g_ffbOn) ? " - switched" : "");
            }
        }
        seen = ad.ftLastWriteTime;
    }
    const std::string req = std::string(g_dir) + "vrprobe_ffbtest.req";
    if (GetFileAttributesA(req.c_str()) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileA(req.c_str());
        g_ffbTestMs = g_ffbOn ? GetTickCount64() : 0;
        logf("ffb: test %s (launcher)", g_ffbOn ? "started" : "not started: force feedback is off");
    }
    if (FILE *f = fopen((std::string(g_dir) + "vrprobe_status.txt").c_str(), "w")) {
        const int v = vehEffective();
        fprintf(f, "simhub=%d\nin_vehicle=%d\nvehicle=%s\nffb=%s\ntest=%d\n", g_simStatus, g_inVeh ? 1 : 0,
                v >= 0 ? kVehName[v] : "-", g_ffbStatus, (g_ffbTestMs != 0u) ? 1 : 0);
        fclose(f);
    }
}

static void onFrameSubmitted() {
    const double tEntry = qpcNow();
    const int rendered = g_eye;
    const bool xr =
        g_xrOk && !g_flat;  // flat mode: the game does not talk to the headset at all (the loading-screen thread does)
    if (g_xrOk) {
        perfTick();
        if (!g_presetDone && !g_flat) {
            forceImmediatePresent();
        }
    }
    if (xr) {
        xrFrameEnd(rendered);
    }
    if (xr) {
        vrxr::gpuMark(1, g_tfN);
        vrxr::endFrameTimes(g_efLast);
    }
    g_tfDraws = g_patchedDrawsThisFrame;
    g_tfOps = g_statOps;
    {
        Lock const l;
        endFrame();
    }
    if (xr) {
        const double P = vrxr::displayPeriodMs();
        tfEnd(tEntry, qpcNow(), P);
        tfPoll(P);
    }
    if (g_flatOnly) {
        flatOnlyFrame();
    }
    if (g_xrOk && g_flatReq != g_flat) {
        flatApply(g_flatReq);
    }
    if (g_xrOk && !g_flat) {
        xrFrameStart();
        tfBegin();
    } else if (g_xrOk) {  // flat: gamepad / joystick bindings, force feedback and (v0.10.3) the SimHub output still run
        {
            Lock const l;
            labFrame();
            simUpdate();
        }
        memset(g_lockDbg, 0, sizeof g_lockDbg);
        controllersStep();
    }
    vrsUpdate();
    if (g_dumpReq) {
        g_dumpReq = false;
        doDump();
    }
    if (g_shotReq) {
        g_shotReq = false;
        doScreenshot();
    }
    const bool wasDual = g_dual;
    g_dual = g_dualSetting && g_xrOk && g_xrFrameValid && (g_eyeTex[0] != nullptr) && (g_eyeTex[1] != nullptr);
    if (g_dual) {
        g_eye = 0;  // left eye is the live render; the right eye is replayed from the recording
    }
    if (g_dual != wasDual) {
        logf("dual eye rendering %s", g_dual ? "ON (both eyes every frame)" : "off (alternate frames)");
    }
}
