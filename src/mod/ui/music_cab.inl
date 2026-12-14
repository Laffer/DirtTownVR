// ui/music_cab.inl - the music card placed in the cab.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------------------------------------------------------
// v0.10.0: the music player in the cab. A world point P is drawn by the game for eye e at view-space Ve * (P - camera -
// off[e]); the game's view axes are OpenXR's (x right, y up, -z ahead) and one game unit is 1 / world scale metres, so
// the same point in the headset's space is eyeP + rot(eyeQ) * that / scale. Cab points are kept relative to the game
// camera (cab part offset + cab rotation, both measured by the cockpit lock), so they need no world position and do not
// lag while the vehicle drives.
// ---------------------------------------------------------------------------------------------------------------------------
static int musViewEye() {  // the eye whose view was built most recently (this or the last frame)
    int best = -1;
    for (int e = 0; e < 2; e++) {
        if (g_vwFrame[e] != ~0ull && g_frame - g_vwFrame[e] <= 2 && (best < 0 || g_vwFrame[e] > g_vwFrame[best])) {
            best = e;
        }
    }
    return best;
}

static bool musCabOk() {
    return g_inVeh && g_refTrkOk && g_refLost <= 8 && !g_flat;
}

static int musCabSlot() {  // which saved spot: the vehicle chosen by hand or detected; "other" once detection had 4 s
    if (!g_inVeh) {
        return -1;
    }
    const int v = g_vehSel > 0 ? g_vehSel - 1 : g_vehDet;
    if (v >= 0 && v < kVehN) {
        return v;
    }
    if ((g_vehEnterT != 0u) && GetTickCount64() - g_vehEnterT > 4000) {
        return kVehN;
    }
    return -1;
}

// The cab for the frame being rendered: this frame's part rows, else the cockpit lock's prediction, else the last
// measurement (v0.10.0 always used the last measurement: one frame old, and the game camera swings about its pivot as
// the head turns, so the card shook against the cab).
static void musCab(float R[9], float G[3]) {
    if (g_cabNowF != ~0ull && g_frame - g_cabNowF <= 1) {
        memcpy(R, g_cabNowR, 36);
        memcpy(G, g_cabNowG, 12);
    } else {
        memcpy(R, g_refTrk.R, 36);
        memcpy(G, g_refTrk.t, 12);
    }
}

static void camRelToXr(int e, const float Pr[3], float X[3]) {  // camera-relative world point -> headset LOCAL
    float d[3];
    float v[3];
    float Rq[9];
    for (int i = 0; i < 3; i++) {
        d[i] = Pr[i] - g_vwOff[e][i];
    }
    for (std::size_t i = 0; i < 3; i++) {
        v[i] = (g_vwVe[e][i * 3] * d[0] + g_vwVe[e][i * 3 + 1] * d[1] + g_vwVe[e][i * 3 + 2] * d[2]) / g_xrScale;
    }
    quatToMat(g_vwEyeQ[e], Rq);
    for (std::size_t i = 0; i < 3; i++) {
        X[i] = g_vwEyeP[e][i] + Rq[i * 3] * v[0] + Rq[i * 3 + 1] * v[1] + Rq[i * 3 + 2] * v[2];
    }
}

static void xrToCamRel(int e, const float X[3], float Pr[3]) {  // headset LOCAL -> camera-relative world point
    float d[3];
    float v[3];
    float Rq[9];
    quatToMat(g_vwEyeQ[e], Rq);
    for (int i = 0; i < 3; i++) {
        d[i] = X[i] - g_vwEyeP[e][i];
    }
    for (int i = 0; i < 3; i++) {
        v[i] = (Rq[i] * d[0] + Rq[3 + i] * d[1] + Rq[6 + i] * d[2]) * g_xrScale;
    }
    for (int i = 0; i < 3; i++) {
        Pr[i] = g_vwOff[e][i] + g_vwVe[e][i] * v[0] + g_vwVe[e][3 + i] * v[1] + g_vwVe[e][6 + i] * v[2];
    }
}

static void worldRotToXr(int e, const float Rw[9], float Rx[9]) {  // Rx = rot(eyeQ) * Ve * Rw
    float Rq[9];
    float t[9];
    quatToMat(g_vwEyeQ[e], Rq);
    m3mul(g_vwVe[e], Rw, t);
    m3mul(Rq, t, Rx);
}

static void xrRotToWorld(int e, const float Rx[9], float Rw[9]) {  // Rw = Ve^T * rot(eyeQ)^T * Rx
    float Rq[9];
    float Rqt[9];
    float Vt[9];
    float t[9];
    quatToMat(g_vwEyeQ[e], Rq);
    m3tr(Rq, Rqt);
    m3tr(g_vwVe[e], Vt);
    m3mul(Rqt, Rx, t);
    m3mul(Vt, t, Rw);
}

// v0.10.2: the cab's own parts near the camera (rows turned with the cab, within 2 m), as positions in the cab's axes
// from the game camera. A cab model always has the same parts in the same places, so this list recognises it.
static void musCabPoints(const float Rc[9], std::vector<float> &out) {
    out.clear();

    struct P {
        float d, p[3];
    };

    std::vector<P> v;
    for (int b = 0; b < g_pbN; b++) {
        const PartBuf &pb = g_pb[b];
        if (pb.frame + 1 < g_frame) {
            continue;
        }
        const size_t n = pb.rows.size() / 24;
        for (size_t i = 0; i < n; i++) {
            const float *r = &pb.rows[i * 24];
            const float d = std::sqrt(r[3] * r[3] + r[7] * r[7] + r[11] * r[11]);
            if (d > 2.0f) {
                continue;
            }
            float l[3];
            float Rr[9];
            for (int j = 0; j < 3; j++) {
                l[j] = std::sqrt(r[j] * r[j] + r[4 + j] * r[4 + j] + r[8 + j] * r[8 + j]);
            }
            if (l[0] < 0.05f || l[1] < 0.05f || l[2] < 0.05f) {
                continue;  // unused row
            }
            for (int i2 = 0; i2 < 3; i2++) {
                for (int j = 0; j < 3; j++) {
                    Rr[i2 * 3 + j] = r[4 * i2 + j] / l[j];
                }
            }
            if (matAngle(Rr, Rc) > 0.05f) {
                continue;  // turns against the cab (levers, wheels, the excavator's tracks)
            }
            P q{};
            q.d = d;
            const float t[3] = {r[3], r[7], r[11]};
            for (int k = 0; k < 3; k++) {
                q.p[k] = Rc[k] * t[0] + Rc[3 + k] * t[1] + Rc[6 + k] * t[2];
            }
            bool dup = false;  // the game draws some parts as several rows at one place
            for (const P &o : v) {
                if (std::fabs(o.p[0] - q.p[0]) + std::fabs(o.p[1] - q.p[1]) + std::fabs(o.p[2] - q.p[2]) < 0.005f) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                v.push_back(q);
            }
        }
    }
    std::sort(v.begin(), v.end(), [](const P &a, const P &b) { return a.d < b.d; });
    for (size_t i = 0; i < v.size() && i < 48; i++) {
        for (int k = 0; k < 3; k++) {
            out.push_back(v[i].p[k]);
        }
    }
}

// How many saved parts the current ones match (within 2 cm) after the best shift T (the camera's place in the cab
// varies a little).
static int musAlign(const std::vector<float> &sv, const std::vector<float> &cu, float T[3]) {
    const int ns = static_cast<int>(sv.size()) / 3;
    const int nc = static_cast<int>(cu.size()) / 3;
    int best = 0;
    T[0] = T[1] = T[2] = 0.0f;
    const float tol2 = 0.02f * 0.02f;
    auto const count = [&](const float t[3], float *sum) {
        int n = 0;
        for (int k = 0; k < ns; k++) {
            for (int m = 0; m < nc; m++) {
                const float dx = sv[static_cast<std::size_t>(k) * 3] + t[0] - cu[static_cast<std::size_t>(m) * 3];
                const float dy =
                    sv[static_cast<std::size_t>(k) * 3 + 1] + t[1] - cu[static_cast<std::size_t>(m) * 3 + 1];
                const float dz = sv[k * 3 + 2] + t[2] - cu[m * 3 + 2];
                if (dx * dx + dy * dy + dz * dz < tol2) {
                    n++;
                    if (sum) {
                        sum[0] += cu[static_cast<std::size_t>(m) * 3] - sv[static_cast<std::size_t>(k) * 3];
                        sum[1] += cu[m * 3 + 1] - sv[k * 3 + 1];
                        sum[2] += cu[m * 3 + 2] - sv[k * 3 + 2];
                    }
                    break;
                }
            }
        }
        return n;
    };
    for (int a = 0; a < ns && a < 10; a++) {
        for (int b = 0; b < nc; b++) {
            const float t[3] = {cu[static_cast<std::size_t>(b) * 3] - sv[static_cast<std::size_t>(a) * 3],
                                cu[static_cast<std::size_t>(b) * 3 + 1] - sv[static_cast<std::size_t>(a) * 3 + 1],
                                cu[static_cast<std::size_t>(b) * 3 + 2] - sv[static_cast<std::size_t>(a) * 3 + 2]};
            if (t[0] * t[0] + t[1] * t[1] + t[2] * t[2] > 0.36f) {
                continue;  // the camera does not move 60 cm in a cab
            }
            const int n = count(t, nullptr);
            if (n > best) {
                best = n;
                memcpy(T, t, sizeof t);
            }
        }
    }
    if (best > 0) {  // refine: the mean shift of the matched parts
        float sum[3] = {0, 0, 0};
        const int n = count(T, sum);
        if (n > 0) {
            for (int k = 0; k < 3; k++) {
                T[k] = sum[k] / static_cast<float>(n);
            }
        }
    }
    return best;
}

// v0.10.1: the cab parts (the game's part rows: stretched boxes with a colour) nearest the placed spot, for finding the
// vehicles' own radios: offset from the spot and the box axes in the cab's axes (x y z, metres; axis length = box
// size), and the row's other 12 values (colour and material data).
static void musLogNearParts(const float Pr[3], const float Rc[9]) {
    struct NP {
        float d;
        int b, r;
    };

    std::vector<NP> np;
    for (int b = 0; b < g_pbN; b++) {
        const PartBuf &pb = g_pb[b];
        if (pb.frame + 2 < g_frame) {
            continue;
        }
        const size_t n = pb.rows.size() / 24;
        for (size_t i = 0; i < n; i++) {
            const float *r = &pb.rows[i * 24];
            const float dx = r[3] - Pr[0];
            const float dy = r[7] - Pr[1];
            const float dz = r[11] - Pr[2];
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d < 0.8f && (r[0] * r[0] + r[4] * r[4] + r[8] * r[8]) > 0.01f) {
                np.push_back({d, b, static_cast<int>(i)});  // unused rows are all zero
            }
        }
    }
    std::sort(np.begin(), np.end(), [](const NP &a, const NP &b) { return a.d < b.d; });
    logf("music: cab parts near the placed spot (%zu within 0.8 m; offsets and box axes in cab axes, m):", np.size());
    for (size_t k = 0; k < np.size() && k < 14; k++) {
        const float *r = &g_pb[np[k].b].rows[static_cast<size_t>(np[k].r) * 24];
        float o[3];
        float ax[3][3];
        const float t[3] = {r[3] - Pr[0], r[7] - Pr[1], r[11] - Pr[2]};
        for (int i = 0; i < 3; i++) {
            o[i] = Rc[i] * t[0] + Rc[3 + i] * t[1] + Rc[6 + i] * t[2];
        }
        for (int j = 0; j < 3; j++) {  // box axis j (column j of the row's 3x3) in cab axes
            const float c[3] = {r[j], r[4 + j], r[8 + j]};
            for (int i = 0; i < 3; i++) {
                ax[j][i] = Rc[i] * c[0] + Rc[3 + i] * c[1] + Rc[6 + i] * c[2];
            }
        }
        logf(
            "  part %d/%d at %.3f m: offset %+.3f %+.3f %+.3f | axes (%+.3f %+.3f %+.3f) (%+.3f %+.3f %+.3f) (%+.3f %+.3f %+.3f) | data %.3g %.3g %.3g %.3g %.3g %.3g %.3g %.3g %.3g %.3g %.3g %.3g",
            np[k].b + 1, np[k].r, np[k].d, o[0], o[1], o[2], ax[0][0], ax[0][1], ax[0][2], ax[1][0], ax[1][1], ax[1][2],
            ax[2][0], ax[2][1], ax[2][2], r[12], r[13], r[14], r[15], r[16], r[17], r[18], r[19], r[20], r[21], r[22],
            r[23]);
    }
}

// The card in front of the eyes while placing: g_musPlaceD ahead along the view, upright, facing you.
static void musHeadCard(float X[3], float Rx[9]) {
    const vrxr::Eye &a = vrxr::eye(0);
    const vrxr::Eye &b = vrxr::eye(1);
    float q[4];
    float R[9];
    const float dd = a.q[0] * b.q[0] + a.q[1] * b.q[1] + a.q[2] * b.q[2] + a.q[3] * b.q[3];
    for (int k = 0; k < 4; k++) {
        q[k] = a.q[k] + (dd >= 0 ? b.q[k] : -b.q[k]);
    }
    quatNormalize(q);
    quatToMat(q, R);
    const float fwd[3] = {-R[2], -R[5], -R[8]};
    for (int i = 0; i < 3; i++) {
        X[i] = 0.5f * (a.p[i] + b.p[i]) + g_musPlaceD * fwd[i];
    }
    float const z[3] = {-fwd[0], -fwd[1], -fwd[2]};
    float x[3] = {z[2], 0.0f, -z[0]};  // x = up cross z (up = LOCAL y)
    float l = std::sqrt(x[0] * x[0] + x[2] * x[2]);
    if (l < 1e-3f) {
        x[0] = R[0];
        x[1] = R[3];
        x[2] = R[6];
        l = 1.0f;
    }  // looking straight up / down: keep the head's right
    for (int i = 0; i < 3; i++) {
        x[i] /= l;
    }
    const float y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]};
    for (std::size_t i = 0; i < 3; i++) {
        Rx[i * 3] = x[i];
        Rx[i * 3 + 1] = y[i];
        Rx[i * 3 + 2] = z[i];
    }
}

static void musicPlaceStart() {
    if (!g_xrOk || g_flat) {
        return;
    }
    const int slot = 0;
    if (!musCabOk() || musViewEye() < 0) {
        logf(
            "music: place in cab: not in a vehicle cab (or the cab is not tracked: cockpit view and position lock on)");
        g_panelDirty = true;
        return;
    }
    musicEnsure();
    g_musPlaceSlot = slot;
    g_musPlaceUntil = GetTickCount64() + 3000;
    if (g_panelOpen) {
        g_panelOpen = false;
        saveSettings();
    }
    logf("music: placing the player in this cab (%s): look at the spot, 3 s",
         g_musSpotCur >= 0 ? "moves its saved spot" : "new cab");
}

// Where the card goes this frame. Returns 0 = no special place, 1 = placing (follows the view), 2 = in the cab.
static int musCardPose(float X[3], float q[4], float &w) {
    static float lastX[3];
    static float lastR[9];
    static bool haveLast = false;
    const ULONGLONG now = GetTickCount64();
    if (g_musPlaceSlot >= 0) {
        if (now < g_musPlaceUntil && musCabOk()) {
            float Rx[9];
            musHeadCard(X, Rx);
            matToQuat(Rx, q);
            memcpy(lastX, X, sizeof lastX);
            memcpy(lastR, Rx, sizeof lastR);
            haveLast = true;
            g_musPlaceSec = static_cast<int>((g_musPlaceUntil - now + 999) / 1000);
            w = g_musCabW;
            return 1;
        }
        // time is up: keep the spot, in the cab's axes relative to the game camera
        const int e = musViewEye();
        const int slot = g_musPlaceSlot;
        g_musPlaceSlot = -1;
        g_musPlaceSec = 0;
        if (haveLast && e >= 0 && musCabOk()) {
            float Pr[3];
            float Rw[9];
            float Rct[9];
            float Rl[9];
            xrToCamRel(e, lastX, Pr);
            xrRotToWorld(e, lastR, Rw);
            float Rc[9];
            float Gc[3];
            musCab(Rc, Gc);
            m3tr(Rc, Rct);
            (void)slot;
            MusSpot sp;
            sp.W = g_musCabW;
            for (std::size_t i = 0; i < 3; i++) {
                sp.A[i] = Rct[i * 3] * Pr[0] + Rct[i * 3 + 1] * Pr[1] + Rct[i * 3 + 2] * Pr[2];
            }
            m3mul(Rct, Rw, Rl);
            matToQuat(Rl, sp.Q);
            quatNormalize(sp.Q);
            musCabPoints(Rc, sp.pts);
            musLogNearParts(Pr, Rc);
            if (sp.pts.size() < 18) {
                logf("music: place in cab: only %zu cab parts seen, nothing saved", sp.pts.size() / 3);
            } else {
                const bool known = g_musSpotCur >= 0 && g_musSpotCur < static_cast<int>(g_musSpots.size());
                if (known) {
                    g_musSpots[g_musSpotCur] = sp;
                } else if (g_musSpots.size() < 32) {
                    g_musSpots.push_back(sp);
                    g_musSpotCur = static_cast<int>(g_musSpots.size()) - 1;
                } else {
                    g_musSpots.back() = sp;
                    g_musSpotCur = static_cast<int>(g_musSpots.size()) - 1;
                }
                g_musMatchNeed = true;
                logf(
                    "music: player placed in cab %d (%s, HUD says %s) at %.2f %.2f %.2f (camera relative, cab axes), recognised by %zu cab parts",
                    g_musSpotCur + 1, known ? "moved" : "new",
                    musCabSlot() < 0 ? "-" : (musCabSlot() < kVehN ? kVehName[musCabSlot()] : "other"), sp.A[0],
                    sp.A[1], sp.A[2], sp.pts.size() / 3);
                saveSettings();
                musicShow();
            }
        } else {
            logf("music: place in cab: the cab was lost while placing, nothing saved");
        }
        haveLast = false;
        g_panelDirty = true;
    }
    if (!g_inVeh) {
        g_musSpotCur = -1;
        g_musMatchNeed = true;
    }  // recognise the cab again on getting in
    const int e = musViewEye();
    if (!musCabOk() || e < 0) {
        return 0;
    }
    float Rc[9];
    float Gc[3];
    musCab(Rc, Gc);
    // Which saved cab this is (by its parts), and the spot as an offset from the cab reference part: then it follows
    // the cab exactly, camera wobble included. Done on getting in, when the reference part changes, and every 2 s while
    // none matches.
    static unsigned gen = ~0u;
    static float Apart[3];
    static ULONGLONG nextTry = 0;
    if (g_musMatchNeed || gen != g_cabRefGen || (g_musSpotCur < 0 && now >= nextTry)) {
        g_musMatchNeed = false;
        gen = g_cabRefGen;
        nextTry = now + 2000;
        std::vector<float> cur;
        musCabPoints(Rc, cur);
        int best = -1;
        int bestN = 0;
        float bestT[3] = {0, 0, 0};
        for (int k = 0; k < static_cast<int>(g_musSpots.size()); k++) {
            float T[3];
            const int n = musAlign(g_musSpots[k].pts, cur, T);
            const int need =
                (std::max)(6, static_cast<int>(
                                  0.4f * static_cast<float>((std::min)(g_musSpots[k].pts.size(), cur.size())) / 3.0f));
            if (n >= need && n > bestN) {
                best = k;
                bestN = n;
                memcpy(bestT, T, sizeof T);
            }
        }
        if (best != g_musSpotCur) {
            logf("music: cab %s (%d of %zu parts match)",
                 best >= 0 ? (std::string("recognised: cab ") + std::to_string(best + 1)).c_str() : "not recognised",
                 bestN, cur.size() / 3);
        }
        g_musSpotCur = best;
        if (best >= 0) {
            for (int i = 0; i < 3; i++) {
                Apart[i] = g_musSpots[best].A[i] + bestT[i] - (Rc[i] * Gc[0] + Rc[3 + i] * Gc[1] + Rc[6 + i] * Gc[2]);
            }
        }
    }
    if (g_musCab == 0 || g_musSpotCur < 0 || g_musSpotCur >= static_cast<int>(g_musSpots.size())) {
        return 0;
    }
    const int slot = g_musSpotCur;
    float Pr[3];
    float Rl[9];
    float Rw[9];
    float Rx[9];
    for (std::size_t i = 0; i < 3; i++) {
        Pr[i] = Gc[i] + Rc[i * 3] * Apart[0] + Rc[i * 3 + 1] * Apart[1] + Rc[i * 3 + 2] * Apart[2];
    }
    if (Pr[0] * Pr[0] + Pr[1] * Pr[1] + Pr[2] * Pr[2] > 9.0f * g_xrScale * g_xrScale) {
        return 0;  // over 3 m from the camera: not the cockpit view
    }
    camRelToXr(e, Pr, X);
    quatToMat(g_musSpots[slot].Q, Rl);
    m3mul(Rc, Rl, Rw);
    worldRotToXr(e, Rw, Rx);
    matToQuat(Rx, q);
    quatNormalize(q);
    w = g_musSpots[slot].W;
    return 2;
}
