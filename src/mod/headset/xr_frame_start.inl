// headset/xr_frame_start.inl - the headset pose at the start of a frame.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
static void updateGaze();

static void updateXrEyeData() {
    const vrxr::Eye &e0 = vrxr::eye(0);
    const vrxr::Eye &e1 = vrxr::eye(1);
    Lock const l;
    if (g_recenter || !g_haveRef) {
        const float d = e0.q[0] * e1.q[0] + e0.q[1] * e1.q[1] + e0.q[2] * e1.q[2] + e0.q[3] * e1.q[3];
        for (int k = 0; k < 4; k++) {
            g_qref[k] = e0.q[k] + (d >= 0 ? e1.q[k] : -e1.q[k]);
        }
        quatNormalize(g_qref);
        for (int k = 0; k < 3; k++) {
            g_pref[k] = 0.5f * (e0.p[k] + e1.p[k]);
        }
        g_haveRef = true;
        g_recenter = false;
        logf("xr: recentered (head at %.2f %.2f %.2f)", g_pref[0], g_pref[1], g_pref[2]);
    }
    const float qc[4] = {-g_qref[0], -g_qref[1], -g_qref[2], g_qref[3]};
    float Rc[9];
    quatToMat(qc, Rc);
    for (int i = 0; i < 2; i++) {
        const vrxr::Eye &e = vrxr::eye(i);
        float qd[4];
        quatMul(qc, e.q, qd);
        quatToMat(qd, g_xe[i].Q);
        const float rel[3] = {e.p[0] - g_pref[0], e.p[1] - g_pref[1], e.p[2] - g_pref[2]};
        for (int r = 0; r < 3; r++) {
            g_xe[i].ev[r] = (Rc[r * 3 + 0] * rel[0] + Rc[r * 3 + 1] * rel[1] + Rc[r * 3 + 2] * rel[2]) * g_xrScale;
        }
        {
            static float lastFov[2][4] = {};
            const float cur[4] = {e.tanL, e.tanR, e.tanU, e.tanD};
            bool ch = false;
            for (int k = 0; k < 4; k++) {
                if (std::fabs(cur[k] - lastFov[i][k]) > 0.002f) {
                    ch = true;
                }
            }
            if (ch) {
                memcpy(lastFov[i], cur, sizeof cur);
                logf("headset FOV eye %d: left %.1f right %.1f up %.1f down %.1f deg (horizontal %.1f, vertical %.1f)",
                     i, std::atan(-e.tanL) * 57.29578f, std::atan(e.tanR) * 57.29578f, std::atan(e.tanU) * 57.29578f,
                     std::atan(-e.tanD) * 57.29578f, (std::atan(-e.tanL) + std::atan(e.tanR)) * 57.29578f,
                     (std::atan(e.tanU) + std::atan(-e.tanD)) * 57.29578f);
            }
        }
        const EyeFrustum fr = eyeFrustum(e.tanL, e.tanR, e.tanU, e.tanD);
        g_xe[i].tanH = fr.tanH;
        g_xe[i].tanV = fr.tanV;
        g_xe[i].tL = fr.tL;
        g_xe[i].tR = fr.tR;
        g_xe[i].tU = fr.tU;
        g_xe[i].tD = fr.tD;
    }
    {  // eye geometry for diagnosing double vision: separation, cant (angle between the eyes' view directions), per-eye
       // pose
        static float lastIpd = -1.0f;
        static float lastCant = -1.0f;
        static unsigned n = 0;
        const float dx = e1.p[0] - e0.p[0];
        const float dy = e1.p[1] - e0.p[1];
        const float dz = e1.p[2] - e0.p[2];
        const float ipd = std::sqrt(dx * dx + dy * dy + dz * dz) * 1000.0f;
        float dd = std::fabs(e0.q[0] * e1.q[0] + e0.q[1] * e1.q[1] + e0.q[2] * e1.q[2] + e0.q[3] * e1.q[3]);
        if (dd > 1.0f) {
            dd = 1.0f;
        }
        const float cant = 2.0f * std::acos(dd) * 57.29578f;  // total rotation between the two eye orientations
        // each eye's forward vector (-z of its pose) -> yaw / pitch in degrees in the OpenXR LOCAL frame
        float yaw[2];
        float pit[2];
        for (int i = 0; i < 2; i++) {
            const vrxr::Eye &e = vrxr::eye(i);
            const float x = -2.0f * (e.q[0] * e.q[2] + e.q[3] * e.q[1]);
            const float y = -2.0f * (e.q[1] * e.q[2] - e.q[3] * e.q[0]);
            const float z = -(1.0f - 2.0f * (e.q[0] * e.q[0] + e.q[1] * e.q[1]));
            yaw[i] = std::atan2(x, -z) * 57.29578f;
            pit[i] = std::atan2(y, std::sqrt(x * x + z * z)) * 57.29578f;
        }
        if (n == 0 || std::fabs(ipd - lastIpd) > 0.5f || std::fabs(cant - lastCant) > 0.3f || (n % 1800) == 0) {
            logf(
                "eyes: separation %.1f mm, angle between the eyes %.2f deg | left pos %.3f %.3f %.3f yaw %+.2f pitch %+.2f | right pos %.3f %.3f %.3f yaw %+.2f pitch %+.2f | game IPD preview %.1f mm, world scale %.2f",
                ipd, cant, e0.p[0], e0.p[1], e0.p[2], yaw[0], pit[0], e1.p[0], e1.p[1], e1.p[2], yaw[1], pit[1],
                g_ipd * 1000.0f, g_xrScale);
            lastIpd = ipd;
            lastCant = cant;
        }
        n++;
    }
    updateGaze();
    labFrame();
    coupleStep();
    memset(
        g_lockDbg, 0,
        sizeof g_lockDbg);  // the trace above shows last frame's values; this frame's are filled in by the camera patch
    for (int a = 0; a < 2;
         a++) {  // rotation as applied by the game at this frame's camera block (it lags the injection by ~2 frames)
        histPush(g_cplHist[a], g_cplI[a]);
        g_cplIa[a] = histAt(g_cplHist[a], g_cplLag);
    }
}

static void clockFrame();

static void xrFrameStart() {
    g_xrFrameValid = vrxr::beginFrame();
    clockFrame();
    if (g_xrFrameValid) {
        updateXrEyeData();
    }
    controllersStep();
}

static void placeInHeadFrame(float x, float y, float z, float out[3]) {  // recentered head frame -> OpenXR LOCAL
    float R[9];
    quatToMat(g_qref, R);
    for (std::size_t i = 0; i < 3; i++) {
        out[i] = g_pref[i] + R[3 * i] * x + R[3 * i + 1] * y + R[3 * i + 2] * z;
    }
}
