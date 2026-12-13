// cockpit/cab_tracking.inl - cockpit lock reference candidates, and third person vehicle motion tracking.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// Eye-0 scene draw (240-byte block): keep it as a lock reference candidate when its Model looks like a rigid, uniformly
// scaled part near the camera.
static unsigned g_labAniso = 0;  // candidates with per-axis scale (this frame)

static void labSample(const float *f) {
    const bool tp = g_inVeh && g_cplMode == 0;  // vehicle, third person
    if (!tp && (g_labN >= kLabMax || !((g_posLock > 0) && g_inVeh))) {
        return;
    }
    if (tp && g_tpN >= 320 && g_labN >= kLabMax) {
        return;
    }
    const float c0[3] = {f[16], f[17], f[18]};
    const float c1[3] = {f[20], f[21], f[22]};
    const float c2[3] = {f[24], f[25], f[26]};
    const float t[3] = {f[28], f[29], f[30]};
    const float l0 = std::sqrt(c0[0] * c0[0] + c0[1] * c0[1] + c0[2] * c0[2]);
    const float l1 = std::sqrt(c1[0] * c1[0] + c1[1] * c1[1] + c1[2] * c1[2]);
    const float l2 = std::sqrt(c2[0] * c2[0] + c2[1] * c2[1] + c2[2] * c2[2]);
    // Parts may be scaled differently per axis (the full game builds machines from stretched boxes: an excavator's cab
    // parts never passed the old "same scale on all axes" test, so the lock only ever saw the undercarriage). Rigid =
    // orthogonal axes.
    if (l0 < 0.01f || l0 > 20.0f || l1 < 0.01f || l1 > 20.0f || l2 < 0.01f || l2 > 20.0f) {
        return;
    }
    const float d01 = (c0[0] * c1[0] + c0[1] * c1[1] + c0[2] * c1[2]) / (l0 * l1);
    const float d02 = (c0[0] * c2[0] + c0[1] * c2[1] + c0[2] * c2[2]) / (l0 * l2);
    const float d12 = (c1[0] * c2[0] + c1[1] * c2[1] + c1[2] * c2[2]) / (l1 * l2);
    if (std::fabs(d01) > 0.03f || std::fabs(d02) > 0.03f || std::fabs(d12) > 0.03f) {
        return;
    }
    if (std::fabs(l1 - l0) > 0.03f * l0 || std::fabs(l2 - l0) > 0.03f * l0) {
        g_labAniso++;
    }
    const float cx = c0[1] * c1[2] - c0[2] * c1[1];
    const float cy = c0[2] * c1[0] - c0[0] * c1[2];
    const float cz = c0[0] * c1[1] - c0[1] * c1[0];
    if (cx * c2[0] + cy * c2[1] + cz * c2[2] <= 0.0f) {
        return;  // mirrored
    }
    const float dist = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
    if (tp) {
        if (dist >= 1.5f && dist <= 25.0f && g_tpN < 320) {
            LabCand &q = g_tpC[g_tpN++];
            for (int j = 0; j < 3; j++) {
                q.R[0 + j * 3] = c0[j] / l0;
                q.R[1 + j * 3] = c1[j] / l1;
                q.R[2 + j * 3] = c2[j] / l2;
                q.t[j] = t[j];
            }
            q.l = l0;
        }
        if (g_labN >= kLabMax) {
            return;
        }
    }
    if (dist < 0.15f || dist > 3.0f) {
        return;
    }
    LabCand &c = g_labC[g_labN++];
    for (int j = 0; j < 3; j++) {
        c.R[0 + j * 3] = c0[j] / l0;
        c.R[1 + j * 3] = c1[j] / l1;
        c.R[2 + j * 3] = c2[j] / l2;
        c.t[j] = t[j];
    }  // columns = part axes in world
    c.l = l0;
    c.buf = g_labBuf;
    c.row = g_labRow;
}

// Once per frame, before the new camera: pick / track the reference part from last frame's candidates, update the slow
// camera-in-part-frame average, and predict the part's pose for the frame about to be rendered.
static void lockWhy(int w) {  // log why the cockpit lock is (not) acting whenever that changes
    static int last = -1;
    if (w == last) {
        return;
    }
    last = w;
    static const char *txt[] = {"off (lock set to 0 %)", "off (not in a vehicle)",
                                "searching for the cab reference part", "reference part found, locking in", "ACTIVE"};
    logf("cab lock: %s (frame %llu)", txt[w], static_cast<unsigned long long>(g_frame));
}

// Third person vehicle motion: match the rigid draws of this frame with the previous frame's (same size and
// orientation, nearby in world coordinates = camera position + camera-relative offset). Scenery does not move in world
// space, the vehicle's parts all move by the same displacement; the camera orbit cannot influence that. The
// displacement of the moving cluster is integrated into g_tpPos.
struct TpPrev {
    float R[9], w[3], l;
};

static TpPrev g_tpPrev[320];
static int g_tpPrevN = 0, g_tpRun = 0;
static bool g_tpPrevOk = false;
static float g_tpPos[3] = {0, 0, 0};
static float g_tpUp[3] = {0, 1, 0};  // the vehicle's up axis in world coordinates (level at the start of the tracking,
                                     // then turned by the parts' rotation)

static void tpTrack(int n) {
    if (!(g_inVeh && g_cplMode == 0)) {
        g_tpPrevOk = false;
        g_tpRun = 0;
        return;
    }
    static TpPrev cur[320];
    for (int i = 0; i < n; i++) {
        memcpy(cur[i].R, g_tpC[i].R, sizeof cur[i].R);
        for (int k = 0; k < 3; k++) {
            cur[i].w[k] = g_fpCam[k] + g_tpC[i].t[k];
        }
        cur[i].l = g_tpC[i].l;
    }
    float D[3] = {0, 0, 0};
    int nm = 0;
    int ni = 0;
    if (g_tpPrevOk) {
        static float dv[320][3];
        static float dvR[320][9];
        for (int i = 0; i < n; i++) {
            int best = -1;
            float bd = 0.6f;
            for (int j = 0; j < g_tpPrevN; j++) {
                if (std::fabs(cur[i].l - g_tpPrev[j].l) > 0.005f * cur[i].l) {
                    continue;
                }
                const float dx = cur[i].w[0] - g_tpPrev[j].w[0];
                const float dy = cur[i].w[1] - g_tpPrev[j].w[1];
                const float dz = cur[i].w[2] - g_tpPrev[j].w[2];
                const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (d < bd && matAngle(cur[i].R, g_tpPrev[j].R) < 0.1f) {
                    bd = d;
                    best = j;
                }
            }
            if (best < 0) {
                continue;
            }
            const float v0 = cur[i].w[0] - g_tpPrev[best].w[0];
            const float v1 = cur[i].w[1] - g_tpPrev[best].w[1];
            const float v2 = cur[i].w[2] - g_tpPrev[best].w[2];
            if (std::sqrt(v0 * v0 + v1 * v1 + v2 * v2) < 0.004f) {
                continue;  // static: scenery
            }
            dv[nm][0] = v0;
            dv[nm][1] = v1;
            dv[nm][2] = v2;
            {
                float Rt[9];
                m3tr(g_tpPrev[best].R, Rt);
                m3mul(cur[i].R, Rt, dvR[nm]);
            }  // rotation of the part since the last frame (world)
            nm++;
        }
        if (nm >= 3) {
            float med[3];
            for (int k = 0; k < 3; k++) {
                std::vector<float> c(nm);
                for (int i = 0; i < nm; i++) {
                    c[i] = dv[i][k];
                }
                std::nth_element(c.begin(), c.begin() + nm / 2, c.end());
                med[k] = c[nm / 2];
            }
            const float tol = std::fmax(0.02f, 0.35f * std::sqrt(med[0] * med[0] + med[1] * med[1] + med[2] * med[2]));
            float sum[3] = {0, 0, 0};
            float rs[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};
            for (int i = 0; i < nm; i++) {
                const float a = dv[i][0] - med[0];
                const float b = dv[i][1] - med[1];
                const float c = dv[i][2] - med[2];
                if (std::sqrt(a * a + b * b + c * c) < tol) {
                    ni++;
                    sum[0] += dv[i][0];
                    sum[1] += dv[i][1];
                    sum[2] += dv[i][2];
                    for (int k = 0; k < 9; k++) {
                        rs[k] += dvR[i][k];
                    }
                }
            }
            if (ni >= 3) {
                for (int k = 0; k < 3; k++) {
                    D[k] = sum[k] / static_cast<float>(ni);
                }
                // mean rotation (orthonormalised) turns the vehicle's up axis
                float c0[3] = {rs[0], rs[3], rs[6]};
                float c1[3] = {rs[1], rs[4], rs[7]};
                float const l0 = std::sqrt(c0[0] * c0[0] + c0[1] * c0[1] + c0[2] * c0[2]);
                if (l0 > 1e-3f) {
                    for (int k = 0; k < 3; k++) {
                        c0[k] /= l0;
                    }
                    const float d = c1[0] * c0[0] + c1[1] * c0[1] + c1[2] * c0[2];
                    for (int k = 0; k < 3; k++) {
                        c1[k] -= d * c0[k];
                    }
                    const float l1 = std::sqrt(c1[0] * c1[0] + c1[1] * c1[1] + c1[2] * c1[2]);
                    if (l1 > 1e-3f) {
                        for (int k = 0; k < 3; k++) {
                            c1[k] /= l1;
                        }
                        const float c2[3] = {c0[1] * c1[2] - c0[2] * c1[1], c0[2] * c1[0] - c0[0] * c1[2],
                                             c0[0] * c1[1] - c0[1] * c1[0]};
                        const float u[3] = {g_tpUp[0], g_tpUp[1], g_tpUp[2]};
                        float nu[3];
                        nu[0] = c0[0] * u[0] + c1[0] * u[1] + c2[0] * u[2];
                        nu[1] = c0[1] * u[0] + c1[1] * u[1] + c2[1] * u[2];
                        nu[2] = c0[2] * u[0] + c1[2] * u[1] + c2[2] * u[2];
                        for (int k = 0; k < 3; k++) {
                            g_tpUp[k] = nu[k];
                        }
                    }
                }
            }
        }
    }
    if (g_tpRun == 0) {
        for (int k = 0; k < 3; k++) {
            g_tpPos[k] = g_fpCam[k];
        }
        g_tpUp[0] = 0.0f;
        g_tpUp[1] = 1.0f;
        g_tpUp[2] = 0.0f;
    }
    {  // slow pull back toward level (rotation drift, and a start on a slope): about 40 s
        g_tpUp[1] += 0.00028f * (1.0f - g_tpUp[1]);
        g_tpUp[0] -= 0.00028f * g_tpUp[0];
        g_tpUp[2] -= 0.00028f * g_tpUp[2];
        const float ul = std::sqrt(g_tpUp[0] * g_tpUp[0] + g_tpUp[1] * g_tpUp[1] + g_tpUp[2] * g_tpUp[2]);
        if (ul > 1e-3f) {
            for (int k = 0; k < 3; k++) {
                g_tpUp[k] /= ul;
            }
        }
    }
    for (int k = 0; k < 3; k++) {
        g_tpPos[k] += D[k];
    }
    g_tpRun++;
    memcpy(g_tpPrev, cur, sizeof(TpPrev) * static_cast<size_t>(n));
    g_tpPrevN = n;
    g_tpPrevOk = n >= 3;
    if ((g_frame % 240) == 0) {
        logf("third person tracking: %d rigid draws, %d moving, %d agree, displacement %.3f m/frame", n, nm, ni,
             std::sqrt(D[0] * D[0] + D[1] * D[1] + D[2] * D[2]));
    }
}

// Third person logging (experiment): group the rigid draws by orientation and report which group could be the vehicle
// body.
static void tpAnalyse() {
    const int n = g_tpN;
    g_tpN = 0;
    g_tpBodyN = 0;
    g_tpBodyDist = 0.0f;
    tpTrack(n);
    if (!(g_inVeh && g_cplMode == 0) || n < 3) {
        return;
    }
    int cnt[320];
    int used[320];
    float dist[320];
    for (int i = 0; i < n; i++) {
        cnt[i] = 0;
        used[i] = 0;
        dist[i] =
            std::sqrt(g_tpC[i].t[0] * g_tpC[i].t[0] + g_tpC[i].t[1] * g_tpC[i].t[1] + g_tpC[i].t[2] * g_tpC[i].t[2]);
        for (int j = 0; j < n; j++) {
            float tr = 0.0f;
            for (int k = 0; k < 9; k++) {
                tr += g_tpC[i].R[k] * g_tpC[j].R[k];
            }
            if (tr > 2.9985f) {
                cnt[i]++;  // within ~1.5 degrees
            }
        }
    }

    struct Grp {
        int n, rep;
        float dmin, dmax, dsum;
        bool axis;
    };

    Grp gr[4];
    int ng = 0;
    for (int pass = 0; pass < 4; pass++) {
        int best = -1;
        for (int i = 0; i < n; i++) {
            if ((used[i] == 0) && (best < 0 || cnt[i] > cnt[best])) {
                best = i;
            }
        }
        if (best < 0 || cnt[best] < 3) {
            break;
        }
        Grp &g = gr[ng++];
        g.n = 0;
        g.rep = best;
        g.dmin = 1e9f;
        g.dmax = 0.0f;
        g.dsum = 0.0f;
        for (int j = 0; j < n; j++) {
            float tr = 0.0f;
            for (int k = 0; k < 9; k++) {
                tr += g_tpC[best].R[k] * g_tpC[j].R[k];
            }
            if (tr > 2.9985f) {
                used[j] = 1;
                g.n++;
                g.dsum += dist[j];
                if (dist[j] < g.dmin) {
                    g.dmin = dist[j];
                }
                if (dist[j] > g.dmax) {
                    g.dmax = dist[j];
                }
            }
        }
        const float *R = g_tpC[best].R;
        g.axis = true;
        for (int c = 0; c < 3; c++) {  // every part axis lies along a world axis
            const float a0 = std::fabs(R[0 * 3 + c]);
            const float a1 = std::fabs(R[1 * 3 + c]);
            const float a2 = std::fabs(R[2 * 3 + c]);
            if (std::fmax(a0, std::fmax(a1, a2)) < 0.995f) {
                g.axis = false;
            }
        }
    }
    const float expect =
        g_pivR > 2.0f ? g_pivR : g_camF27;  // expected camera-to-vehicle distance: the learned orbit radius when known
    int body = -1;
    for (int k = 0; k < ng; k++) {  // vehicle body candidate: a sizeable group, not axis aligned, whose mean distance
                                    // is closest to the chase distance
        if (gr[k].n < 4 || gr[k].axis) {
            continue;
        }
        if (body < 0 || std::fabs(gr[k].dsum / static_cast<float>(gr[k].n) - expect) <
                            std::fabs(gr[body].dsum / static_cast<float>(gr[body].n) - expect)) {
            body = k;
        }
    }
    if (body >= 0) {
        g_tpBodyN = gr[body].n;
        g_tpBodyDist = gr[body].dsum / static_cast<float>(gr[body].n);
    }
    if ((g_frame % 240) == 0) {
        logf(
            "third person parts: %d rigid draws 1.5-25 m, expected distance %.2f m (orbit radius %.2f, chase parameter %.2f), %d groups",
            n, expect, g_pivR, g_camF27, ng);
        for (int k = 0; k < ng; k++) {
            logf("  group %d: %d draws, distance %.2f..%.2f m (mean %.2f), %s%s", k, gr[k].n, gr[k].dmin, gr[k].dmax,
                 gr[k].dsum / static_cast<float>(gr[k].n), gr[k].axis ? "axis aligned (scenery-like)" : "tilted",
                 k == body ? "  <- vehicle body candidate" : "");
        }
        if (body < 0) {
            logf("  no vehicle body candidate");
        }
    }
}
