// render/camera_patch.inl - eye textures and the camera block patch.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
static void xrLogSink(const char *msg) { logf("%s", msg); }

static void ensureEyeTextures() {
    if (!g_device || !g_window || g_swapW == 0 || g_swapH == 0) return;
    const SDL_GPUTextureFormat fmt = g_real.SDL_GetGPUSwapchainTextureFormat(g_device, g_window);
    if (g_eyeTex[0] && g_eyeW == g_swapW && g_eyeH == g_swapH && g_eyeFmt == fmt) return;
    for (int i = 0; i < 2; i++) {
        if (g_eyeTex[i]) g_real.SDL_ReleaseGPUTexture(g_device, g_eyeTex[i]);
        SDL_GPUTextureCreateInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.type = SDL_GPU_TEXTURETYPE_2D;
        ci.format = fmt;
        ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = g_swapW;
        ci.height = g_swapH;
        ci.layer_count_or_depth = 1;
        ci.num_levels = 1;
        ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
        g_eyeTex[i] = g_real.SDL_CreateGPUTexture(g_device, &ci);
    }
    {
        if (g_uiTex) g_real.SDL_ReleaseGPUTexture(g_device, g_uiTex);
        SDL_GPUTextureCreateInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.type = SDL_GPU_TEXTURETYPE_2D;
        ci.format = fmt;
        ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = g_swapW;
        ci.height = g_swapH;
        ci.layer_count_or_depth = 1;
        ci.num_levels = 1;
        ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
        g_uiTex = g_real.SDL_CreateGPUTexture(g_device, &ci);
    }
    g_eyeW = g_swapW; g_eyeH = g_swapH; g_eyeFmt = fmt;
    logf("stereo: eye textures %ux%u fmt=%d -> %p %p", g_eyeW, g_eyeH, (int)fmt, (void *)g_eyeTex[0], (void *)g_eyeTex[1]);
}

static bool passIsSceneSized(const PassRec &p) {
    if (p.ncolor == 0 || p.w == 0 || p.h == 0 || g_swapW == 0 || g_swapH == 0) return false;
    const double a = (double)p.w / (double)p.h, s = (double)g_swapW / (double)g_swapH;
    return std::fabs(a - s) < 0.02 * s;  // main scene, post chain; skips shadow (no colour) and square probes
}

// The scene-constants block: 1744 bytes in the demo, 2128 in the full game (v0.1.0). The fields the mod uses sit at the same
// place in both (the full game appended data); isCameraBlock checks that before anything is patched.
static void camLenSeen(const float *f, Uint32 n) {  // log once per size whether the block has the expected layout
    static Uint32 seen[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; i++) { if (seen[i] == n) return; if (!seen[i]) { seen[i] = n; break; } }
    const bool ok = isCameraBlock(f);
    logf("camera block: %u bytes, layout %s (fovY %.1f deg, camera pos %.2f %.2f %.2f)", n, ok ? "as expected" : "NOT recognised",
         2.0 * std::atan(1.0 / (std::fabs(f[5]) > 1e-6f ? std::fabs(f[5]) : 1e-6f)) * 57.29578, f[64], f[65], f[66]);
    if (!ok)
        for (Uint32 i = 0; i < n / 4; i += 8)
            logf("  [%3u] %10.4f %10.4f %10.4f %10.4f %10.4f %10.4f %10.4f %10.4f", i, f[i], f[i + 1], f[i + 2], f[i + 3], f[i + 4], f[i + 5], f[i + 6], f[i + 7]);
}

// Preview mode: fixed IPD, no head tracking. f = the scene-constants block (436 or 532 floats), patched in place.
static bool patchCameraBlock(float *f, int eye, bool patchCamPos) {
    if (!isCameraBlock(f)) return false;
    g_obsF5 = f[5]; g_obsF0 = f[0]; g_obsStamp = g_frame;
    const float h = (eye == 0 ? -0.5f : 0.5f) * g_ipd;  // left eye = -right
    const float ex = f[48] * h, ey = f[52] * h, ez = f[56] * h;  // world-space eye offset (row 0 of view = right)

    memcpy(g_M, f, sizeof g_M);  // remember the original M for validating / patching per-draw MVPs
    for (int k = 0; k < 4; k++) g_D[k] = f[k] * ex + f[4 + k] * ey + f[8 + k] * ez;
    g_haveM = true;

    for (int k = 0; k < 4; k++) f[12 + k] -= g_D[k];  // M * (v - e)
    // Geometry passes keep the original camera position (their model matrices are relative to it);
    // full-screen passes reconstruct world positions from depth and need the real eye position.
    if (patchCamPos) { f[64] += ex; f[65] += ey; f[66] += ez; }
    return true;
}

// OpenXR mode: rebuild the whole camera from the headset pose.
//   V_eye = Q^T * V_game, eye offset in view space e (recentered head frame), M' = P_sym * [V_eye | -Q^T e].
// P_sym is the same reversed-Z infinite projection the game uses (near kept), with the headset's symmetric frustum.
// Water: water_fs (and its patch / flow / culvert variants) casts a ray from camWorld through the ray basis, intersects the water
// plane and writes its own depth through viewProj. camWorld is the game camera, which in first person is the chase camera metres
// from the eye, so the surface landed at the wrong depth and vanished behind the ground. Only for those pipelines the fragment
// camera block is rebased onto the eye: camWorld += eye offset and viewProj takes positions relative to the eye. Everything
// else keeps the game camera as its origin (the game draws much of the world relative to it).
static float g_vwOff[2][3], g_vwVe[2][9], g_vwEyeP[2][3], g_vwEyeQ[2][4];  // v0.10.0: per eye: game camera -> eye (world axes), view rotation, headset pose
static unsigned long long g_vwFrame[2] = {~0ull, ~0ull};
static float g_eyeOffW[2][3];                        // world offset of each eye from the game camera (0 where camWorld is already moved)
static std::vector<float> g_fragCam[2];              // the patched camera block last pushed to fragment slot 0, per eye
static std::unordered_set<SDL_GPUShader *> g_waterFs;
static std::unordered_set<SDL_GPUGraphicsPipeline *> g_waterPipe;
// Water diagnostics: water draws and instances (visible water cells, culled by the game against its own camera) per frame.
static SDL_GPURenderPass *g_waterPass = nullptr;
static unsigned g_wDraws = 0, g_wInst = 0, g_wPrevInst = 0, g_wMin = ~0u, g_wMax = 0, g_wFrames = 0, g_wDropLogs = 0, g_wDMin = ~0u, g_wDMax = 0;
static void waterDraw(SDL_GPURenderPass *a, Uint32 inst) { if (a && a == g_waterPass) { g_wDraws++; g_wInst += inst; } }
static void waterFrameEnd() {
    if (g_wInst < g_wMin) g_wMin = g_wInst;
    if (g_wInst > g_wMax) g_wMax = g_wInst;
    if (g_wDraws < g_wDMin) g_wDMin = g_wDraws;
    if (g_wDraws > g_wDMax) g_wDMax = g_wDraws;
    g_wFrames++;
    if (g_wDropLogs < 60 && g_wPrevInst >= 8 && g_wInst * 2 < g_wPrevInst) {
        g_wDropLogs++;
        logf("water: visible cells dropped %u -> %u (frame %llu, %s, eye offset from the game camera %.2f %.2f %.2f m)", g_wPrevInst, g_wInst,
             (unsigned long long)g_frame, g_inVeh ? "in a vehicle" : (g_fpValid ? "first person" : "on foot"), g_eyeOffW[0][0], g_eyeOffW[0][1], g_eyeOffW[0][2]);
    }
    if (g_wFrames >= 450) {
        static int n = 0;
        if (n++ < 60 && g_wDMax > 0)
            logf("water: last 5 s %u..%u water draws, %u..%u instances (visible cells) per frame (%s)", g_wDMin, g_wDMax, g_wMin, g_wMax,
                 g_inVeh ? "in a vehicle" : (g_fpValid ? "first person" : "on foot"));
        g_wFrames = 0; g_wMin = ~0u; g_wMax = 0; g_wDMin = ~0u; g_wDMax = 0;
    }
    g_wPrevInst = g_wInst; g_wDraws = 0; g_wInst = 0;
}
static void waterBlock(const float *src, size_t nfl, int eye, float *out) {
    memcpy(out, src, nfl * sizeof(float));
    const float *e = g_eyeOffW[eye & 1];
    out[64] += e[0]; out[65] += e[1]; out[66] += e[2];
    for (int r = 0; r < 4; r++) out[12 + r] += out[r] * e[0] + out[4 + r] * e[1] + out[8 + r] * e[2];
    static int logged = 0;
    if (logged < 3 && (e[0] != 0.0f || e[1] != 0.0f || e[2] != 0.0f) && (g_frame % 300) == 0) {
        logged++;
        logf("water: camera block rebased onto eye %d (offset from the game camera %.2f %.2f %.2f m)", eye, e[0], e[1], e[2]);
    }
}
static void fragCamStore(int eye, const float *f, Uint32 len) { g_fragCam[eye & 1].assign(f, f + len / 4); }
static bool patchCameraBlockXR(float *f, int eye, bool patchCamPos) {
    if (!isCameraBlock(f)) return false;
    const XrEyeData &xe = g_xe[eye];
    g_obsF5 = f[5]; g_obsF0 = f[0]; g_obsStamp = g_frame;  // what FOV the game itself used this frame
    if (eye == 0) {  // diagnostics: every camera block of the frame (the trace shows whether they all agree)
        if (g_blkFrame != g_frame) { g_blkFrame = g_frame; memcpy(g_blkPrev, g_blkRec, sizeof g_blkRec); g_blkNPrev = g_cbN; g_cbN = 0; }
        if (g_cbN < 6) {
            const float bx = f[48 + 2], by = f[48 + 6], bz = f[48 + 10];  // back axis of the view rotation
            g_blkRec[g_cbN++] = {f[5], f[27], std::atan2(-bx, bz) * 57.29578f, std::asin(clampf(by, -1.0f, 1.0f)) * -57.29578f};
        }
    }
    if (eye == 0) {
        {   // v0.9.84: game step detection, once per frame (the camera position only changes on the game's 60 Hz steps)
            static unsigned long long tkF = ~0ull;
            static float prevC[3] = {0, 0, 0};
            if (tkF != g_frame) {
                tkF = g_frame;
                g_tickNow = f[64] != prevC[0] || f[65] != prevC[1] || f[66] != prevC[2];
                prevC[0] = f[64]; prevC[1] = f[65]; prevC[2] = f[66];
                for (int j = 0; j < 3; j++) g_tkFwdFrame[j] = -f[48 + 4 * j + 2];
            }
        }
        g_fpCam[0] = f[64]; g_fpCam[1] = f[65]; g_fpCam[2] = f[66];
        // Vehicle detection, once per game frame. The chase-camera parameter f[27] is ~3.33 on foot and ~20 in vehicles, but it lags
        // the camera flight, so two more signals are used: the camera being far from the tracked character, and the character
        // no longer being drawn. First person is suspended in vehicles and comes back on foot.
        if (g_vehLastFrame != g_frame) {
            g_vehLastFrame = g_frame;
            float dist = 0.0f;
            if (g_fpHave) {
                float d2 = 0;
                for (int j = 0; j < 3; j++) { const float d = g_fpWorld[j] - f[64 + j]; d2 += d * d; }
                dist = std::sqrt(d2);
            }
            const bool hi = f[27] > 6.0f;
            g_vehCount = hi ? (g_vehCount < 1000 ? g_vehCount + 1 : g_vehCount) : 0;
            g_onFootCnt = hi ? 0 : (g_onFootCnt < 1000 ? g_onFootCnt + 1 : g_onFootCnt);
            g_vehFar = (g_fpHave && dist > 9.0f) ? (g_vehFar < 1000 ? g_vehFar + 1 : g_vehFar) : 0;
            bool inVeh = g_inVeh;
            const char *why = "";
            if (!inVeh) {
                if (g_vehCount >= 4) { inVeh = true; why = "chase camera parameter"; }
                else if (g_vehFar >= 6) { inVeh = true; why = "camera far from the character"; }
                else if (g_fpSeen && g_fpMiss >= 30) { inVeh = true; why = "character no longer drawn"; }
            } else if (g_onFootCnt >= 10 && g_fpHave && g_fpMiss <= 5 && dist < 8.0f) inVeh = false;
            if (inVeh != g_inVeh) {
                g_inVeh = inVeh;
                if (inVeh) g_vehEnterFrame = g_frame;
                g_simDisc++;
                if (inVeh) { g_fpHave = false; g_fpSeen = false; g_fpMiss = 0; }
                logf("vehicle: %s (%s, camera f[27]=%.2f, character distance %.1f m)", inVeh ? "entered" : "left", inVeh ? why : "back on foot", f[27], dist);
            }
        }
        g_fpAct = g_fpOn && !g_inVeh;
        {   // How far does the game camera swing sideways when the injected yaw turns it? (orbit radius around a pivot straight ahead of the camera)
            float fh[2] = {-f[50], -f[58]};
            const float hl = std::sqrt(fh[0] * fh[0] + fh[1] * fh[1]);
            if (hl > 0.2f) {
                fh[0] /= hl; fh[1] /= hl;
                const float sg = (f[48] * (-f[58]) - f[56] * (-f[50])) >= 0.0f ? 1.0f : -1.0f;
                const int m = f[27] < 6.0f ? 0 : (f[27] < 15.0f ? 1 : 2);
                if (g_regHave && g_regMode == m) {
                    const float dph = (g_cplIa[0] - g_regIaPrev) * sg;
                    if (std::fabs(dph) > 1e-4f && std::fabs(dph) < 0.3f) {
                        const float cy = std::cos(dph), sy = std::sin(dph);
                        const float ux = -((cy - 1.0f) * g_regFwd[0] + sy * g_regFwd[1]);
                        const float uz = -(-sy * g_regFwd[0] + (cy - 1.0f) * g_regFwd[1]);
                        const float dx = f[64] - g_regPos[0], dz = f[66] - g_regPos[2];
                        if (std::fabs(dx) < 1.0f && std::fabs(dz) < 1.0f) {
                            g_regSxy[m] = g_regSxy[m] * 0.998 + (double)(dx * ux + dz * uz);
                            g_regSxx[m] = g_regSxx[m] * 0.998 + (double)(ux * ux + uz * uz);
                        }
                    }
                }
                g_regHave = true; g_regMode = m; g_regIaPrev = g_cplIa[0];
                g_regPos[0] = f[64]; g_regPos[1] = f[65]; g_regPos[2] = f[66];
                g_regFwd[0] = fh[0]; g_regFwd[1] = fh[1];
                g_pivR = clampf((float)(g_regSxy[m] / (g_regSxx[m] + 2e-4)), -1.0f, 15.0f);  // negative: the pivot is behind the camera (cockpit view: the head turns about a point ~10 cm behind the eye)
                static float lastLog = 1e9f;
                if ((g_frame % 240) == 0 && std::fabs(g_cplIa[0]) > 0.05f && std::fabs(g_pivR - lastLog) > 0.05f) {
                    lastLog = g_pivR;
                    logf("couple: camera orbit radius (mode %d) %.2f m", m, g_pivR);
                }
            }
        }
    }
    float Vg[3][3], Ve[3][3], t[3], ev[3] = {xe.ev[0], xe.ev[1] + g_heightOff, xe.ev[2]};
    const float ev0[3] = {ev[0], ev[1], ev[2]};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) Vg[i][j] = f[48 + 4 * j + i];
    const float *Qr = xe.Q;
    float fpP[3] = {0, 0, 0};
    float dp[3] = {0, 0, 0};  // world offset of the eye from the game camera (orbit swing-back, vertical smoothing)
    g_fpValid = false;
    if (eye == 0) {
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) g_cplVg[i * 3 + j] = Vg[i][j];
        g_cplNew = true;
        g_cplMode = f[27] < 6.0f ? 0 : (f[27] < 15.0f ? 1 : 2);
        g_camF27 = f[27];
        g_camF5 = f[5];
    }
    if (eye == 0)
        for (int j = 0; j < 3; j++) g_fpFw[j] = -Vg[2][j];
    if (g_fpAct) {
        g_fpDist = f[27];
        if (g_fpHave) {  // eye = character origin + head height (+ forward offset); the character is tracked in world space,
                         // so it stays right even though the game camera moves with the mouse
            for (int j = 0; j < 3; j++) {
                g_fpPiv[j] = g_fpWorld[j] - f[64 + j];
                fpP[j] = g_fpPiv[j] + g_fpFw[j] * g_fpFwd;
            }
            fpP[1] += g_fpUp;
            g_fpValid = true;
        }
    }
    if (g_cplIa[0] != 0.0f || g_cplIa[1] != 0.0f) {
        // Remove the rotation the game camera took through injected mouse movement, exactly as the game applied it:
        // yaw about the WORLD up axis, pitch about the camera's own right axis (V_base = Rx(Ip) * V * Ry(phi)).
        const float *fwv = &Vg[2][0];  // back axis; forward = -back
        const float sgn = (Vg[0][0] * (-fwv[2]) - Vg[0][2] * (-fwv[0])) >= 0.0f ? 1.0f : -1.0f;  // which way a +y rotation turns relative to "right"
        const float ph = g_cplIa[0] * sgn, cy = std::cos(ph), sy = std::sin(ph);
        const float Ry[3][3] = {{cy, 0, sy}, {0, 1, 0}, {-sy, 0, cy}};
        {   // the camera orbited a pivot straight ahead of it by the injected yaw: put the eye back where it would have been
            float fx = -Vg[2][0], fz = -Vg[2][2];
            const float hl = std::sqrt(fx * fx + fz * fz);
            if (g_cplMode == 0 && g_fpHave && !g_fpAct) {  // on-foot third person: orbit about the tracked character
                const float dx = f[64] - g_fpWorld[0], dz = f[66] - g_fpWorld[2];
                dp[0] = (cy * dx - sy * dz) - dx;
                dp[2] = (sy * dx + cy * dz) - dz;
            } else if (hl > 0.2f && g_pivR != 0.0f) {
                fx /= hl; fz /= hl;
                const float rx = cy * fx - sy * fz, rz = sy * fx + cy * fz;  // forward rotated back by the injected yaw
                dp[0] = -g_pivR * (rx - fx);
                dp[2] = -g_pivR * (rz - fz);
            }
        }
        float T[3][3];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) {
                float acc = 0;
                for (int k = 0; k < 3; k++) acc += Vg[i][k] * Ry[k][j];
                T[i][j] = acc;
            }
        const float cp = std::cos(g_cplIa[1]), sp = std::sin(g_cplIa[1]);
        const float Mx[3][3] = {{1, 0, 0}, {0, cp, -sp}, {0, sp, cp}};
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) {
                float acc = 0;
                for (int k = 0; k < 3; k++) acc += Mx[i][k] * T[k][j];
                Vg[i][j] = acc;
            }
    }
    if (eye == 0) for (int j = 0; j < 3; j++) g_dpW[j] = g_fpValid ? 0.0f : dp[j];
    if (eye == 0) {  // vehicle pose for the SimHub output (game rotation without the head-coupling injection)
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) g_simVg[i * 3 + j] = Vg[i][j];
        g_simNew = true;
        g_rotLockOn = false;
    }
    float Rcb[9];  // this frame's game camera (head coupling removed), world <- camera
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) Rcb[i * 3 + j] = Vg[j][i];
    float Rcb0[9], tkR[9], tkD[3] = {0, 0, 0};  // v0.9.84: carried pose, step-predicted cab and eye offset
    memcpy(Rcb0, Rcb, sizeof Rcb0);
    bool tkOk = false;
    bool cfUsed = false;  // v0.9.85: tkR / tkD are this frame's measured cab (not a prediction)
    if (g_posLock > 0 && g_inVeh && g_lockUse) {
        // The head-coupling estimate can be wrong by many degrees for a few frames (the game stops turning its cockpit camera at
        // about 91 degrees; after the VR menu closes the coupling catches up a large turn). Then the game camera jumps against the
        // cab; use the measured cab pose instead and treat the camera as where the cab says it is.
        float Rc1[9];
        m3mul(Rcb, g_lockRrel, Rc1);
        // The backup is an extrapolation and the game moves the vehicle in uneven steps, so allow for the vehicle's own turn per frame.
        const float jang = matAngle(Rc1, g_refExt);
        const bool jump = g_kRescale > 0 || jang > 0.0105f + 2.0f * (g_cabDR > 0.0f ? g_cabDR : 0.0f);
        if (eye == 0) g_lockDbg[1] = jang * 57.29578f;
        if (jump) {
            float Rrt[9];
            m3tr(g_lockRrel, Rrt);
            m3mul(g_refExt, Rrt, Rcb);
        }
        if (eye == 0) { g_camJump = jump; if (jump) g_camJumpN++; }
        memcpy(Rcb0, Rcb, sizeof Rcb0);
        // v0.9.84: predict the cab for this frame from the game steps instead of carrying it on the game camera minus the head-coupling
        // estimate. On a repeated frame the cab has not moved (last measured pose exact); on a game step it moved one step (the last
        // step's turn). The game camera's place in the cab follows from its real turn against the cab (orbit about its pivot), so
        // neither the coupling estimate nor the 60/72 Hz pattern enters the eye position or the view rotation.
        // v0.9.85: this frame's cab from this frame's part rows when they are already uploaded (no prediction needed)
        static unsigned long long cfF = ~0ull;
        static bool cfOk = false;
        static float cfR[9], cfG[3];
        if (cfF != g_frame) {
            cfF = g_frame;
            int nU = 0;
            cfOk = g_refLost == 0 && cabNowSolve(cfR, cfG, nU);
            if (cfOk) g_cfHit++; else g_cfMiss++;
            if (cfOk) { memcpy(g_cabNowR, cfR, sizeof g_cabNowR); memcpy(g_cabNowG, cfG, sizeof g_cabNowG); g_cabNowF = g_frame; }
            static int nLog = 0;
            if ((g_cfHit + g_cfMiss) % 900 == 0 && nLog < 40) {
                nLog++;
                logf("cab lock: this frame's cab parts available at the camera in %llu of %llu frames (%d of %d parts used now)", g_cfHit, g_cfHit + g_cfMiss, nU, g_cfN);
            }
        }
        if (!jump && cfOk) {
            float Rrt[9], Rt2[9];
            memcpy(tkR, cfR, sizeof tkR);
            for (int i = 0; i < 3; i++) tkD[i] = cfG[i] + tkR[i * 3 + 0] * g_lockO[0] + tkR[i * 3 + 1] * g_lockO[1] + tkR[i * 3 + 2] * g_lockO[2];
            m3tr(g_lockRrel, Rrt);
            m3mul(tkR, Rrt, Rt2);
            tkOk = matAngle(Rt2, Rcb0) < 0.035f;
            if (tkOk) { memcpy(Rcb, Rt2, sizeof Rt2); cfUsed = true; }
            else {
                static int nBad = 0;
                if (nBad++ < 10) logf("cab lock: this frame's cab parts are %.1f deg off the game camera; not used", matAngle(Rt2, Rcb0) * 57.2958f);
            }
        }
        if (!tkOk && !jump && g_tkValid && g_tkFwdOk && g_refLost == 0) {
            if (g_tickNow && g_tkDROk) m3mul(g_tkDR, g_cabMeasR, tkR); else memcpy(tkR, g_cabMeasR, sizeof tkR);
            float pos[3] = {g_tkPos[0], g_tkPos[1], g_tkPos[2]};
            if (g_tickNow) {
                float fP[3], uP[3];
                for (int k = 0; k < 3; k++) {
                    fP[k] = tkR[0 * 3 + k] * g_tkFwdFrame[0] + tkR[1 * 3 + k] * g_tkFwdFrame[1] + tkR[2 * 3 + k] * g_tkFwdFrame[2];
                    uP[k] = tkR[1 * 3 + k];
                }
                const float du = fP[0] * uP[0] + fP[1] * uP[1] + fP[2] * uP[2];
                for (int k = 0; k < 3; k++) fP[k] -= du * uP[k];
                const float l = std::sqrt(fP[0] * fP[0] + fP[1] * fP[1] + fP[2] * fP[2]);
                if (l > 0.2f) for (int k = 0; k < 3; k++) pos[k] -= g_pivR * (fP[k] / l - g_tkFwdP[k]);  // camera = C - pivR * forward
            }
            for (int i = 0; i < 3; i++)
                tkD[i] = tkR[i * 3 + 0] * (g_lockO[0] - pos[0]) + tkR[i * 3 + 1] * (g_lockO[1] - pos[1]) + tkR[i * 3 + 2] * (g_lockO[2] - pos[2]);
            float Rrt[9], Rt2[9];
            m3tr(g_lockRrel, Rrt);
            m3mul(tkR, Rrt, Rt2);  // the game camera this cab implies (head coupling removed)
            tkOk = matAngle(Rt2, Rcb0) < 0.035f;  // within 2 deg of the carried pose, else something is off: keep the carried pose
            if (tkOk) memcpy(Rcb, Rt2, sizeof Rt2);
            if (tkOk && g_cabNowF != g_frame) {  // v0.10.1: the predicted cab for this frame (its rows are not uploaded yet)
                memcpy(g_cabNowR, tkR, sizeof g_cabNowR);
                for (int i = 0; i < 3; i++) g_cabNowG[i] = -(tkR[i * 3] * pos[0] + tkR[i * 3 + 1] * pos[1] + tkR[i * 3 + 2] * pos[2]);
                g_cabNowF = g_frame;
            }
            {
                static int nBad = 0;
                static unsigned long long lastBad = 0;
                if (!tkOk && nBad < 20 && g_frame - lastBad > 900) { nBad++; lastBad = g_frame; logf("cab lock: step prediction off by %.1f deg against the game camera; carried pose used", matAngle(Rt2, Rcb0) * 57.2958f); }
            }
        }
        // v0.9.81: the game camera carries the cab into this frame only as well as the head-coupling estimate removes the injected turn.
        // The game smooths injected mouse movement, so while the head speeds up or slows down the estimate is a fraction of a degree off
        // and the view wobbled (+-0.4 deg on fast head turns, vehicle standing still). While the cab itself hardly turns, the measured
        // cab pose (last frame's parts; nothing to extrapolate then) is exact, so use it; blend back to the carried pose as the vehicle
        // turns (there the measured pose steps unevenly, see "No prediction" above).
        static float wMeas = 0.0f;
        static unsigned long long wMeasF = ~0ull;
        if (eye == 0 && wMeasF != g_frame) {  // v0.9.84: once per frame (this runs for every camera block)
            wMeasF = g_frame;
            // v0.9.83: full weight up to 0.0012 rad/frame (~5 deg/s: a loader at idle jitters ~0.03 deg/frame and that pulled the weight
            // down to 0.67), none from 0.003 (~13 deg/s); only with a fresh measurement
            const float tgt = (g_cabDR >= 0.0f && g_refLost == 0) ? clampf((0.003f - g_cabDR) / 0.0018f, 0.0f, 1.0f) : 0.0f;
            wMeas += (tgt > wMeas ? 0.04f : 0.3f) * (tgt - wMeas);  // back to the carried pose quickly when the vehicle starts turning
            g_lockDbgW = wMeas;
        }
        if (!jump && wMeas > 0.001f && !cfUsed) {
            float Rrt[9], Rm[9], qa[4], qb[4];
            m3tr(g_lockRrel, Rrt);
            m3mul(g_refExt, Rrt, Rm);
            matToQuat(Rcb, qa);
            matToQuat(Rm, qb);
            if (qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3] < 0.0f) for (int k = 0; k < 4; k++) qb[k] = -qb[k];
            for (int k = 0; k < 4; k++) qa[k] = (1.0f - wMeas) * qa[k] + wMeas * qb[k];
            quatNormalize(qa);
            quatToMat(qa, Rcb);
        }
    }
    if (g_rotLock && g_posLock > 0 && g_inVeh && g_lockUse && g_cplMode == 2) {
        // Cab rotation lock: view rotation = cab orientation * slow camera-in-cab average. The game camera (turned by the head
        // coupling, only needed for culling) no longer decides what you see, so coupling errors and lag cannot turn the world.
        float Ro[9], Rb[9];
        quatToMat(g_lockQoff, Ro);
        m3mul(Rcb, g_lockRrel, g_refPred.R);  // the cab now
        if (g_cabLevel) {
            // v0.9.86: the game's cockpit camera keeps whatever up/down tilt it had (mouse, last vehicle): 15-22 deg down against the cab
            // after getting in, until you get out and in again. The headset adds its own pitch on top, so the cab looked tilted, and
            // turning the head sideways turned that tilt into a roll the wrong way. Keep only the heading of the camera in the cab:
            // forward levelled against the cab's up axis (the part axis closest to world up, so the view still tilts with the cab).
            // v0.9.87: the cab's up axis is chosen once when the lock (re)starts and then kept. Choosing it every frame switched axes
            // when the vehicle tilted past 30 deg, and the view jumped ~28 deg and back.
            static float upC[3] = {0, 1, 0};
            static unsigned long long upF = 0;
            static unsigned upGen = 0;
            // v0.9.93: also when the cab reference part changed. Right after getting into the dozer the lock took a small part
            // (up = its y axis), lost it and 10 frames later took the main cab part (up = its z axis) with no 30-frame pause, so
            // the old part's up axis was kept and the view was levelled against a sideways axis: tilted 90 deg.
            if (g_frame > upF + 30 || upGen != g_cabRefGen) {  // lock just started (or came back after a pause, or a new reference part)
                upGen = g_cabRefGen;
                const float *Rw = g_refPred.R;
                float u[3] = {Rw[3], Rw[4], Rw[5]};  // world up in the cab part frame (row 1 of world <- cab)
                int bk = 0;
                for (int k = 1; k < 3; k++) if (std::fabs(u[k]) > std::fabs(u[bk])) bk = k;
                if (std::fabs(u[bk]) > 0.866f) { const float sg = u[bk] > 0.0f ? 1.0f : -1.0f; u[0] = u[1] = u[2] = 0.0f; u[bk] = sg; }  // within 30 deg: the cab's own axis
                memcpy(upC, u, sizeof upC);
                logf("cab lock: cab up axis %s (%.2f %.2f %.2f in the cab part frame)", std::fabs(u[bk]) == 1.0f ? "taken from the cab" : "taken from the world (cab tilted at lock-in)", u[0], u[1], u[2]);
            }
            upF = g_frame;
            const float up[3] = {upC[0], upC[1], upC[2]};
            const float bz[3] = {Ro[2], Ro[5], Ro[8]};  // camera back axis in the cab frame
            const float d = bz[0] * up[0] + bz[1] * up[1] + bz[2] * up[2];
            float z[3] = {bz[0] - d * up[0], bz[1] - d * up[1], bz[2] - d * up[2]};
            const float zl = std::sqrt(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
            if (zl > 0.2f) {
                for (int k = 0; k < 3; k++) z[k] /= zl;
                const float x[3] = {up[1] * z[2] - up[2] * z[1], up[2] * z[0] - up[0] * z[2], up[0] * z[1] - up[1] * z[0]};
                for (int k = 0; k < 3; k++) { Ro[k * 3 + 0] = x[k]; Ro[k * 3 + 1] = up[k]; Ro[k * 3 + 2] = z[k]; }
                if (g_seatSnapReq) {
                    // v0.9.89: face the cab's forward: the cab part's horizontal axis closest to where the camera looks (the parts are
                    // boxes lined up with the vehicle), whatever the game camera's own heading in the cab was.
                    g_seatSnapReq = false;
                    float bz[3] = {z[0], z[1], z[2]}, bd = -2.0f;
                    for (int a = 0; a < 3; a++)
                        for (int sg = -1; sg <= 1; sg += 2) {
                            float c[3] = {0, 0, 0};
                            c[a] = (float)sg;
                            const float cu = c[0] * up[0] + c[1] * up[1] + c[2] * up[2];
                            for (int k = 0; k < 3; k++) c[k] -= cu * up[k];
                            const float cl = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
                            if (cl < 0.5f) continue;  // the up axis itself
                            for (int k = 0; k < 3; k++) c[k] /= cl;
                            const float dd = c[0] * z[0] + c[1] * z[1] + c[2] * z[2];
                            if (dd > bd) { bd = dd; memcpy(bz, c, sizeof bz); }
                        }
                    const float nx[3] = {up[1] * bz[2] - up[2] * bz[1], up[2] * bz[0] - up[0] * bz[2], up[0] * bz[1] - up[1] * bz[0]};
                    for (int k = 0; k < 3; k++) { Ro[k * 3 + 0] = nx[k]; Ro[k * 3 + 1] = up[k]; Ro[k * 3 + 2] = bz[k]; }
                    matToQuat(Ro, g_lockQoff);
                    g_qoffHold = true;
                    logf("seat snap: view faces the cab's forward (game camera was %.1f deg to the side of it)", std::acos(clampf(bd, -1.0f, 1.0f)) * 57.2958f);
                }
                if (eye == 0) {
                    static int nLog = 0;
                    static float lastTilt = 0.0f;
                    const float tilt = std::asin(clampf(d, -1.0f, 1.0f)) * 57.2958f;
                    if (std::fabs(tilt - lastTilt) > 3.0f && nLog < 30) { nLog++; lastTilt = tilt; logf("cab lock: game camera tilted %.1f deg in the cab; view kept level with the cab", tilt); }
                }
            }
        }
        m3mul(g_refPred.R, Ro, Rb);  // world <- camera
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) Vg[i][j] = Rb[j * 3 + i];
        if (eye == 0) g_rotLockOn = true;
    }
    if (eye == 0) for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) g_viewVg[i * 3 + j] = Vg[i][j];
    if (g_posLock > 0 && g_inVeh && g_lockUse) {  // cockpit position lock: hold the eye at the camera's slow-average spot in the cab (removes shake and sway)
        const float lam = (float)g_posLock * 0.01f;
        for (int j = 0; j < 3; j++) dp[j] *= 1.0f - lam;  // the lock's spot already includes the swing-back
        float dW[3];  // lock offset in world axes (it is kept in the game camera's axes)
        for (int i = 0; i < 3; i++) dW[i] = Rcb0[i * 3 + 0] * g_lockD[0] + Rcb0[i * 3 + 1] * g_lockD[1] + Rcb0[i * 3 + 2] * g_lockD[2];
        if (tkOk) {  // v0.9.84: the step-predicted eye, unless it is far (5 cm) from the carried one
            const float ex = tkD[0] - dW[0], ey = tkD[1] - dW[1], ez = tkD[2] - dW[2];
            if (ex * ex + ey * ey + ez * ez < 0.0025f) memcpy(dW, tkD, sizeof dW);
            else tkOk = false;
        }
        if (eye == 0) g_lockDbgT = (tkOk ? 1.0f : 0.0f) + (g_tickNow ? 2.0f : 0.0f) + (cfUsed && tkOk ? 4.0f : 0.0f);
        // v0.9.82: g_lockD is the eye spot as an offset from LAST frame's game camera. With head coupling the camera swings in the cab
        // (a few mm per frame), so the eye trailed it by a frame; the game moves its camera at 60 Hz, and on the repeated frames (every
        // 6th at 72 Hz) the trailing vanished: a 1.6 mm jump and 2.4 mm back, 12 times a second, seen as judder of the cab (not of the
        // far scenery). While the vehicle stands still, place the eye from the measured cab instead (nothing to carry then).
        static float wPos = 0.0f;
        static unsigned long long wPosF = ~0ull;
        if (eye == 0 && wPosF != g_frame) {
            wPosF = g_frame;
            const float tgt = g_refLost == 0 ? clampf((0.4f - g_cabSpdE) / 0.3f, 0.0f, 1.0f) * clampf((0.2f - g_cabTurnE) / 0.12f, 0.0f, 1.0f) : 0.0f;  // v0.9.83: full up to 0.1 m/s and 0.08 rad/s
            wPos += (tgt > wPos ? 0.04f : 0.3f) * (tgt - wPos);
            g_lockDbgP = wPos;
        }
        if (wPos > 0.001f && !(cfUsed && tkOk)) {
            for (int i = 0; i < 3; i++) {
                const float eW = g_cabMeasT[i] + g_cabMeasR[i * 3 + 0] * g_lockO[0] + g_cabMeasR[i * 3 + 1] * g_lockO[1] + g_cabMeasR[i * 3 + 2] * g_lockO[2];
                dW[i] = (1.0f - wPos) * dW[i] + wPos * (eW - f[64 + i]);
            }
        }
        for (int i = 0; i < 3; i++) {
            float acc = 0;
            for (int j = 0; j < 3; j++) acc += Vg[i][j] * dW[j];
            ev[i] += lam * acc;
        }
        if (eye == 0) { g_lockDbg[0] = g_camJump ? 2.0f : 1.0f; g_lockDbg[2] = lam * g_lockD[0]; g_lockDbg[3] = lam * g_lockD[1]; g_lockDbg[4] = lam * g_lockD[2]; }
    }
    {   // pitch offset: tilt the game camera about its own right axis by the pitch offset
        const float alpha = (g_pitchOff + (g_fpValid ? g_fpPitch : 0.0f)) * (float)(kPi / 180.0) + (g_fpValid ? g_fpOverS : 0.0f);
        if (std::fabs(alpha) > 1e-4f) {
            const float c = std::cos(alpha), sn = std::sin(alpha);
            for (int j = 0; j < 3; j++) {
                const float r1 = Vg[1][j], r2 = Vg[2][j];
                Vg[1][j] = c * r1 + sn * r2;
                Vg[2][j] = -sn * r1 + c * r2;
            }
        }
    }
    if (std::fabs(g_rollOff) > 1e-3f) {  // horizon roll: turn the camera about its own forward axis (positive: the view turns clockwise)
        const float be = g_rollOff * (float)(kPi / 180.0), c = std::cos(be), sn = std::sin(be);
        for (int j = 0; j < 3; j++) {
            const float r0 = Vg[0][j], r1 = Vg[1][j];
            Vg[0][j] = c * r0 + sn * r1;
            Vg[1][j] = -sn * r0 + c * r1;
        }
    }
    if (!g_fpValid && (dp[0] != 0.0f || dp[1] != 0.0f || dp[2] != 0.0f))
        for (int i = 0; i < 3; i++) {
            float acc = 0;
            for (int j = 0; j < 3; j++) acc += Vg[i][j] * dp[j];
            ev[i] += acc;
        }
    if (g_fpValid)  // move the eye from the chase camera to the head: world offset fpP, in the (levelled) camera frame
        for (int i = 0; i < 3; i++) {
            float acc = 0;
            for (int j = 0; j < 3; j++) acc += Vg[i][j] * fpP[j];
            ev[i] += acc;
        }
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            float acc = 0;
            for (int k = 0; k < 3; k++) acc += Qr[k * 3 + i] * Vg[k][j];
            Ve[i][j] = acc;
        }
    for (int i = 0; i < 3; i++) {
        float acc = 0;
        for (int k = 0; k < 3; k++) acc += Qr[k * 3 + i] * ev[k];
        t[i] = -acc;
    }
    float a, c, sx, sy;
    frustumParams(eye, a, c, sx, sy);
    const float nearP = f[14];

    memcpy(g_M, f, sizeof g_M);  // original M, for validating per-draw MVPs
    float M[16];
    for (int j = 0; j < 3; j++) {
        M[4 * j + 0] = a * Ve[0][j] - sx * Ve[2][j];
        M[4 * j + 1] = c * Ve[1][j] - sy * Ve[2][j];
        M[4 * j + 2] = 0.0f;
        M[4 * j + 3] = -Ve[2][j];
    }
    M[12] = a * t[0] - sx * t[2]; M[13] = c * t[1] - sy * t[2]; M[14] = nearP; M[15] = -t[2];
    memcpy(g_Mnew, M, sizeof M);

    for (int i = 0; i < 3; i++) {  // camera world position += Vg^T * e
        float acc = 0;
        for (int k = 0; k < 3; k++) acc += Vg[k][i] * ev[k];
        if (patchCamPos && eye == 0) {
            float a2 = 0;
            for (int k = 0; k < 3; k++) a2 += Vg[k][i] * (ev[k] - ev0[k]);
            g_eyeBase[i] = f[64 + i] + a2;
        }
        if (patchCamPos) f[64 + i] += acc;
        if (!patchCamPos) g_eyeOffW[eye & 1][i] = acc;  // depthless passes (post) move camWorld themselves and draw no water
        g_vwOff[eye & 1][i] = acc;  // v0.10.0: for placing things in the game world on compositor layers
    }
    {   // v0.10.0: this eye's view and the headset pose it was rendered for (world <-> headset for the music player in the cab)
        const int e = eye & 1;
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) g_vwVe[e][i * 3 + j] = Ve[i][j];
        const vrxr::Eye &xe = vrxr::eye(e);
        memcpy(g_vwEyeP[e], xe.p, sizeof g_vwEyeP[e]);
        memcpy(g_vwEyeQ[e], xe.q, sizeof g_vwEyeQ[e]);
        g_vwFrame[e] = g_frame;
    }
    memcpy(f, M, sizeof M);                                                         // view-projection
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) f[48 + 4 * j + i] = Ve[i][j];                    // view rotation
    // Floats 16..31 are the game's invViewProj, but its shaders (water, sky, outlines) only cast rays with columns 0, 1 and 3 and
    // divide by their w, which the game's finite far plane keeps non-zero. The exact inverse of this eye's infinite-far matrix
    // has w = 0 there (v0.9.50 wrote it: NaN outlines turned vehicles and trees black), so only the ray basis is replaced.
    for (int j = 0; j < 3; j++) { f[28 + j] = -Ve[2][j] - (sx / a) * Ve[0][j] - (sy / c) * Ve[1][j]; f[16 + j] = Ve[0][j] / a; f[20 + j] = Ve[1][j] / c; }  // centre ray, ray basis
    g_haveM = true;
    return true;
}

