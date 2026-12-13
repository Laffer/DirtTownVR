// render/camera_cab.inl - the camera patch in the cockpit: the cab pose for this frame, the cab rotation and position
// locks. Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.

// The game camera against the measured cab. On a jump, Rcb (the game camera, head coupling removed) is replaced by the
// camera the measured cab implies.
static bool cabCameraJump(int eye, float (&Rcb)[9]) {
    float Rc1[9];
    m3mul(Rcb, g_lockRrel, Rc1);
    // The backup is an extrapolation and the game moves the vehicle in uneven steps, so allow for the vehicle's own
    // turn per frame.
    const float jang = matAngle(Rc1, g_refExt);
    const bool jump = g_kRescale > 0 || jang > 0.0105f + 2.0f * (g_cabDR > 0.0f ? g_cabDR : 0.0f);
    if (eye == 0) {
        g_lockDbg[1] = jang * 57.29578f;
    }
    if (jump) {
        float Rrt[9];
        m3tr(g_lockRrel, Rrt);
        m3mul(g_refExt, Rrt, Rcb);
    }
    if (eye == 0) {
        g_camJump = jump;
        if (jump) {
            g_camJumpN++;
        }
    }
    return jump;
}

// v0.9.85: this frame's cab from this frame's part rows when they are already uploaded (no prediction needed).
static void cabFromThisFramesParts(bool jump, float (&Rcb)[9], const float (&Rcb0)[9], float (&tkR)[9], float (&tkD)[3],
                                   bool &tkOk, bool &cfUsed) {
    static unsigned long long cfF = ~0ull;
    static bool cfOk = false;
    static float cfR[9];
    static float cfG[3];
    if (cfF != g_frame) {
        cfF = g_frame;
        int nU = 0;
        cfOk = g_refLost == 0 && cabNowSolve(cfR, cfG, nU);
        if (cfOk) {
            g_cfHit++;
        } else {
            g_cfMiss++;
        }
        if (cfOk) {
            memcpy(g_cabNowR, cfR, sizeof g_cabNowR);
            memcpy(g_cabNowG, cfG, sizeof g_cabNowG);
            g_cabNowF = g_frame;
        }
        static int nLog = 0;
        if ((g_cfHit + g_cfMiss) % 900 == 0 && nLog < 40) {
            nLog++;
            logf(
                "cab lock: this frame's cab parts available at the camera in %llu of %llu frames (%d of %d parts used now)",
                g_cfHit, g_cfHit + g_cfMiss, nU, g_cfN);
        }
    }
    if (!jump && cfOk) {
        float Rrt[9];
        float Rt2[9];
        memcpy(tkR, cfR, sizeof tkR);
        for (int i = 0; i < 3; i++) {
            tkD[i] = cfG[i] + tkR[i * 3 + 0] * g_lockO[0] + tkR[i * 3 + 1] * g_lockO[1] + tkR[i * 3 + 2] * g_lockO[2];
        }
        m3tr(g_lockRrel, Rrt);
        m3mul(tkR, Rrt, Rt2);
        tkOk = matAngle(Rt2, Rcb0) < 0.035f;
        if (tkOk) {
            memcpy(Rcb, Rt2, sizeof Rt2);
            cfUsed = true;
        } else {
            static int nBad = 0;
            if (nBad++ < 10) {
                logf("cab lock: this frame's cab parts are %.1f deg off the game camera; not used",
                     matAngle(Rt2, Rcb0) * 57.2958f);
            }
        }
    }
}

// v0.9.84: the cab predicted from the game steps when this frame's parts are not uploaded yet: on a repeated frame the
// last measured pose, on a game step that pose turned by the last step.
static void cabFromStepPrediction(bool jump, float (&Rcb)[9], const float (&Rcb0)[9], float (&tkR)[9], float (&tkD)[3],
                                  bool &tkOk) {
    if (!tkOk && !jump && g_tkValid && g_tkFwdOk && g_refLost == 0) {
        if (g_tickNow && g_tkDROk) {
            m3mul(g_tkDR, g_cabMeasR, tkR);
        } else {
            memcpy(tkR, g_cabMeasR, sizeof tkR);
        }
        float pos[3] = {g_tkPos[0], g_tkPos[1], g_tkPos[2]};
        if (g_tickNow) {
            float fP[3];
            float uP[3];
            for (int k = 0; k < 3; k++) {
                fP[k] = tkR[0 * 3 + k] * g_tkFwdFrame[0] + tkR[1 * 3 + k] * g_tkFwdFrame[1] +
                        tkR[2 * 3 + k] * g_tkFwdFrame[2];
                uP[k] = tkR[1 * 3 + k];
            }
            const float du = fP[0] * uP[0] + fP[1] * uP[1] + fP[2] * uP[2];
            for (int k = 0; k < 3; k++) {
                fP[k] -= du * uP[k];
            }
            const float l = std::sqrt(fP[0] * fP[0] + fP[1] * fP[1] + fP[2] * fP[2]);
            if (l > 0.2f) {
                for (int k = 0; k < 3; k++) {
                    pos[k] -= g_pivR * (fP[k] / l - g_tkFwdP[k]);  // camera = C - pivR * forward
                }
            }
        }
        for (int i = 0; i < 3; i++) {
            tkD[i] = tkR[i * 3 + 0] * (g_lockO[0] - pos[0]) + tkR[i * 3 + 1] * (g_lockO[1] - pos[1]) +
                     tkR[i * 3 + 2] * (g_lockO[2] - pos[2]);
        }
        float Rrt[9];
        float Rt2[9];
        m3tr(g_lockRrel, Rrt);
        m3mul(tkR, Rrt, Rt2);  // the game camera this cab implies (head coupling removed)
        tkOk = matAngle(Rt2, Rcb0) <
               0.035f;  // within 2 deg of the carried pose, else something is off: keep the carried pose
        if (tkOk) {
            memcpy(Rcb, Rt2, sizeof Rt2);
        }
        if (tkOk &&
            g_cabNowF != g_frame) {  // v0.10.1: the predicted cab for this frame (its rows are not uploaded yet)
            memcpy(g_cabNowR, tkR, sizeof g_cabNowR);
            for (std::size_t i = 0; i < 3; i++) {
                g_cabNowG[i] = -(tkR[i * 3] * pos[0] + tkR[i * 3 + 1] * pos[1] + tkR[i * 3 + 2] * pos[2]);
            }
            g_cabNowF = g_frame;
        }
        {
            static int nBad = 0;
            static unsigned long long lastBad = 0;
            if (!tkOk && nBad < 20 && g_frame - lastBad > 900) {
                nBad++;
                lastBad = g_frame;
                logf("cab lock: step prediction off by %.1f deg against the game camera; carried pose used",
                     matAngle(Rt2, Rcb0) * 57.2958f);
            }
        }
    }
}

// v0.9.81: the game camera carries the cab into this frame only as well as the head-coupling estimate removes the
// injected turn. The game smooths injected mouse movement, so while the head speeds up or slows down the estimate is a
// fraction of a degree off and the view wobbled (+-0.4 deg on fast head turns, vehicle standing still). While the cab
// itself hardly turns, the measured cab pose (last frame's parts; nothing to extrapolate then) is exact, so use it;
// blend back to the carried pose as the vehicle turns (there the measured pose steps unevenly, see "No prediction" in
// labFrame).
static void cabMeasuredBlend(int eye, bool jump, bool cfUsed, float (&Rcb)[9]) {
    static float wMeas = 0.0f;
    static unsigned long long wMeasF = ~0ull;
    if (eye == 0 && wMeasF != g_frame) {  // v0.9.84: once per frame (this runs for every camera block)
        wMeasF = g_frame;
        // v0.9.83: full weight up to 0.0012 rad/frame (~5 deg/s: a loader at idle jitters ~0.03 deg/frame and that
        // pulled the weight down to 0.67), none from 0.003 (~13 deg/s); only with a fresh measurement
        const float tgt = (g_cabDR >= 0.0f && g_refLost == 0) ? clampf((0.003f - g_cabDR) / 0.0018f, 0.0f, 1.0f) : 0.0f;
        wMeas += (tgt > wMeas ? 0.04f : 0.3f) *
                 (tgt - wMeas);  // back to the carried pose quickly when the vehicle starts turning
        g_lockDbgW = wMeas;
    }
    if (!jump && wMeas > 0.001f && !cfUsed) {
        float Rrt[9];
        float Rm[9];
        float qa[4];
        float qb[4];
        m3tr(g_lockRrel, Rrt);
        m3mul(g_refExt, Rrt, Rm);
        matToQuat(Rcb, qa);
        matToQuat(Rm, qb);
        if (qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3] < 0.0f) {
            for (int k = 0; k < 4; k++) {
                qb[k] = -qb[k];
            }
        }
        for (int k = 0; k < 4; k++) {
            qa[k] = (1.0f - wMeas) * qa[k] + wMeas * qb[k];
        }
        quatNormalize(qa);
        quatToMat(qa, Rcb);
    }
}

// v0.9.89: face the cab's forward: the cab part's horizontal axis closest to where the camera looks (the parts are
// boxes lined up with the vehicle), whatever the game camera's own heading in the cab was.
static void seatSnap(const float (&up)[3], const float (&z)[3], float (&Ro)[9]) {
    g_seatSnapReq = false;
    float bz[3] = {z[0], z[1], z[2]};
    float bd = -2.0f;
    for (int a = 0; a < 3; a++) {
        for (int sg = -1; sg <= 1; sg += 2) {
            float c[3] = {0, 0, 0};
            c[a] = static_cast<float>(sg);
            const float cu = c[0] * up[0] + c[1] * up[1] + c[2] * up[2];
            for (int k = 0; k < 3; k++) {
                c[k] -= cu * up[k];
            }
            const float cl = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
            if (cl < 0.5f) {
                continue;  // the up axis itself
            }
            for (int k = 0; k < 3; k++) {
                c[k] /= cl;
            }
            const float dd = c[0] * z[0] + c[1] * z[1] + c[2] * z[2];
            if (dd > bd) {
                bd = dd;
                memcpy(bz, c, sizeof bz);
            }
        }
    }
    const float nx[3] = {up[1] * bz[2] - up[2] * bz[1], up[2] * bz[0] - up[0] * bz[2], up[0] * bz[1] - up[1] * bz[0]};
    for (int k = 0; k < 3; k++) {
        Ro[k * 3 + 0] = nx[k];
        Ro[k * 3 + 1] = up[k];
        Ro[k * 3 + 2] = bz[k];
    }
    matToQuat(Ro, g_lockQoff);
    g_qoffHold = true;
    logf("seat snap: view faces the cab's forward (game camera was %.1f deg to the side of it)",
         std::acos(clampf(bd, -1.0f, 1.0f)) * 57.2958f);
}

// v0.9.86: the game's cockpit camera keeps whatever up/down tilt it had (mouse, last vehicle): 15-22 deg down against
// the cab after getting in, until you get out and in again. The headset adds its own pitch on top, so the cab looked
// tilted, and turning the head sideways turned that tilt into a roll the wrong way. Keep only the heading of the camera
// in the cab: forward levelled against the cab's up axis (the part axis closest to world up, so the view still tilts
// with the cab). v0.9.87: the cab's up axis is chosen once when the lock (re)starts and then kept. Choosing it every
// frame switched axes when the vehicle tilted past 30 deg, and the view jumped ~28 deg and back. Ro: the camera in the
// cab frame, levelled here.
static void cabLevelView(int eye, float (&Ro)[9]) {
    static float upC[3] = {0, 1, 0};
    static unsigned long long upF = 0;
    static unsigned upGen = 0;
    // v0.9.93: also when the cab reference part changed. Right after getting into the dozer the lock took a small part
    // (up = its y axis), lost it and 10 frames later took the main cab part (up = its z axis) with no 30-frame pause,
    // so the old part's up axis was kept and the view was levelled against a sideways axis: tilted 90 deg.
    if (g_frame > upF + 30 ||
        upGen != g_cabRefGen) {  // lock just started (or came back after a pause, or a new reference part)
        upGen = g_cabRefGen;
        const float *Rw = g_refPred.R;
        float u[3] = {Rw[3], Rw[4], Rw[5]};  // world up in the cab part frame (row 1 of world <- cab)
        int bk = 0;
        for (int k = 1; k < 3; k++) {
            if (std::fabs(u[k]) > std::fabs(u[bk])) {
                bk = k;
            }
        }
        if (std::fabs(u[bk]) > 0.866f) {
            const float sg = u[bk] > 0.0f ? 1.0f : -1.0f;
            u[0] = u[1] = u[2] = 0.0f;
            u[bk] = sg;
        }  // within 30 deg: the cab's own axis
        memcpy(upC, u, sizeof upC);
        logf("cab lock: cab up axis %s (%.2f %.2f %.2f in the cab part frame)",
             std::fabs(u[bk]) == 1.0f ? "taken from the cab" : "taken from the world (cab tilted at lock-in)", u[0],
             u[1], u[2]);
    }
    upF = g_frame;
    const float up[3] = {upC[0], upC[1], upC[2]};
    const float bz[3] = {Ro[2], Ro[5], Ro[8]};  // camera back axis in the cab frame
    const float d = bz[0] * up[0] + bz[1] * up[1] + bz[2] * up[2];
    float z[3] = {bz[0] - d * up[0], bz[1] - d * up[1], bz[2] - d * up[2]};
    const float zl = std::sqrt(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
    if (zl > 0.2f) {
        for (int k = 0; k < 3; k++) {
            z[k] /= zl;
        }
        const float x[3] = {up[1] * z[2] - up[2] * z[1], up[2] * z[0] - up[0] * z[2], up[0] * z[1] - up[1] * z[0]};
        for (int k = 0; k < 3; k++) {
            Ro[k * 3 + 0] = x[k];
            Ro[k * 3 + 1] = up[k];
            Ro[k * 3 + 2] = z[k];
        }
        if (g_seatSnapReq) {
            seatSnap(up, z, Ro);
        }
        if (eye == 0) {
            static int nLog = 0;
            static float lastTilt = 0.0f;
            const float tilt = std::asin(clampf(d, -1.0f, 1.0f)) * 57.2958f;
            if (std::fabs(tilt - lastTilt) > 3.0f && nLog < 30) {
                nLog++;
                lastTilt = tilt;
                logf("cab lock: game camera tilted %.1f deg in the cab; view kept level with the cab", tilt);
            }
        }
    }
}

// Cab rotation lock: view rotation = cab orientation * slow camera-in-cab average. The game camera (turned by the head
// coupling, only needed for culling) no longer decides what you see, so coupling errors and lag cannot turn the world.
static void cabRotationLock(int eye, const float (&Rcb)[9], float (&Vg)[3][3]) {
    float Ro[9];
    float Rb[9];
    quatToMat(g_lockQoff, Ro);
    m3mul(Rcb, g_lockRrel, g_refPred.R);  // the cab now
    if (g_cabLevel) {
        cabLevelView(eye, Ro);
    }
    m3mul(g_refPred.R, Ro, Rb);  // world <- camera
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            Vg[i][j] = Rb[j * 3 + i];
        }
    }
    if (eye == 0) {
        g_rotLockOn = true;
    }
}

// Cockpit position lock: hold the eye at the camera's slow-average spot in the cab (removes shake and sway).
static void cabPositionLock(int eye, const float *f, const float (&Vg)[3][3], const float (&Rcb0)[9],
                            const float (&tkD)[3], bool &tkOk, bool cfUsed, float (&dp)[3], float (&ev)[3]) {
    const float lam = static_cast<float>(g_posLock) * 0.01f;
    for (int j = 0; j < 3; j++) {
        dp[j] *= 1.0f - lam;  // the lock's spot already includes the swing-back
    }
    float dW[3];  // lock offset in world axes (it is kept in the game camera's axes)
    for (int i = 0; i < 3; i++) {
        dW[i] = Rcb0[i * 3 + 0] * g_lockD[0] + Rcb0[i * 3 + 1] * g_lockD[1] + Rcb0[i * 3 + 2] * g_lockD[2];
    }
    if (tkOk) {  // v0.9.84: the step-predicted eye, unless it is far (5 cm) from the carried one
        const float ex = tkD[0] - dW[0];
        const float ey = tkD[1] - dW[1];
        const float ez = tkD[2] - dW[2];
        if (ex * ex + ey * ey + ez * ez < 0.0025f) {
            memcpy(dW, tkD, sizeof dW);
        } else {
            tkOk = false;
        }
    }
    if (eye == 0) {
        g_lockDbgT = (tkOk ? 1.0f : 0.0f) + (g_tickNow ? 2.0f : 0.0f) + (cfUsed && tkOk ? 4.0f : 0.0f);
    }
    // v0.9.82: g_lockD is the eye spot as an offset from LAST frame's game camera. With head coupling the camera swings
    // in the cab (a few mm per frame), so the eye trailed it by a frame; the game moves its camera at 60 Hz, and on the
    // repeated frames (every 6th at 72 Hz) the trailing vanished: a 1.6 mm jump and 2.4 mm back, 12 times a second,
    // seen as judder of the cab (not of the far scenery). While the vehicle stands still, place the eye from the
    // measured cab instead (nothing to carry then).
    static float wPos = 0.0f;
    static unsigned long long wPosF = ~0ull;
    if (eye == 0 && wPosF != g_frame) {
        wPosF = g_frame;
        const float tgt = g_refLost == 0 ? clampf((0.4f - g_cabSpdE) / 0.3f, 0.0f, 1.0f) *
                                               clampf((0.2f - g_cabTurnE) / 0.12f, 0.0f, 1.0f)
                                         : 0.0f;  // v0.9.83: full up to 0.1 m/s and 0.08 rad/s
        wPos += (tgt > wPos ? 0.04f : 0.3f) * (tgt - wPos);
        g_lockDbgP = wPos;
    }
    if (wPos > 0.001f && !(cfUsed && tkOk)) {
        for (int i = 0; i < 3; i++) {
            const float eW = g_cabMeasT[i] + g_cabMeasR[i * 3 + 0] * g_lockO[0] + g_cabMeasR[i * 3 + 1] * g_lockO[1] +
                             g_cabMeasR[i * 3 + 2] * g_lockO[2];
            dW[i] = (1.0f - wPos) * dW[i] + wPos * (eW - f[64 + i]);
        }
    }
    for (int i = 0; i < 3; i++) {
        float acc = 0;
        for (int j = 0; j < 3; j++) {
            acc += Vg[i][j] * dW[j];
        }
        ev[i] += lam * acc;
    }
    if (eye == 0) {
        g_lockDbg[0] = g_camJump ? 2.0f : 1.0f;
        g_lockDbg[2] = lam * g_lockD[0];
        g_lockDbg[3] = lam * g_lockD[1];
        g_lockDbg[4] = lam * g_lockD[2];
    }
}
