// cockpit/cab_lock.inl - cockpit lock: finding and tracking the cab.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// Eye-0 scene draw (240-byte block): keep it as a lock reference candidate when its Model looks like a rigid, uniformly scaled part near the camera.
static unsigned g_labAniso = 0;  // candidates with per-axis scale (this frame)
static void labSample(const float *f) {
    const bool tp = g_inVeh && g_cplMode == 0;  // vehicle, third person
    if (!tp && (g_labN >= kLabMax || !((g_posLock > 0) && g_inVeh))) return;
    if (tp && g_tpN >= 320 && g_labN >= kLabMax) return;
    const float c0[3] = {f[16], f[17], f[18]}, c1[3] = {f[20], f[21], f[22]}, c2[3] = {f[24], f[25], f[26]}, t[3] = {f[28], f[29], f[30]};
    const float l0 = std::sqrt(c0[0] * c0[0] + c0[1] * c0[1] + c0[2] * c0[2]), l1 = std::sqrt(c1[0] * c1[0] + c1[1] * c1[1] + c1[2] * c1[2]),
                l2 = std::sqrt(c2[0] * c2[0] + c2[1] * c2[1] + c2[2] * c2[2]);
    // Parts may be scaled differently per axis (the full game builds machines from stretched boxes: an excavator's cab parts
    // never passed the old "same scale on all axes" test, so the lock only ever saw the undercarriage). Rigid = orthogonal axes.
    if (l0 < 0.01f || l0 > 20.0f || l1 < 0.01f || l1 > 20.0f || l2 < 0.01f || l2 > 20.0f) return;
    const float d01 = (c0[0] * c1[0] + c0[1] * c1[1] + c0[2] * c1[2]) / (l0 * l1), d02 = (c0[0] * c2[0] + c0[1] * c2[1] + c0[2] * c2[2]) / (l0 * l2),
                d12 = (c1[0] * c2[0] + c1[1] * c2[1] + c1[2] * c2[2]) / (l1 * l2);
    if (std::fabs(d01) > 0.03f || std::fabs(d02) > 0.03f || std::fabs(d12) > 0.03f) return;
    if (std::fabs(l1 - l0) > 0.03f * l0 || std::fabs(l2 - l0) > 0.03f * l0) g_labAniso++;
    const float cx = c0[1] * c1[2] - c0[2] * c1[1], cy = c0[2] * c1[0] - c0[0] * c1[2], cz = c0[0] * c1[1] - c0[1] * c1[0];
    if (cx * c2[0] + cy * c2[1] + cz * c2[2] <= 0.0f) return;  // mirrored
    const float dist = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
    if (tp) {
        if (dist >= 1.5f && dist <= 25.0f && g_tpN < 320) {
            LabCand &q = g_tpC[g_tpN++];
            for (int j = 0; j < 3; j++) { q.R[0 + j * 3] = c0[j] / l0; q.R[1 + j * 3] = c1[j] / l1; q.R[2 + j * 3] = c2[j] / l2; q.t[j] = t[j]; }
            q.l = l0;
        }
        if (g_labN >= kLabMax) return;
    }
    if (dist < 0.15f || dist > 3.0f) return;
    LabCand &c = g_labC[g_labN++];
    for (int j = 0; j < 3; j++) { c.R[0 + j * 3] = c0[j] / l0; c.R[1 + j * 3] = c1[j] / l1; c.R[2 + j * 3] = c2[j] / l2; c.t[j] = t[j]; }  // columns = part axes in world
    c.l = l0;
    c.buf = g_labBuf; c.row = g_labRow;
}
// Once per frame, before the new camera: pick / track the reference part from last frame's candidates, update the slow camera-in-part-frame
// average, and predict the part's pose for the frame about to be rendered.
static void lockWhy(int w) {  // log why the cockpit lock is (not) acting whenever that changes
    static int last = -1;
    if (w == last) return;
    last = w;
    static const char *txt[] = {"off (lock set to 0 %)", "off (not in a vehicle)", "searching for the cab reference part", "reference part found, locking in", "ACTIVE"};
    logf("cab lock: %s (frame %llu)", txt[w], (unsigned long long)g_frame);
}
// Third person vehicle motion: match the rigid draws of this frame with the previous frame's (same size and orientation, nearby in world
// coordinates = camera position + camera-relative offset). Scenery does not move in world space, the vehicle's parts all move by the same
// displacement; the camera orbit cannot influence that. The displacement of the moving cluster is integrated into g_tpPos.
struct TpPrev { float R[9], w[3], l; };
static TpPrev g_tpPrev[320];
static int g_tpPrevN = 0, g_tpRun = 0;
static bool g_tpPrevOk = false;
static float g_tpPos[3] = {0, 0, 0};
static float g_tpUp[3] = {0, 1, 0};   // the vehicle's up axis in world coordinates (level at the start of the tracking, then turned by the parts' rotation)
static void tpTrack(int n) {
    if (!(g_inVeh && g_cplMode == 0)) { g_tpPrevOk = false; g_tpRun = 0; return; }
    static TpPrev cur[320];
    for (int i = 0; i < n; i++) {
        memcpy(cur[i].R, g_tpC[i].R, sizeof cur[i].R);
        for (int k = 0; k < 3; k++) cur[i].w[k] = g_fpCam[k] + g_tpC[i].t[k];
        cur[i].l = g_tpC[i].l;
    }
    float D[3] = {0, 0, 0};
    int nm = 0, ni = 0;
    if (g_tpPrevOk) {
        static float dv[320][3], dvR[320][9];
        for (int i = 0; i < n; i++) {
            int best = -1;
            float bd = 0.6f;
            for (int j = 0; j < g_tpPrevN; j++) {
                if (std::fabs(cur[i].l - g_tpPrev[j].l) > 0.005f * cur[i].l) continue;
                const float dx = cur[i].w[0] - g_tpPrev[j].w[0], dy = cur[i].w[1] - g_tpPrev[j].w[1], dz = cur[i].w[2] - g_tpPrev[j].w[2];
                const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (d < bd && matAngle(cur[i].R, g_tpPrev[j].R) < 0.1f) { bd = d; best = j; }
            }
            if (best < 0) continue;
            const float v0 = cur[i].w[0] - g_tpPrev[best].w[0], v1 = cur[i].w[1] - g_tpPrev[best].w[1], v2 = cur[i].w[2] - g_tpPrev[best].w[2];
            if (std::sqrt(v0 * v0 + v1 * v1 + v2 * v2) < 0.004f) continue;  // static: scenery
            dv[nm][0] = v0; dv[nm][1] = v1; dv[nm][2] = v2;
            { float Rt[9]; m3tr(g_tpPrev[best].R, Rt); m3mul(cur[i].R, Rt, dvR[nm]); }  // rotation of the part since the last frame (world)
            nm++;
        }
        if (nm >= 3) {
            float med[3];
            for (int k = 0; k < 3; k++) {
                std::vector<float> c(nm);
                for (int i = 0; i < nm; i++) c[i] = dv[i][k];
                std::nth_element(c.begin(), c.begin() + nm / 2, c.end());
                med[k] = c[nm / 2];
            }
            const float tol = std::fmax(0.02f, 0.35f * std::sqrt(med[0] * med[0] + med[1] * med[1] + med[2] * med[2]));
            float sum[3] = {0, 0, 0}, rs[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};
            for (int i = 0; i < nm; i++) {
                const float a = dv[i][0] - med[0], b = dv[i][1] - med[1], c = dv[i][2] - med[2];
                if (std::sqrt(a * a + b * b + c * c) < tol) { ni++; sum[0] += dv[i][0]; sum[1] += dv[i][1]; sum[2] += dv[i][2]; for (int k = 0; k < 9; k++) rs[k] += dvR[i][k]; }
            }
            if (ni >= 3) {
                for (int k = 0; k < 3; k++) D[k] = sum[k] / (float)ni;
                // mean rotation (orthonormalised) turns the vehicle's up axis
                float c0[3] = {rs[0], rs[3], rs[6]}, c1[3] = {rs[1], rs[4], rs[7]};
                float l0 = std::sqrt(c0[0] * c0[0] + c0[1] * c0[1] + c0[2] * c0[2]);
                if (l0 > 1e-3f) {
                    for (int k = 0; k < 3; k++) c0[k] /= l0;
                    const float d = c1[0] * c0[0] + c1[1] * c0[1] + c1[2] * c0[2];
                    for (int k = 0; k < 3; k++) c1[k] -= d * c0[k];
                    const float l1 = std::sqrt(c1[0] * c1[0] + c1[1] * c1[1] + c1[2] * c1[2]);
                    if (l1 > 1e-3f) {
                        for (int k = 0; k < 3; k++) c1[k] /= l1;
                        const float c2[3] = {c0[1] * c1[2] - c0[2] * c1[1], c0[2] * c1[0] - c0[0] * c1[2], c0[0] * c1[1] - c0[1] * c1[0]};
                        const float u[3] = {g_tpUp[0], g_tpUp[1], g_tpUp[2]};
                        float nu[3];
                        nu[0] = c0[0] * u[0] + c1[0] * u[1] + c2[0] * u[2];
                        nu[1] = c0[1] * u[0] + c1[1] * u[1] + c2[1] * u[2];
                        nu[2] = c0[2] * u[0] + c1[2] * u[1] + c2[2] * u[2];
                        for (int k = 0; k < 3; k++) g_tpUp[k] = nu[k];
                    }
                }
            }
        }
    }
    if (g_tpRun == 0) { for (int k = 0; k < 3; k++) g_tpPos[k] = g_fpCam[k]; g_tpUp[0] = 0.0f; g_tpUp[1] = 1.0f; g_tpUp[2] = 0.0f; }
    {   // slow pull back toward level (rotation drift, and a start on a slope): about 40 s
        g_tpUp[1] += 0.00028f * (1.0f - g_tpUp[1]); g_tpUp[0] -= 0.00028f * g_tpUp[0]; g_tpUp[2] -= 0.00028f * g_tpUp[2];
        const float ul = std::sqrt(g_tpUp[0] * g_tpUp[0] + g_tpUp[1] * g_tpUp[1] + g_tpUp[2] * g_tpUp[2]);
        if (ul > 1e-3f) for (int k = 0; k < 3; k++) g_tpUp[k] /= ul;
    }
    for (int k = 0; k < 3; k++) g_tpPos[k] += D[k];
    g_tpRun++;
    memcpy(g_tpPrev, cur, sizeof(TpPrev) * (size_t)n);
    g_tpPrevN = n;
    g_tpPrevOk = n >= 3;
    if ((g_frame % 240) == 0)
        logf("third person tracking: %d rigid draws, %d moving, %d agree, displacement %.3f m/frame", n, nm, ni, std::sqrt(D[0] * D[0] + D[1] * D[1] + D[2] * D[2]));
}
// Third person logging (experiment): group the rigid draws by orientation and report which group could be the vehicle body.
static void tpAnalyse() {
    const int n = g_tpN;
    g_tpN = 0;
    g_tpBodyN = 0;
    g_tpBodyDist = 0.0f;
    tpTrack(n);
    if (!(g_inVeh && g_cplMode == 0) || n < 3) return;
    int cnt[320], used[320];
    float dist[320];
    for (int i = 0; i < n; i++) {
        cnt[i] = 0;
        used[i] = 0;
        dist[i] = std::sqrt(g_tpC[i].t[0] * g_tpC[i].t[0] + g_tpC[i].t[1] * g_tpC[i].t[1] + g_tpC[i].t[2] * g_tpC[i].t[2]);
        for (int j = 0; j < n; j++) {
            float tr = 0.0f;
            for (int k = 0; k < 9; k++) tr += g_tpC[i].R[k] * g_tpC[j].R[k];
            if (tr > 2.9985f) cnt[i]++;  // within ~1.5 degrees
        }
    }
    struct Grp { int n, rep; float dmin, dmax, dsum; bool axis; };
    Grp gr[4];
    int ng = 0;
    for (int pass = 0; pass < 4; pass++) {
        int best = -1;
        for (int i = 0; i < n; i++) if (!used[i] && (best < 0 || cnt[i] > cnt[best])) best = i;
        if (best < 0 || cnt[best] < 3) break;
        Grp &g = gr[ng++];
        g.n = 0; g.rep = best; g.dmin = 1e9f; g.dmax = 0.0f; g.dsum = 0.0f;
        for (int j = 0; j < n; j++) {
            float tr = 0.0f;
            for (int k = 0; k < 9; k++) tr += g_tpC[best].R[k] * g_tpC[j].R[k];
            if (tr > 2.9985f) { used[j] = 1; g.n++; g.dsum += dist[j]; if (dist[j] < g.dmin) g.dmin = dist[j]; if (dist[j] > g.dmax) g.dmax = dist[j]; }
        }
        const float *R = g_tpC[best].R;
        g.axis = true;
        for (int c = 0; c < 3; c++) {  // every part axis lies along a world axis
            const float a0 = std::fabs(R[0 * 3 + c]), a1 = std::fabs(R[1 * 3 + c]), a2 = std::fabs(R[2 * 3 + c]);
            if (std::fmax(a0, std::fmax(a1, a2)) < 0.995f) g.axis = false;
        }
    }
    const float expect = g_pivR > 2.0f ? g_pivR : g_camF27;  // expected camera-to-vehicle distance: the learned orbit radius when known
    int body = -1;
    for (int k = 0; k < ng; k++) {  // vehicle body candidate: a sizeable group, not axis aligned, whose mean distance is closest to the chase distance
        if (gr[k].n < 4 || gr[k].axis) continue;
        if (body < 0 || std::fabs(gr[k].dsum / gr[k].n - expect) < std::fabs(gr[body].dsum / gr[body].n - expect)) body = k;
    }
    if (body >= 0) { g_tpBodyN = gr[body].n; g_tpBodyDist = gr[body].dsum / gr[body].n; }
    if ((g_frame % 240) == 0) {
        logf("third person parts: %d rigid draws 1.5-25 m, expected distance %.2f m (orbit radius %.2f, chase parameter %.2f), %d groups", n, expect, g_pivR, g_camF27, ng);
        for (int k = 0; k < ng; k++)
            logf("  group %d: %d draws, distance %.2f..%.2f m (mean %.2f), %s%s", k, gr[k].n, gr[k].dmin, gr[k].dmax, gr[k].dsum / gr[k].n,
                 gr[k].axis ? "axis aligned (scenery-like)" : "tilted", k == body ? "  <- vehicle body candidate" : "");
        if (body < 0) logf("  no vehicle body candidate");
    }
}
static void labFrame() {
    tpAnalyse();
    g_cfN = 0;  // set again below from this frame's cab group
    const int n = g_labN;
    g_labN = 0;
    const unsigned nAniso = g_labAniso;
    g_labAniso = 0;
    lockWhy(g_posLock <= 0 ? 0 : (!g_inVeh ? 1 : (g_lockUse ? 4 : (g_refTrkOk ? 3 : 2))));
    if (!((g_posLock > 0) && g_inVeh)) { g_lockD[0] = g_lockD[1] = g_lockD[2] = 0.0f; g_refTrkOk = false; g_refCnt = 0; g_lockInit = false; g_lockUse = false; return; }
    int pick = -1;
    bool haveCab = false;  // tracking: cab frame found from the member parts (not from a single draw)
    RefPose cab;
    if (g_refTrkOk) {
        // The cab frame is the first reference part's frame. Every part that turns with it is remembered with its fixed offset in that
        // frame, so the cab pose survives when the game stops drawing some parts (it culls what is behind its camera, e.g. when you
        // look 90 degrees to the side). Each visible member gives a guess of the cab origin; the guesses are averaged.
        // Each member also keeps its own orientation in the cab frame (parts can be tilted against each other by a degree or so), so every
        // visible member gives a full cab pose; all of them are averaged. Taking the rotation from one part changed which part that was
        // as the vehicle turned, and the view jumped by the parts' tilt.
        // Not every part that once lined up with the cab is rigid with it (steering wheel, levers, mirrors, suspension), and a plain
        // average jumped by a few tenths of a degree whenever such a part came into or left the set: a hitch in the view. So each visible
        // member gives a cab pose estimate, the largest group of estimates that agree (0.2 deg, 1.2 cm) is taken, and only that group is
        // averaged. Members that keep disagreeing are switched off (kept in the table so they are not learned again).
        struct Est { float q[4], g[3], R[9]; int m, i; };
        static Est est[kLabMax];
        int ne = 0;
        float qref[4];
        matToQuat(g_refTrk.R, qref);
        static bool used[kLabMax];
        for (int i = 0; i < n; i++) {
            used[i] = false;
            const LabCand &c = g_labC[i];
            if (matAngle(c.R, g_refTrk.R) >= 0.1f) continue;
            float be = 1e9f, bg[3] = {0, 0, 0}, bR[9];
            int bm = -1;
            for (int m = 0; m < g_memN; m++) {
                const CabMember &mb = g_mem[m];
                if (std::fabs(c.l - mb.l) >= 0.005f * mb.l) continue;
                float Rmt[9], Rc[9], g[3];
                m3tr(mb.Rm, Rmt);
                m3mul(c.R, Rmt, Rc);  // cab orientation according to this part
                const float ang = matAngle(Rc, g_refTrk.R);
                if (ang >= 0.07f) continue;
                for (int k = 0; k < 3; k++) g[k] = c.t[k] - (Rc[k * 3 + 0] * mb.o[0] + Rc[k * 3 + 1] * mb.o[1] + Rc[k * 3 + 2] * mb.o[2]);
                const float e = std::sqrt((g[0] - g_refTrk.t[0]) * (g[0] - g_refTrk.t[0]) + (g[1] - g_refTrk.t[1]) * (g[1] - g_refTrk.t[1]) + (g[2] - g_refTrk.t[2]) * (g[2] - g_refTrk.t[2])) + 0.2f * ang;
                if (e < be) { be = e; memcpy(bg, g, sizeof bg); memcpy(bR, Rc, sizeof bR); bm = m; }
            }
            if (be < 0.06f && bm >= 0) {
                used[i] = true;  // known part (also when switched off): not learned again
                if (g_mem[bm].off) continue;
                Est &e = est[ne++];
                matToQuat(bR, e.q);
                if (e.q[0] * qref[0] + e.q[1] * qref[1] + e.q[2] * qref[2] + e.q[3] * qref[3] < 0.0f) for (int k = 0; k < 4; k++) e.q[k] = -e.q[k];
                memcpy(e.g, bg, sizeof bg);
                memcpy(e.R, bR, sizeof bR);
                e.m = bm; e.i = i;
            }
        }
        auto agree = [](const Est &x, const Est &y, float ka, float kd) {
            const float d = std::fabs(x.q[0] * y.q[0] + x.q[1] * y.q[1] + x.q[2] * y.q[2] + x.q[3] * y.q[3]);
            const float ang = 2.0f * std::acos(d > 1.0f ? 1.0f : d);
            const float dx = x.g[0] - y.g[0], dy = x.g[1] - y.g[1], dz = x.g[2] - y.g[2];
            return ang < ka && dx * dx + dy * dy + dz * dz < kd * kd;
        };
        // The game camera sits in the cab, so the real cab hardly turns against it from one frame to the next. Wheels spin (several
        // degrees per frame when driving) and agree with each other, so "the largest group" could end up being the wheels. Instead
        // the group is seeded by the estimate that best continues last frame's cab-to-camera relation, and a part that keeps turning
        // against the camera while the head is still is switched off.
        float Rcam[9], Rct[9];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) Rcam[i * 3 + j] = g_simVg[j * 3 + i];  // last frame's game camera, world <- camera (head coupling removed)
        m3tr(Rcam, Rct);
        const bool headStill = std::fabs(g_cplIa[0] - g_rotLockIaPrev) < 0.002f && g_realRecent == 0 && !g_camJump;
        (void)headStill;
        int best = -1, bestN = 0;
        float bestScore = 1e9f;
        static float relE[kLabMax][9];
        for (int i = 0; i < ne; i++) {
            m3mul(Rct, est[i].R, relE[i]);
            const float sc = matAngle(relE[i], g_lockRrel);
            if (sc < bestScore) { bestScore = sc; best = i; }
        }
        if (best >= 0 && bestScore > 0.05f) {  // nothing continues the cab (3 deg): fall back to the largest agreeing group
            best = -1;
            for (int i = 0; i < ne; i++) {
                int c = 0;
                for (int j = 0; j < ne; j++) if (agree(est[i], est[j], 0.0035f, 0.012f)) c++;
                if (c > bestN) { bestN = c; best = i; }
            }
        }
        // Articulated vehicles (the wheel loader) bend in the middle when steering: parts that lined up at lock-in split into a front
        // and a rear group that turn against each other, and the larger one (front frame, boom, bucket) is not the one the driver sits
        // in. The cab surrounds the eye, so each group is weighted by how close its parts are to the camera; another group takes over
        // only when it clearly outweighs the current one.
        // How fast the game camera's POSITION moves in the cab frame each part gives (smoothed over ~10 frames). The game smooths its
        // cockpit camera's rotation (in the wheel loader it turned at a third to a half of the cab's rate, between the two frame
        // halves), but the eye point stays put in the real cab (within 3 cm while the loader bent at 33 deg/s), while in the other
        // half of an articulated vehicle it swings sideways (60 cm in 1.5 s).
        for (int j = 0; j < ne; j++) {
            CabMember &mb = g_mem[est[j].m];
            const float *R = est[j].R, *g = est[j].g;
            const float pc[3] = {-(R[0] * g[0] + R[3] * g[1] + R[6] * g[2]), -(R[1] * g[0] + R[4] * g[1] + R[7] * g[2]), -(R[2] * g[0] + R[5] * g[1] + R[8] * g[2])};
            if (mb.relFrame + 1 == g_frame) {
                const float dx = pc[0] - mb.pc[0], dy = pc[1] - mb.pc[1], dz = pc[2] - mb.pc[2];
                float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (d > 0.05f) d = 0.05f;
                mb.rate = mb.rateN ? 0.9f * mb.rate + 0.1f * d : d;
                if (mb.rateN < 100000) mb.rateN++;
            }
            memcpy(mb.pc, pc, sizeof pc);
            // heading rate of the cab orientation this part gives (rad per frame, smoothed over ~8 frames)
            const float yw = std::atan2(R[6], R[0]);
            if (mb.yawF + 1 == g_frame) {
                float dy = yw - mb.yawP;
                while (dy > 3.14159265f) dy -= 6.2831853f;
                while (dy < -3.14159265f) dy += 6.2831853f;
                mb.yawR = mb.yawN ? 0.88f * mb.yawR + 0.12f * dy : dy;
                if (mb.yawN < 100000) mb.yawN++;
            } else mb.yawN = 0;
            mb.yawP = yw; mb.yawF = g_frame;
        }
        // The same for the game camera (head coupling removed). An excavator's upper body swings on its tracks: the eye point moves
        // ~0.8 m/s against the track parts (1.1 m from the swing axis at 40 deg/s) and about as much against the cab parts (the
        // game smooths the cockpit camera), so eye steadiness cannot tell them apart and the lock stayed on the tracks. During a
        // sustained swing the camera turns with the cab, and the tracks do not turn at all.
        static float camYawP = 0.0f, camYawR = 0.0f;
        static unsigned long long camYawF = 0;
        {
            const float yw = std::atan2(Rcam[6], Rcam[0]);
            if (camYawF + 1 == g_frame) {
                float dy = yw - camYawP;
                while (dy > 3.14159265f) dy -= 6.2831853f;
                while (dy < -3.14159265f) dy += 6.2831853f;
                camYawR = 0.88f * camYawR + 0.12f * dy;
            } else camYawR = 0.0f;
            camYawP = yw; camYawF = g_frame;
        }
        const bool excav = vehEffective() == 4;
        const bool swingCheck = excav && std::fabs(camYawR) > 0.0035f;  // excavator turning > 18 deg/s
        const bool swinging = excav && std::fabs(camYawR) > 0.0015f;    // no part is switched off then (the lock may still be on the tracks)
        // Group choice: the group the game camera's eye point stays put in; among similar ones the heavier (parts close to the eye
        // count more). The last frame's group stays unless the eye point clearly moves less in another one (half, and 0.18 m/s less).
        if (ne > 0) {
            static float wgt[kLabMax], rt[kLabMax];
            static bool prevMost[kLabMax];
            int iPrev = -1, iBest = -1;
            for (int i = 0; i < ne; i++) {
                wgt[i] = 0.0f;
                int na = 0, np = 0, nr = 0;
                float rs = 0.0f;
                for (int j = 0; j < ne; j++) {
                    if (!agree(est[i], est[j], 0.0035f, 0.012f)) continue;
                    const float *t = g_labC[est[j].i].t;
                    wgt[i] += 1.0f / (0.3f + std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]));
                    na++;
                    const CabMember &mb = g_mem[est[j].m];
                    if (mb.inGrp) np++;
                    if (mb.rateN >= 5) { rs += mb.rate; nr++; }
                }
                rt[i] = nr ? rs / nr : 0.05f;  // no rate known yet: never preferred over a group that has one
                prevMost[i] = np * 2 > na;
                if (prevMost[i] && (iPrev < 0 || wgt[i] > wgt[iPrev])) iPrev = i;
                if (iBest < 0 || rt[i] < rt[iBest] - 0.0005f || (std::fabs(rt[i] - rt[iBest]) <= 0.0005f && wgt[i] > wgt[iBest])) iBest = i;
            }
            int pickG = iPrev >= 0 ? iPrev : iBest;
            if (iPrev >= 0 && iBest != iPrev && rt[iBest] < 0.5f * rt[iPrev] && rt[iPrev] - rt[iBest] > 0.002f) pickG = iBest;
            if (swingCheck) {  // excavator swinging: the group that turns with the camera is the cab
                int iTurn = -1;
                float bestMis = 1e9f, curMis = 1e9f;
                for (int i = 0; i < ne; i++) {
                    float ys = 0.0f; int ny = 0;
                    for (int j = 0; j < ne; j++) {
                        if (!agree(est[i], est[j], 0.0035f, 0.012f)) continue;
                        const CabMember &mb = g_mem[est[j].m];
                        if (mb.yawN >= 5) { ys += mb.yawR; ny++; }
                    }
                    if (!ny) continue;
                    const float mis = std::fabs(ys / ny - camYawR);
                    if (i == pickG) curMis = mis;
                    if (mis < bestMis) { bestMis = mis; iTurn = i; }
                }
                if (iTurn >= 0 && iTurn != pickG && bestMis < 0.5f * std::fabs(camYawR) && curMis > 0.7f * std::fabs(camYawR)) {
                    static int nSw = 0;
                    if (nSw++ < 20) logf("cab lock: excavator swinging (%.0f deg/s): now following the parts that turn with the camera", camYawR * 90.0f * 57.2958f);
                    pickG = iTurn;
                }
            }
            if (pickG >= 0) {
                static int nLog = 0;
                if (iPrev >= 0 && pickG != iPrev && nLog++ < 20) {
                    int nm = 0;
                    for (int j = 0; j < ne; j++) if (agree(est[pickG], est[j], 0.0035f, 0.012f)) nm++;
                    logf("cab lock: parts split (articulated vehicle?); now following the %d parts the eye point stays in (it moves %.2f m/s in them, %.2f m/s in the other group)",
                         nm, rt[pickG] * 90.0f, rt[iPrev] * 90.0f);
                }
                best = pickG;
            }
        }
        float sum[3] = {0, 0, 0}, qs[4] = {0, 0, 0, 0};
        int cnt = 0, cntIn = 0;
        g_cfN = 0;
        for (int j = 0; j < ne && best >= 0; j++) if (agree(est[best], est[j], 0.0035f, 0.012f)) cntIn++;
        for (int j = 0; j < ne && best >= 0; j++) {
            const bool in = agree(est[best], est[j], 0.0035f, 0.012f);
            CabMember &mb = g_mem[est[j].m];
            {   // A part that keeps disagreeing with the chosen cab group (steering wheel, lever, the other half of an articulated
                // vehicle) is switched off. Judged against the cab group, not the game camera: the game camera lags the cab while
                // driving, and judged against it the real cab parts were switched off until the lock fell apart.
                if (!swinging) mb.bad = 0.95f * mb.bad + (in ? 0.0f : 0.05f);
                if (mb.seen < 100000) mb.seen++;
                if (mb.seen >= 30 && mb.bad > 0.3f && cntIn >= 4) {
                    mb.off = true;
                    logf("cab lock: a part (scale %.3f, %.2f m from the cab origin) moves against the cab (wheel, lever, other frame half?); no longer used", mb.l,
                         std::sqrt(mb.o[0] * mb.o[0] + mb.o[1] * mb.o[1] + mb.o[2] * mb.o[2]));
                }
            }
            mb.inGrp = in;
            memcpy(mb.rel, relE[j], sizeof mb.rel);
            mb.relFrame = g_frame;
            if (!in) continue;
            {
                const LabCand &lc = g_labC[est[j].i];
                if (lc.buf >= 0 && lc.row >= 0 && g_cfN < 48) g_cfRows[g_cfN++] = {lc.buf, lc.row, est[j].m};
            }
            for (int k = 0; k < 4; k++) qs[k] += est[j].q[k];
            for (int k = 0; k < 3; k++) sum[k] += est[j].g[k];
            cnt++;
        }
        g_cabCnt = cnt;
        if (cnt > 0) {
            haveCab = true;
            pick = est[best].i;
            quatNormalize(qs);
            quatToMat(qs, cab.R);
            for (int k = 0; k < 3; k++) cab.t[k] = sum[k] / (float)cnt;
            cab.l = g_refTrk.l;
            // learn parts that turn with the cab but are not known yet (seen from this frame's cab pose)
            static int ordL[kLabMax];
            for (int i = 0; i < n; i++) ordL[i] = i;
            std::sort(ordL, ordL + n, [](int x, int y) {
                const float *a = g_labC[x].t, *b = g_labC[y].t;
                return a[0] * a[0] + a[1] * a[1] + a[2] * a[2] < b[0] * b[0] + b[1] * b[1] + b[2] * b[2];
            });
            for (int oi = 0; oi < n && g_memN < 48; oi++) {  // nearest first (see lock-in)
                const int i = ordL[oi];
                if (used[i] || matAngle(g_labC[i].R, cab.R) >= 0.026f) continue;
                const LabCand &c = g_labC[i];
                const float d[3] = {c.t[0] - cab.t[0], c.t[1] - cab.t[1], c.t[2] - cab.t[2]};
                CabMember mb;
                for (int k = 0; k < 3; k++) mb.o[k] = cab.R[0 * 3 + k] * d[0] + cab.R[1 * 3 + k] * d[1] + cab.R[2 * 3 + k] * d[2];
                mb.l = c.l;
                { float Rt[9]; m3tr(cab.R, Rt); m3mul(Rt, c.R, mb.Rm); }
                bool dup = false;
                for (int m = 0; m < g_memN && !dup; m++)
                    dup = std::fabs(g_mem[m].l - mb.l) < 0.005f * mb.l && std::fabs(g_mem[m].o[0] - mb.o[0]) + std::fabs(g_mem[m].o[1] - mb.o[1]) + std::fabs(g_mem[m].o[2] - mb.o[2]) < 0.03f;
                if (!dup) g_mem[g_memN++] = mb;
            }
            static int lastLogged = 0;
            if (g_memN != lastLogged && (g_memN % 8) == 0) { lastLogged = g_memN; logf("cab lock: %d cab parts known", g_memN); }
        }
        if (pick < 0 && ++g_refLost > 8) { g_refTrkOk = false; g_refCnt = 0; g_lockInit = false; logf("cab lock: all cab parts lost"); }
    } else {
        // The orientation group that surrounds the eye is the cab: each part counts 1 / (0.3 m + its distance)^2, not 1. Counting
        // parts picked the largest group, which in an excavator is the undercarriage (track frame, rollers, links): unless the
        // upper body happened to face along the tracks at lock-in, no cab part was ever a member and the view followed the tracks.
        int bestCnt = 0, bi = -1;
        float bestW = 0.0f;
        for (int i = 0; i < n; i++) {
            int cnt = 0;
            float w = 0.0f;
            for (int j = 0; j < n; j++)
                if (matAngle(g_labC[i].R, g_labC[j].R) < 0.026f) {
                    cnt++;
                    const float *t = g_labC[j].t;
                    const float q = 0.3f + std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
                    w += 1.0f / (q * q);
                }
            if (cnt >= 5 && w > bestW) { bestW = w; bestCnt = cnt; bi = i; }
        }
        {   // diagnostics: the orientation groups among the near parts (heading, count, nearness, nearest / mean distance)
            static int nDump = 0;
            if (nDump < 6 && n > 0) {
                nDump++;
                static bool done[kLabMax];
                for (int i = 0; i < n; i++) done[i] = false;
                char b[900]; int o = 0, k = 0;
                for (int i = 0; i < n && k < 8; i++) {
                    if (done[i]) continue;
                    int cnt = 0; float w = 0.0f, dmin = 1e9f, dsum = 0.0f;
                    for (int j = 0; j < n; j++)
                        if (!done[j] && matAngle(g_labC[i].R, g_labC[j].R) < 0.026f) {
                            done[j] = true; cnt++;
                            const float *t = g_labC[j].t, d = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
                            w += 1.0f / ((0.3f + d) * (0.3f + d)); dmin = std::fmin(dmin, d); dsum += d;
                        }
                    if (cnt < 2) continue;
                    o += snprintf(b + o, sizeof b - o, " [heading %.0f, %d parts, weight %.1f, %.2f..%.2f m]", std::atan2(g_labC[i].R[6], g_labC[i].R[0]) * 57.2958f, cnt, w,
                                  dmin, dsum / cnt);
                    k++;
                }
                b[o] = 0;
                logf("cab lock: %d near parts (%u scaled per axis), orientation groups:%s", n, nAniso, b);
            }
        }
        if (bi >= 0 && bestCnt >= 5) {  // the dominant orientation among the near rigid parts is the vehicle's; take the member closest to 1 m
            float bd = 1e9f;
            for (int j = 0; j < n; j++) {
                if (matAngle(g_labC[bi].R, g_labC[j].R) >= 0.026f) continue;
                const float d = std::fabs(std::sqrt(g_labC[j].t[0] * g_labC[j].t[0] + g_labC[j].t[1] * g_labC[j].t[1] + g_labC[j].t[2] * g_labC[j].t[2]) - 1.0f);
                if (d < bd) { bd = d; pick = j; }
            }
            if (pick >= 0) logf("cab lock: reference part found (%d near rigid draws share its orientation, nearness weight %.1f, distance %.2f m, heading %.0f deg)", bestCnt, bestW,
                                std::sqrt(g_labC[pick].t[0] * g_labC[pick].t[0] + g_labC[pick].t[1] * g_labC[pick].t[1] + g_labC[pick].t[2] * g_labC[pick].t[2]),
                                std::atan2(g_labC[pick].R[6], g_labC[pick].R[0]) * 57.2958f);
        }
    }
    if (pick >= 0) {
        g_refLost = 0;
        RefPose cur;
        if (haveCab) cur = cab;
        else {  // newly found: its frame becomes the cab frame; every part sharing its orientation is a member
            g_cabRefGen++;
            memcpy(cur.R, g_labC[pick].R, sizeof cur.R);
            memcpy(cur.t, g_labC[pick].t, sizeof cur.t);
            cur.l = g_labC[pick].l;
            g_memN = 0;
            // Nearest parts first: the cab surrounds the eye. In the game's own order the undercarriage comes first, and an
            // excavator's 48 members were all track-frame parts, so the lock could only ever follow the tracks.
            static int ord[kLabMax];
            for (int i = 0; i < n; i++) ord[i] = i;
            auto dist2 = [](const LabCand &c) { return c.t[0] * c.t[0] + c.t[1] * c.t[1] + c.t[2] * c.t[2]; };
            std::sort(ord, ord + n, [&](int x, int y) { return dist2(g_labC[x]) < dist2(g_labC[y]); });
            for (int oi = 0; oi < n && g_memN < 48; oi++) {
                const int i = ord[oi];
                const LabCand &c = g_labC[i];
                if (matAngle(c.R, cur.R) >= 0.026f) continue;
                const float d[3] = {c.t[0] - cur.t[0], c.t[1] - cur.t[1], c.t[2] - cur.t[2]};
                CabMember &mb = g_mem[g_memN++];
                mb.bad = 0.0f; mb.seen = 0; mb.off = false; mb.relFrame = 0;
                for (int k = 0; k < 3; k++) mb.o[k] = cur.R[0 * 3 + k] * d[0] + cur.R[1 * 3 + k] * d[1] + cur.R[2 * 3 + k] * d[2];
                mb.l = c.l;
                { float Rt[9]; m3tr(cur.R, Rt); m3mul(Rt, c.R, mb.Rm); }
            }
        }
        g_refTrk = cur;
        g_refTrkOk = true;
        g_refPrev2 = g_refPrev;
        g_refPrev = cur;
        static float prevW[3] = {0, 0, 0};
        static bool havePrevW = false;
        for (int k = 0; k < 3; k++) g_refWorld[k] = g_fpCam[k] + cur.t[k];  // world position of the part (camera position of that frame + camera-relative offset)
        memcpy(g_cabMeasT, g_refWorld, sizeof g_cabMeasT);
        memcpy(g_cabMeasR, cur.R, sizeof g_cabMeasR);
        {   // v0.9.84: the measured frame's camera in the cab part's frame, and the cab's turn per game step
            static float Rprev[9];
            static unsigned long long prevF = 0;
            static bool havePrev = false;
            const float *R = cur.R;
            for (int k = 0; k < 3; k++) g_tkPos[k] = -(R[0 * 3 + k] * cur.t[0] + R[1 * 3 + k] * cur.t[1] + R[2 * 3 + k] * cur.t[2]);
            if (g_tickNow) {  // the measured frame was a game step (g_tickNow still describes it here)
                float fP[3], uP[3];
                for (int k = 0; k < 3; k++) {
                    fP[k] = R[0 * 3 + k] * g_tkFwdFrame[0] + R[1 * 3 + k] * g_tkFwdFrame[1] + R[2 * 3 + k] * g_tkFwdFrame[2];
                    uP[k] = R[1 * 3 + k];  // world up in the part frame
                }
                const float du = fP[0] * uP[0] + fP[1] * uP[1] + fP[2] * uP[2];
                for (int k = 0; k < 3; k++) fP[k] -= du * uP[k];
                const float l = std::sqrt(fP[0] * fP[0] + fP[1] * fP[1] + fP[2] * fP[2]);
                if (l > 0.2f) { for (int k = 0; k < 3; k++) g_tkFwdP[k] = fP[k] / l; g_tkFwdOk = true; }
                if (havePrev && prevF + 1 == g_frame) {
                    float Rt[9], dR[9];
                    m3tr(Rprev, Rt);
                    m3mul(R, Rt, dR);
                    if (matAngle(R, Rprev) < 0.05f) { memcpy(g_tkDR, dR, sizeof dR); g_tkDROk = true; }  // one game step of a sane size (under ~3 deg)
                }
            }
            memcpy(Rprev, R, sizeof Rprev);
            prevF = g_frame;
            havePrev = true;
            g_tkValid = true;
        }
        {   // is the vehicle standing still? (speed and turn rate of the cab, smoothed)
            const float dx = g_refWorld[0] - prevW[0], dy = g_refWorld[1] - prevW[1], dz = g_refWorld[2] - prevW[2];
            const float v = havePrevW && haveCab ? std::sqrt(dx * dx + dy * dy + dz * dz) * 90.0f : 1.0f;
            const float w = (havePrevW && haveCab ? matAngle(g_refPrev.R, g_refPrev2.R) : 1.0f) * 90.0f;  // rad/s
            g_cabSpdE = 0.9f * g_cabSpdE + 0.1f * (v > 20.0f ? 20.0f : v);
            g_cabTurnE = 0.9f * g_cabTurnE + 0.1f * (w > 5.0f ? 5.0f : w);
            g_cabStillN = (g_cabSpdE < 0.15f && g_cabTurnE < 0.03f) ? g_cabStillN + 1 : 0;
            memcpy(prevW, g_refWorld, sizeof prevW);
            havePrevW = true;
        }
        {   // vehicle orientation from the cab part (world <- part) * calibration; mouse look cannot move it
            float Rv[9];
            m3mul(cur.R, g_simC, Rv);
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 3; j++) g_simVeh[i * 3 + j] = Rv[j * 3 + i];
        }
        if (g_refCnt < 2) g_refCnt++;
        float Rcam[9], Rrt[9], Roff[9], q[4];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) Rcam[i * 3 + j] = g_simVg[j * 3 + i];  // camera orientation (world <- camera) = transpose of the view rotation
        m3tr(cur.R, Rrt);
        m3mul(Rrt, Rcam, Roff);
        {   // cab pose relative to the game camera of the same frame (used to carry it into the next frame)
            float Rct[9];
            m3tr(Rcam, Rct);
            m3mul(Rct, cur.R, g_lockRrel);
            for (int i = 0; i < 3; i++) g_lockTc[i] = Rct[i * 3 + 0] * cur.t[0] + Rct[i * 3 + 1] * cur.t[1] + Rct[i * 3 + 2] * cur.t[2];
        }
        matToQuat(Roff, q);
        // eye spot in the part frame: the game camera plus the swing-back the view applied (the game camera itself swings ~10 cm when the
        // head coupling turns it; learning that would make the lock fight the swing-back and the view slide after every head turn)
        const float te[3] = {cur.t[0] - g_dpW[0], cur.t[1] - g_dpW[1], cur.t[2] - g_dpW[2]};
        const float o[3] = {-(Rrt[0] * te[0] + Rrt[1] * te[1] + Rrt[2] * te[2]), -(Rrt[3] * te[0] + Rrt[4] * te[1] + Rrt[5] * te[2]),
                            -(Rrt[6] * te[0] + Rrt[7] * te[1] + Rrt[8] * te[2])};
        if (!g_lockInit) {
            memcpy(g_simC, Roff, sizeof Roff);  // calibration for the SimHub output: the camera frame at lock-in is taken as the vehicle frame
            memcpy(g_lockQoff, q, sizeof q);
            memcpy(g_lockO, o, sizeof o);
            g_lockInit = true;
        } else {
            // ~1.5 s average: keeps the slow relation between camera and vehicle, drops the fast shake. Only while the vehicle stands
            // still: when driving, the game's cockpit camera is not rigid in the cab (it lags and smooths over bumps and turns, up to
            // 15 degrees of pitch in the full game), and learning from it made the view follow that wobble.
            const bool still = g_cabStillN >= 45;
            {
                static int lastStill = -1, nLog = 0;
                if ((int)still != lastStill) {
                    lastStill = still;
                    if (nLog++ < 20) logf("cab lock: eye-in-cab learning %s (vehicle %s)", still ? "on" : "paused", still ? "standing still" : "moving");
                }
            }
            const float al = still ? 0.0093f : 0.0f;
            // Rotation: the camera rotation here has the head coupling taken out by an estimate that is off by a degree or two while the
            // head turns fast. Do not learn from those frames; follow quickly when the real mouse turned the camera.
            const float dIa = std::fabs(g_cplIa[0] - g_rotLockIaPrev);
            g_rotLockIaPrev = g_cplIa[0];
            float alR = g_realRecent > 0 ? 0.15f : ((dIa > 0.0015f || std::fabs(g_cplIa[0]) > 0.09f || std::fabs(g_cplIa[1]) > 0.09f || g_camJump) ? 0.0f : al);  // learn only with the head near straight ahead
            if (g_qoffHold) {  // v0.9.89: snapped to the cab's forward: keep it until the real mouse turns the camera
                if (g_realRecent > 0) { g_qoffHold = false; logf("cab lock: mouse turned the camera; view follows the game camera again"); }
                else alR = 0.0f;
            }
            if (q[0] * g_lockQoff[0] + q[1] * g_lockQoff[1] + q[2] * g_lockQoff[2] + q[3] * g_lockQoff[3] < 0.0f) for (int k = 0; k < 4; k++) q[k] = -q[k];
            if (g_realRecent == 0 && alR > 0.0f) {
                // v0.9.75: the slow learning only absorbs small drift. In the articulated wheel loader the game's cockpit camera does not
                // turn with the cab when steering, so after every turn the camera-in-cab relation was off by the turn and the learning
                // slowly turned the view back (1-2 s after stopping, over ~3 s). Loaders: no passive rotation learning at all; others:
                // only while the difference is under 3 degrees. A real mouse turn is still followed quickly (above).
                const float dq = q[0] * g_lockQoff[0] + q[1] * g_lockQoff[1] + q[2] * g_lockQoff[2] + q[3] * g_lockQoff[3];
                const float dAng = 2.0f * std::acos(dq > 1.0f ? 1.0f : dq);
                const bool loader = vehEffective() == 1;
                g_lockDbgQ = dAng * 57.2958f;
                if (loader || dAng > 0.052f) {
                    static int nSkip = 0;
                    static unsigned long long lastLog = 0;
                    if (dAng > 0.035f && nSkip < 20 && g_frame - lastLog > 900) {
                        nSkip++; lastLog = g_frame;
                        logf("cab lock: view rotation kept with the cab (game camera is %.1f deg off it%s; not learnt)", dAng * 57.2958f, loader ? ", loader" : "");
                    }
                    alR = 0.0f;
                }
            }
            for (int k = 0; k < 4; k++) g_lockQoff[k] = (1.0f - alR) * g_lockQoff[k] + alR * q[k];
            quatNormalize(g_lockQoff);
            {   // v0.9.76: the eye-spot learning also only absorbs small differences (the loader's game camera shifts in the cab when it bends)
                const float ddx = o[0] - g_lockO[0], ddy = o[1] - g_lockO[1], ddz = o[2] - g_lockO[2];
                const float dd = std::sqrt(ddx * ddx + ddy * ddy + ddz * ddz);
                float alO = al;
                const bool loaderO = vehEffective() == 1;  // v0.9.77: loaders learn no eye spot passively (even a 3 cm ease was felt)
                if (al > 0.0f && (dd > 0.04f || loaderO)) {
                    static int nSk = 0;
                    static unsigned long long lastL = 0;
                    if (dd > 0.01f && nSk < 20 && g_frame - lastL > 900) { nSk++; lastL = g_frame; logf("cab lock: eye spot kept in the cab (game camera is %.2f m off it%s; not learnt)", dd, loaderO ? ", loader" : ""); }
                    alO = 0.0f;
                }
                g_lockDbgO = dd;
                for (int k = 0; k < 3; k++) g_lockO[k] = (1.0f - alO) * g_lockO[k] + alO * o[k];
            }
        }
    }
    g_lockUse = g_lockInit && g_refTrkOk && g_refCnt >= 2 && g_refLost <= 8;
    g_cabDR = g_lockUse ? matAngle(g_refPrev.R, g_refPrev2.R) : -1.0f;
    g_simVehOk = g_lockUse;
    if (g_lockUse) {  // backup: the measured cab pose carried one frame on (used only when the game camera jumps against the cab)
        float Rt[9], dR[9];
        m3tr(g_refPrev2.R, Rt);
        m3mul(g_refPrev.R, Rt, dR);
        m3mul(dR, g_refPrev.R, g_refExt);
        if (matAngle(g_refExt, g_refPrev.R) > 0.1f) memcpy(g_refExt, g_refPrev.R, sizeof g_refExt);
    }
    if (g_lockUse) {
        // No prediction. The game moves the vehicle in uneven steps (a 3-frame pattern at 90 Hz), so extrapolating the cab pose from the
        // last two frames shook the cab against the view. The cab pose is kept relative to the game camera (measured last frame) and
        // carried into this frame by the game camera itself, which moves exactly with the cab in this frame's data.
        float dc[3];  // where the eye sits in the cab on average, as an offset from the game camera, in camera axes
        for (int i = 0; i < 3; i++)
            dc[i] = g_lockRrel[i * 3 + 0] * g_lockO[0] + g_lockRrel[i * 3 + 1] * g_lockO[1] + g_lockRrel[i * 3 + 2] * g_lockO[2] + g_lockTc[i];
        const float dl = std::sqrt(dc[0] * dc[0] + dc[1] * dc[1] + dc[2] * dc[2]);
        if (dl < 0.5f) for (int i = 0; i < 3; i++) g_lockD[i] = 0.5f * g_lockD[i] + 0.5f * dc[i];  // light smoothing against the part-position noise
    } else {
        for (int i = 0; i < 3; i++) g_lockD[i] *= 0.8f;
    }
}static int dxgiFromSdl(SDL_GPUTextureFormat f) {
    switch (f) {
        case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM: return 87;
        case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB: return 91;
        case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM: return 28;
        case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB: return 29;
        default: return 0;
    }
}
