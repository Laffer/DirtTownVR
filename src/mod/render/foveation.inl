// render/foveation.inl - eye gaze and foveated rendering.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// Gaze (OpenXR LOCAL space) -> position in each eye's image, smoothed. Also the gaze relative to the head, for the menu
// and the log.
static void updateGaze() {
    float d[3];
    if (!vrxr::gazeDir(d)) {
        return;
    }
    const vrxr::Eye &e0 = vrxr::eye(0);
    const vrxr::Eye &e1 = vrxr::eye(1);
    float qh[4];
    const float dt4 = e0.q[0] * e1.q[0] + e0.q[1] * e1.q[1] + e0.q[2] * e1.q[2] + e0.q[3] * e1.q[3];
    for (int k = 0; k < 4; k++) {
        qh[k] = e0.q[k] + (dt4 >= 0 ? e1.q[k] : -e1.q[k]);
    }
    quatNormalize(qh);
    float Rh[9];
    quatToMat(qh, Rh);
    float dh[3];
    for (int i = 0; i < 3; i++) {
        dh[i] = Rh[0 * 3 + i] * d[0] + Rh[1 * 3 + i] * d[1] + Rh[2 * 3 + i] * d[2];  // into the head frame
    }
    bool flipped = false;
    if (dh[2] > 0.0f) {
        dh[2] = -dh[2];
        flipped = true;
    }  // looking "behind the head" cannot be real: this runtime reports the gaze with its forward axis reversed
       // (left/right stay as they are)
    if (flipped != g_gazeFlipped) {
        g_gazeFlipped = flipped;
        logf("gaze: %s",
             flipped
                 ? "the runtime's gaze points behind the head, so its forward axis is reversed (left/right unchanged)"
                 : "gaze direction is in front of the head again, no correction");
    }
    g_gazeHeadYaw = std::atan2(dh[0], -dh[2]) * 57.29578f;
    g_gazeHeadPitch = std::atan2(dh[1], std::sqrt(dh[0] * dh[0] + dh[2] * dh[2])) * 57.29578f;
    float dl[3];
    for (int i = 0; i < 3; i++) {
        dl[i] = Rh[i * 3 + 0] * dh[0] + Rh[i * 3 + 1] * dh[1] + Rh[i * 3 + 2] * dh[2];  // back to LOCAL
    }
    const ULONGLONG now = GetTickCount64();
    const float dt = (g_gazeT != 0u) ? static_cast<float>(now - g_gazeT) * 0.001f : 1.0f;
    const float al = 1.0f - std::exp(-dt / 0.035f);  // light smoothing of the eye tracker's jitter
    bool any = false;
    for (int i = 0; i < 2; i++) {
        const vrxr::Eye &e = vrxr::eye(i);
        float Re[9];
        float de[3];
        quatToMat(e.q, Re);
        for (int k = 0; k < 3; k++) {
            de[k] = Re[0 * 3 + k] * dl[0] + Re[1 * 3 + k] * dl[1] + Re[2 * 3 + k] * dl[2];
        }
        if (de[2] > -0.05f) {
            continue;
        }
        float a;
        float c;
        float sx;
        float sy;
        frustumParams(i, a, c, sx, sy);
        const float u = de[0] / -de[2];
        const float v = de[1] / -de[2];
        const float gx = clampf((a * u + sx + 1.0f) * 0.5f, -0.3f, 1.3f);
        const float gy = clampf((1.0f - (c * v + sy)) * 0.5f, -0.3f, 1.3f);
        if ((g_gazeT != 0u) && g_gazeHave) {
            g_gazeImg[i][0] += al * (gx - g_gazeImg[i][0]);
            g_gazeImg[i][1] += al * (gy - g_gazeImg[i][1]);
        } else {
            g_gazeImg[i][0] = gx;
            g_gazeImg[i][1] = gy;
        }
        any = true;
    }
    if (any) {
        g_gazeT = now;
        g_gazeHave = true;
    }
}

// Build / update / drop the per-eye shading-rate images to match the settings (once per game frame, outside the lock).
static void vrsUpdate() {
    if (g_fovMode == 0 || !g_xrOk || !g_eyeTex[0] || !g_vrsSet) {
        if (g_vrsBuilt || vrxr::vrsImage(0) || vrxr::vrsImage(1)) {
            const bool was = g_vrsBuilt;
            g_vrsBuilt = false;
            vrxr::vrsRelease();
            g_vrsKeyE[0] = g_vrsKeyE[1] = 0;
            g_vrsTracking = false;
            if (was) {
                logf("foveation: off");
            }
        }
        return;
    }
    if (g_vrsTier < 0) {
        g_vrsTier = vrxr::vrsSupport(&g_vrsTileW, &g_vrsTileH, &g_vrsAdd);
        logf("foveation: GPU variable rate shading tier %d (tile %dx%d, 4x4 rates %s)", g_vrsTier, g_vrsTileW,
             g_vrsTileH, (g_vrsAdd != 0) ? "yes" : "no");
        if (g_vrsTier < 2) {
            logf("foveation: this GPU / driver does not offer VRS tier 2, so foveation stays off");
        }
    }
    if (g_vrsTier < 2) {
        return;
    }
    const ULONGLONG now = GetTickCount64();
    const bool tracking = g_fovMode == 2 && g_gazeHave && now - g_gazeT < 400;
    if (tracking != g_vrsTracking) {
        g_vrsTracking = tracking;
        if (g_fovMode == 2) {
            logf("foveation: %s", tracking ? "following your eyes" : "no gaze data, using the fixed centre");
        }
    }
    // D3D12_SHADING_RATE: 0 = 1x1, 4 = 2x1, 5 = 2x2, 9 = 4x2, 10 = 4x4
    static const int midR[3] = {4, 5, 5};
    for (int eye = 0; eye < 2; eye++) {
        float a;
        float c;
        float sx;
        float sy;
        frustumParams(eye, a, c, sx, sy);
        float cx = (sx + 1.0f) * 0.5f + static_cast<float>(g_fovX) / 200.0f;
        float cy = (1.0f - sy) * 0.5f + static_cast<float>(g_fovY) / 200.0f;  // optical axis + offset
        if (tracking) {
            cx = g_gazeImg[eye][0];
            cy = g_gazeImg[eye][1];
        }
        unsigned long long k = 1469598103934665603ull;
        const long long parts[8] = {static_cast<long long>(g_eyeW),
                                    static_cast<long long>(g_eyeH),
                                    g_fovInner,
                                    g_fovOuter,
                                    g_fovStrength,
                                    static_cast<long long>(std::lround(cx * 128.0f)),
                                    static_cast<long long>(std::lround(cy * 128.0f)),
                                    g_vrsAdd};
        for (long long const v : parts) {
            k ^= static_cast<unsigned long long>(v) + 0x9e3779b97f4a7c15ull;
            k *= 1099511628211ull;
        }
        g_vrsCx[eye] = std::round(cx * 128.0f) / 128.0f;
        g_vrsCy[eye] = std::round(cy * 128.0f) / 128.0f;
        const long long key = static_cast<long long>(k | 1ull);
        if (key == g_vrsKeyE[eye]) {
            continue;  // unchanged (or a failed build for these settings: do not retry every frame)
        }
        g_vrsKeyE[eye] = key;
        vrxr::VrsParams vp;
        vp.w = g_eyeW;
        vp.h = g_eyeH;
        vp.cx = std::round(cx * 128.0f) / 128.0f;
        vp.cy = std::round(cy * 128.0f) / 128.0f;
        vp.inner = static_cast<float>(g_fovInner) / 100.0f;
        vp.outer = static_cast<float>(g_fovOuter) / 100.0f;
        vp.midRate = midR[g_fovStrength];
        vp.outRate = g_fovStrength == 0 ? 5 : ((g_vrsAdd != 0) ? (g_fovStrength == 1 ? 9 : 10) : 5);
        g_vrsMidRate = vp.midRate;
        g_vrsOutRate = vp.outRate;
        const bool had = g_vrsBuilt;
        void const *img = vrxr::vrsBuild(eye, vp);
        if (eye == 1 || !had) {
            g_vrsBuilt = img != nullptr || (g_vrsBuilt && vrxr::vrsImage(0) != nullptr);
        }
        if (!had) {
            logf("foveation: %s (%s, strength %d, sharp %d %%, blend to %d %%)", img ? "ON" : "image build failed",
                 g_fovMode == 2 ? "tracked" : "fixed", g_fovStrength, g_fovInner, g_fovOuter);
        }
    }
    g_vrsBuilt = vrxr::vrsImage(0) != nullptr && vrxr::vrsImage(1) != nullptr;
}
