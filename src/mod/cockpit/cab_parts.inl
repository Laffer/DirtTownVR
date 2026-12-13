// cockpit/cab_parts.inl - cockpit lock: tracking the cab from its known parts (cabTrack).
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.

// A cab pose estimate from one visible member part: orientation (quaternion and matrix) and cab origin g; m = the
// member, i = the candidate draw of this frame.
struct CabEst {
    float q[4], g[3], R[9];
    int m, i;
};

// Two estimates agree within ka radians and kd metres.
static bool cabAgree(const CabEst &x, const CabEst &y, float ka, float kd) {
    const float d = std::fabs(x.q[0] * y.q[0] + x.q[1] * y.q[1] + x.q[2] * y.q[2] + x.q[3] * y.q[3]);
    const float ang = 2.0f * std::acos(d > 1.0f ? 1.0f : d);
    const float dx = x.g[0] - y.g[0];
    const float dy = x.g[1] - y.g[1];
    const float dz = x.g[2] - y.g[2];
    return ang < ka && dx * dx + dy * dy + dz * dz < kd * kd;
}

// One cab pose estimate per visible member part (est, returns how many). used[i]: candidate i is a known part, also
// when the part is switched off, so it is not learnt again.
static int cabEstimates(int n, CabEst *est, bool *used) {
    int ne = 0;
    float qref[4];
    matToQuat(g_refTrk.R, qref);
    for (int i = 0; i < n; i++) {
        used[i] = false;
        const LabCand &c = g_labC[i];
        if (matAngle(c.R, g_refTrk.R) >= 0.1f) {
            continue;
        }
        float be = 1e9f;
        float bg[3] = {0, 0, 0};
        float bR[9];
        int bm = -1;
        for (int m = 0; m < g_memN; m++) {
            const CabMember &mb = g_mem[m];
            if (std::fabs(c.l - mb.l) >= 0.005f * mb.l) {
                continue;
            }
            float Rmt[9];
            float Rc[9];
            float g[3];
            m3tr(mb.Rm, Rmt);
            m3mul(c.R, Rmt, Rc);  // cab orientation according to this part
            const float ang = matAngle(Rc, g_refTrk.R);
            if (ang >= 0.07f) {
                continue;
            }
            for (int k = 0; k < 3; k++) {
                g[k] = c.t[k] - (Rc[k * 3 + 0] * mb.o[0] + Rc[k * 3 + 1] * mb.o[1] + Rc[k * 3 + 2] * mb.o[2]);
            }
            const float e = std::sqrt((g[0] - g_refTrk.t[0]) * (g[0] - g_refTrk.t[0]) +
                                      (g[1] - g_refTrk.t[1]) * (g[1] - g_refTrk.t[1]) +
                                      (g[2] - g_refTrk.t[2]) * (g[2] - g_refTrk.t[2])) +
                            0.2f * ang;
            if (e < be) {
                be = e;
                memcpy(bg, g, sizeof bg);
                memcpy(bR, Rc, sizeof bR);
                bm = m;
            }
        }
        if (be < 0.06f && bm >= 0) {
            used[i] = true;  // known part (also when switched off): not learned again
            if (g_mem[bm].off) {
                continue;
            }
            CabEst &e = est[ne++];
            matToQuat(bR, e.q);
            if (e.q[0] * qref[0] + e.q[1] * qref[1] + e.q[2] * qref[2] + e.q[3] * qref[3] < 0.0f) {
                for (int k = 0; k < 4; k++) {
                    e.q[k] = -e.q[k];
                }
            }
            memcpy(e.g, bg, sizeof bg);
            memcpy(e.R, bR, sizeof bR);
            e.m = bm;
            e.i = i;
        }
    }
    return ne;
}

// The game camera sits in the cab, so the real cab hardly turns against it from one frame to the next. Wheels spin
// (several degrees per frame when driving) and agree with each other, so "the largest group" could end up being the
// wheels. Instead the group is seeded by the estimate that best continues last frame's cab-to-camera relation, and a
// part that keeps turning against the camera while the head is still is switched off. Rcam: last frame's game camera,
// world <- camera. relE[i]: estimate i relative to that camera. Returns the seed estimate.
static int cabSeed(const CabEst *est, int ne, const float (&Rcam)[9], float (*relE)[9]) {
    float Rct[9];
    m3tr(Rcam, Rct);
    const bool headStill = std::fabs(g_cplIa[0] - g_rotLockIaPrev) < 0.002f && g_realRecent == 0 && !g_camJump;
    (void)headStill;
    int best = -1;
    int bestN = 0;
    float bestScore = 1e9f;
    for (int i = 0; i < ne; i++) {
        m3mul(Rct, est[i].R, relE[i]);
        const float sc = matAngle(relE[i], g_lockRrel);
        if (sc < bestScore) {
            bestScore = sc;
            best = i;
        }
    }
    if (best >= 0 && bestScore > 0.05f) {  // nothing continues the cab (3 deg): fall back to the largest agreeing group
        best = -1;
        for (int i = 0; i < ne; i++) {
            int c = 0;
            for (int j = 0; j < ne; j++) {
                if (cabAgree(est[i], est[j], 0.0035f, 0.012f)) {
                    c++;
                }
            }
            if (c > bestN) {
                bestN = c;
                best = i;
            }
        }
    }
    return best;
}

// How fast the game camera's POSITION moves in the cab frame each part gives (smoothed over ~10 frames). The game
// smooths its cockpit camera's rotation (in the wheel loader it turned at a third to a half of the cab's rate, between
// the two frame halves), but the eye point stays put in the real cab (within 3 cm while the loader bent at 33 deg/s),
// while in the other half of an articulated vehicle it swings sideways (60 cm in 1.5 s).
static void cabMemberRates(const CabEst *est, int ne) {
    for (int j = 0; j < ne; j++) {
        CabMember &mb = g_mem[est[j].m];
        const float *R = est[j].R;
        const float *g = est[j].g;
        const float pc[3] = {-(R[0] * g[0] + R[3] * g[1] + R[6] * g[2]), -(R[1] * g[0] + R[4] * g[1] + R[7] * g[2]),
                             -(R[2] * g[0] + R[5] * g[1] + R[8] * g[2])};
        if (mb.relFrame + 1 == g_frame) {
            const float dx = pc[0] - mb.pc[0];
            const float dy = pc[1] - mb.pc[1];
            const float dz = pc[2] - mb.pc[2];
            float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d > 0.05f) {
                d = 0.05f;
            }
            mb.rate = (mb.rateN != 0) ? 0.9f * mb.rate + 0.1f * d : d;
            if (mb.rateN < 100000) {
                mb.rateN++;
            }
        }
        memcpy(mb.pc, pc, sizeof pc);
        // heading rate of the cab orientation this part gives (rad per frame, smoothed over ~8 frames)
        const float yw = std::atan2(R[6], R[0]);
        if (mb.yawF + 1 == g_frame) {
            float dy = yw - mb.yawP;
            while (dy > 3.14159265f) {
                dy -= 6.2831853f;
            }
            while (dy < -3.14159265f) {
                dy += 6.2831853f;
            }
            mb.yawR = (mb.yawN != 0) ? 0.88f * mb.yawR + 0.12f * dy : dy;
            if (mb.yawN < 100000) {
                mb.yawN++;
            }
        } else {
            mb.yawN = 0;
        }
        mb.yawP = yw;
        mb.yawF = g_frame;
    }
}

// The same for the game camera (head coupling removed). An excavator's upper body swings on its tracks: the eye point
// moves ~0.8 m/s against the track parts (1.1 m from the swing axis at 40 deg/s) and about as much against the cab
// parts (the game smooths the cockpit camera), so eye steadiness cannot tell them apart and the lock stayed on the
// tracks. During a sustained swing the camera turns with the cab, and the tracks do not turn at all. Returns the
// camera's smoothed heading rate (rad per frame).
static float cameraYawRate(const float (&Rcam)[9]) {
    static float camYawP = 0.0f;
    static float camYawR = 0.0f;
    static unsigned long long camYawF = 0;
    {
        const float yw = std::atan2(Rcam[6], Rcam[0]);
        if (camYawF + 1 == g_frame) {
            float dy = yw - camYawP;
            while (dy > 3.14159265f) {
                dy -= 6.2831853f;
            }
            while (dy < -3.14159265f) {
                dy += 6.2831853f;
            }
            camYawR = 0.88f * camYawR + 0.12f * dy;
        } else {
            camYawR = 0.0f;
        }
        camYawP = yw;
        camYawF = g_frame;
    }
    return camYawR;
}

// Articulated vehicles (the wheel loader) bend in the middle when steering: parts that lined up at lock-in split into a
// front and a rear group that turn against each other, and the larger one (front frame, boom, bucket) is not the one
// the driver sits in. The cab surrounds the eye, so each group is weighted by how close its parts are to the camera;
// another group takes over only when it clearly outweighs the current one. Group choice: the group the game camera's
// eye point stays put in; among similar ones the heavier (parts close to the eye count more). The last frame's group
// stays unless the eye point clearly moves less in another one (half, and 0.18 m/s less). Returns the estimate whose
// group is the cab (best: the seed).
static int cabPickGroup(const CabEst *est, int ne, int best, float camYawR, bool swingCheck) {
    if (ne > 0) {
        static float wgt[kLabMax];
        static float rt[kLabMax];
        static bool prevMost[kLabMax];
        int iPrev = -1;
        int iBest = -1;
        for (int i = 0; i < ne; i++) {
            wgt[i] = 0.0f;
            int na = 0;
            int np = 0;
            int nr = 0;
            float rs = 0.0f;
            for (int j = 0; j < ne; j++) {
                if (!cabAgree(est[i], est[j], 0.0035f, 0.012f)) {
                    continue;
                }
                const float *t = g_labC[est[j].i].t;
                wgt[i] += 1.0f / (0.3f + std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]));
                na++;
                const CabMember &mb = g_mem[est[j].m];
                if (mb.inGrp) {
                    np++;
                }
                if (mb.rateN >= 5) {
                    rs += mb.rate;
                    nr++;
                }
            }
            rt[i] = (nr != 0) ? rs / static_cast<float>(nr)
                              : 0.05f;  // no rate known yet: never preferred over a group that has one
            prevMost[i] = np * 2 > na;
            if (prevMost[i] && (iPrev < 0 || wgt[i] > wgt[iPrev])) {
                iPrev = i;
            }
            if (iBest < 0 || rt[i] < rt[iBest] - 0.0005f ||
                (std::fabs(rt[i] - rt[iBest]) <= 0.0005f && wgt[i] > wgt[iBest])) {
                iBest = i;
            }
        }
        int pickG = iPrev >= 0 ? iPrev : iBest;
        if (iPrev >= 0 && iBest != iPrev && rt[iBest] < 0.5f * rt[iPrev] && rt[iPrev] - rt[iBest] > 0.002f) {
            pickG = iBest;
        }
        if (swingCheck) {  // excavator swinging: the group that turns with the camera is the cab
            int iTurn = -1;
            float bestMis = 1e9f;
            float curMis = 1e9f;
            for (int i = 0; i < ne; i++) {
                float ys = 0.0f;
                int ny = 0;
                for (int j = 0; j < ne; j++) {
                    if (!cabAgree(est[i], est[j], 0.0035f, 0.012f)) {
                        continue;
                    }
                    const CabMember &mb = g_mem[est[j].m];
                    if (mb.yawN >= 5) {
                        ys += mb.yawR;
                        ny++;
                    }
                }
                if (ny == 0) {
                    continue;
                }
                const float mis = std::fabs(ys / static_cast<float>(ny) - camYawR);
                if (i == pickG) {
                    curMis = mis;
                }
                if (mis < bestMis) {
                    bestMis = mis;
                    iTurn = i;
                }
            }
            if (iTurn >= 0 && iTurn != pickG && bestMis < 0.5f * std::fabs(camYawR) &&
                curMis > 0.7f * std::fabs(camYawR)) {
                static int nSw = 0;
                if (nSw++ < 20) {
                    logf("cab lock: excavator swinging (%.0f deg/s): now following the parts that turn with the camera",
                         camYawR * 90.0f * 57.2958f);
                }
                pickG = iTurn;
            }
        }
        if (pickG >= 0) {
            static int nLog = 0;
            if (iPrev >= 0 && pickG != iPrev && nLog++ < 20) {
                int nm = 0;
                for (int j = 0; j < ne; j++) {
                    if (cabAgree(est[pickG], est[j], 0.0035f, 0.012f)) {
                        nm++;
                    }
                }
                logf(
                    "cab lock: parts split (articulated vehicle?); now following the %d parts the eye point stays in (it moves %.2f m/s in them, %.2f m/s in the other group)",
                    nm, rt[pickG] * 90.0f, rt[iPrev] * 90.0f);
            }
            best = pickG;
        }
    }
    return best;
}

// Learn parts that turn with the cab but are not known yet (seen from this frame's cab pose).
static void cabLearnParts(int n, const bool *used, const RefPose &cab) {
    static int ordL[kLabMax];
    for (int i = 0; i < n; i++) {
        ordL[i] = i;
    }
    std::sort(ordL, ordL + n, [](int x, int y) {
        const float *a = g_labC[x].t;
        const float *b = g_labC[y].t;
        return a[0] * a[0] + a[1] * a[1] + a[2] * a[2] < b[0] * b[0] + b[1] * b[1] + b[2] * b[2];
    });
    for (int oi = 0; oi < n && g_memN < 48; oi++) {  // nearest first (see lock-in)
        const int i = ordL[oi];
        if (used[i] || matAngle(g_labC[i].R, cab.R) >= 0.026f) {
            continue;
        }
        const LabCand &c = g_labC[i];
        const float d[3] = {c.t[0] - cab.t[0], c.t[1] - cab.t[1], c.t[2] - cab.t[2]};
        CabMember mb;
        for (int k = 0; k < 3; k++) {
            mb.o[k] = cab.R[0 * 3 + k] * d[0] + cab.R[1 * 3 + k] * d[1] + cab.R[2 * 3 + k] * d[2];
        }
        mb.l = c.l;
        {
            float Rt[9];
            m3tr(cab.R, Rt);
            m3mul(Rt, c.R, mb.Rm);
        }
        bool dup = false;
        for (int m = 0; m < g_memN && !dup; m++) {
            dup = std::fabs(g_mem[m].l - mb.l) < 0.005f * mb.l && std::fabs(g_mem[m].o[0] - mb.o[0]) +
                                                                          std::fabs(g_mem[m].o[1] - mb.o[1]) +
                                                                          std::fabs(g_mem[m].o[2] - mb.o[2]) <
                                                                      0.03f;
        }
        if (!dup) {
            g_mem[g_memN++] = mb;
        }
    }
    static int lastLogged = 0;
    if (g_memN != lastLogged && (g_memN % 8) == 0) {
        lastLogged = g_memN;
        logf("cab lock: %d cab parts known", g_memN);
    }
}

// The chosen group's estimates are averaged into the cab pose (cab, haveCab); parts that keep disagreeing with the
// group are switched off. Returns the candidate the pose came from, or -1.
static int cabAverage(int n, const bool *used, const CabEst *est, int ne, int best, const float (*relE)[9],
                      bool swinging, RefPose &cab, bool &haveCab) {
    int pick = -1;
    float sum[3] = {0, 0, 0};
    float qs[4] = {0, 0, 0, 0};
    int cnt = 0;
    int cntIn = 0;
    g_cfN = 0;
    for (int j = 0; j < ne && best >= 0; j++) {
        if (cabAgree(est[best], est[j], 0.0035f, 0.012f)) {
            cntIn++;
        }
    }
    for (int j = 0; j < ne && best >= 0; j++) {
        const bool in = cabAgree(est[best], est[j], 0.0035f, 0.012f);
        CabMember &mb = g_mem[est[j].m];
        {  // A part that keeps disagreeing with the chosen cab group (steering wheel, lever, the other half of an
           // articulated
            // vehicle) is switched off. Judged against the cab group, not the game camera: the game camera lags the cab
            // while driving, and judged against it the real cab parts were switched off until the lock fell apart.
            if (!swinging) {
                mb.bad = 0.95f * mb.bad + (in ? 0.0f : 0.05f);
            }
            if (mb.seen < 100000) {
                mb.seen++;
            }
            if (mb.seen >= 30 && mb.bad > 0.3f && cntIn >= 4) {
                mb.off = true;
                logf(
                    "cab lock: a part (scale %.3f, %.2f m from the cab origin) moves against the cab (wheel, lever, other frame half?); no longer used",
                    mb.l, std::sqrt(mb.o[0] * mb.o[0] + mb.o[1] * mb.o[1] + mb.o[2] * mb.o[2]));
            }
        }
        mb.inGrp = in;
        memcpy(mb.rel, relE[j], sizeof mb.rel);
        mb.relFrame = g_frame;
        if (!in) {
            continue;
        }
        {
            const LabCand &lc = g_labC[est[j].i];
            if (lc.buf >= 0 && lc.row >= 0 && g_cfN < 48) {
                g_cfRows[g_cfN++] = {lc.buf, lc.row, est[j].m};
            }
        }
        for (int k = 0; k < 4; k++) {
            qs[k] += est[j].q[k];
        }
        for (int k = 0; k < 3; k++) {
            sum[k] += est[j].g[k];
        }
        cnt++;
    }
    g_cabCnt = cnt;
    if (cnt > 0) {
        haveCab = true;
        pick = est[best].i;
        quatNormalize(qs);
        quatToMat(qs, cab.R);
        for (int k = 0; k < 3; k++) {
            cab.t[k] = sum[k] / static_cast<float>(cnt);
        }
        cab.l = g_refTrk.l;
        cabLearnParts(n, used, cab);
    }
    return pick;
}

// Tracking: the cab frame is the first reference part's frame. Every part that turns with it is remembered with its
// fixed offset in that frame, so the cab pose survives when the game stops drawing some parts (it culls what is behind
// its camera, e.g. when you look 90 degrees to the side). Each visible member gives a guess of the cab origin; the
// guesses are averaged. Each member also keeps its own orientation in the cab frame (parts can be tilted against each
// other by a degree or so), so every visible member gives a full cab pose; all of them are averaged. Taking the
// rotation from one part changed which part that was as the vehicle turned, and the view jumped by the parts' tilt. Not
// every part that once lined up with the cab is rigid with it (steering wheel, levers, mirrors, suspension), and a
// plain average jumped by a few tenths of a degree whenever such a part came into or left the set: a hitch in the view.
// So each visible member gives a cab pose estimate, the largest group of estimates that agree (0.2 deg, 1.2 cm) is
// taken, and only that group is averaged. Members that keep disagreeing are switched off (kept in the table so they are
// not learned again). Returns the candidate the cab pose came from (cab, haveCab), or -1.
static int cabTrack(int n, RefPose &cab, bool &haveCab) {
    static CabEst est[kLabMax];
    static bool used[kLabMax];
    static float relE[kLabMax][9];
    const int ne = cabEstimates(n, est, used);
    float Rcam[9];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            Rcam[i * 3 + j] = g_simVg[j * 3 + i];  // last frame's game camera, world <- camera (head coupling removed)
        }
    }
    int best = cabSeed(est, ne, Rcam, relE);
    cabMemberRates(est, ne);
    const float camYawR = cameraYawRate(Rcam);
    const bool excav = vehEffective() == 4;
    const bool swingCheck = excav && std::fabs(camYawR) > 0.0035f;  // excavator turning > 18 deg/s
    const bool swinging =
        excav && std::fabs(camYawR) > 0.0015f;  // no part is switched off then (the lock may still be on the tracks)
    best = cabPickGroup(est, ne, best, camYawR, swingCheck);
    const int pick = cabAverage(n, used, est, ne, best, relE, swinging, cab, haveCab);
    if (pick < 0 && ++g_refLost > 8) {
        g_refTrkOk = false;
        g_refCnt = 0;
        g_lockInit = false;
        logf("cab lock: all cab parts lost");
    }
    return pick;
}
