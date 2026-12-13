// render/draw_blocks.inl - per-draw and vehicle part blocks.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// Per-draw block (240 bytes): floats 0..15 = baked MVP = M * Model, floats 16..31 = Model (camera-relative).
static bool drawBlockMatchesM(const float *f) {
    float mag = 0.0f;
    float err = 0.0f;
    for (int c = 0; c < 4; c++) {
        for (int r = 0; r < 4; r++) {
            float acc = 0.0f;
            for (int j = 0; j < 4; j++) {
                acc += g_M[4 * j + r] * f[16 + 4 * c + j];
            }
            err = std::fmax(err, std::fabs(acc - f[4 * c + r]));
            mag = std::fmax(mag, std::fabs(f[4 * c + r]));
        }
    }
    return err <= 1e-3f + 1e-4f * mag;
}

static bool patchDrawBlock(float *f) {
    if (!g_haveM || !drawBlockMatchesM(f)) {
        return false;
    }
    for (int k = 0; k < 4; k++) {
        f[12 + k] -= g_D[k];
    }
    return true;
}

// Full game: the vehicle body is drawn by part_vs from a storage buffer of 96-byte rows (3x4 transform, rows;
// camera-relative translation, then colour data), so its pieces never show up as 240-byte draw blocks and the cab lock
// only saw a few loose parts (levers, the loader boom, the dump bed) and drifted with them. The rows are read as the
// game uploads them: the buffer bound while the part block is pushed is the row buffer, uploads into it are remembered
// by transfer buffer, and that transfer buffer's bytes are copied when the game unmaps it the next time. The rows near
// the camera feed the cab lock like draw blocks.
struct TbSpan {
    Uint32 lo = 0xffffffffu, hi = 0;
    std::vector<unsigned char> snap;
    Uint32 snapLo = 0;
    bool snapOk = false;
};

static std::unordered_map<SDL_GPUTransferBuffer *, void *> g_tbPtr;   // mapped transfer buffers
static std::unordered_map<SDL_GPUTransferBuffer *, TbSpan> g_tbPart;  // transfer buffers that feed the part rows

// The game draws parts from more than one row buffer in a frame (two in the full game), so each is tracked on its own.
struct PartBuf {
    SDL_GPUBuffer *b = nullptr;
    std::vector<float> rows;
    unsigned long long frame = 0, fed = ~0ull;
    unsigned long long used = 0;  // v0.9.95: last frame a part block was drawn from this buffer
    // per row: where the camera sits in the row's own frame, how fast that point moves (m per frame, smoothed), samples
    std::vector<float> pc, rate;
    std::vector<int> nS;
    size_t nRows = 0;
};

static float g_partThr = 0.0035f;  // eye-point rate (m per frame) under which a part row counts as cab
static int g_excavN = 0;           // frames in a row with the upper body swung far round against the tracks
// v0.9.95: the game makes new row buffers as you drive around the map (8 by frame ~9100 in a 90 Hz test). Only the
// first 8 were ever tracked, so from then on the cab's rows were not read: no exact cab pose for this frame ("0 of 0
// parts used now") and the view fell back to the step prediction, which turns unevenly. A new buffer now takes the slot
// unused for longest (over 2 s).
static const int PB_MAX = 16;
static PartBuf g_pb[PB_MAX];
static int g_pbN = 0;
static SDL_GPUBuffer *g_lastVsb = nullptr;
static int g_partNear = 0;

static PartBuf *partBufFind(SDL_GPUBuffer const *b) {
    for (int i = 0; i < g_pbN; i++) {
        if (g_pb[i].b == b) {
            return &g_pb[i];
        }
    }
    return nullptr;
}

// v0.9.85: the cab pose (world <- cab, position relative to this frame's game camera) from the cab group's rows
// uploaded THIS frame. Each row gives a cab pose through its member's fixed place in the cab; the estimates must agree
// (0.2 deg, 1.2 cm) with their average, else nothing is returned and the caller keeps the prediction.
static bool cabNowSolve(float Rout[9], float gout[3], int &nUsed) {
    nUsed = 0;
    if (g_cfN < 3) {
        return false;
    }
    static float q[48][4];
    static float gg[48][3];
    float qref[4] = {0, 0, 0, 0};
    int n = 0;
    for (int k = 0; k < g_cfN; k++) {
        const CabRow &cr = g_cfRows[k];
        if (cr.buf < 0 || cr.buf >= g_pbN || cr.m < 0 || cr.m >= g_memN) {
            continue;
        }
        const PartBuf &pb = g_pb[cr.buf];
        if (pb.frame != g_frame || static_cast<size_t>(cr.row + 1) * 24 > pb.rows.size()) {
            continue;  // not uploaded yet this frame
        }
        const CabMember &mb = g_mem[cr.m];
        if (mb.off) {
            continue;
        }
        const float *r = &pb.rows[static_cast<size_t>(cr.row) * 24];
        float l[3];
        float R[9];
        for (int j = 0; j < 3; j++) {
            l[j] = std::sqrt(r[j] * r[j] + r[4 + j] * r[4 + j] + r[8 + j] * r[8 + j]);
        }
        if (std::fabs(l[0] - mb.l) >= 0.005f * mb.l || l[1] < 0.01f || l[2] < 0.01f) {
            continue;  // another part sits in this row now
        }
        for (int j = 0; j < 3; j++) {
            R[j * 3 + 0] = r[4 * j + 0] / l[0];
            R[j * 3 + 1] = r[4 * j + 1] / l[1];
            R[j * 3 + 2] = r[4 * j + 2] / l[2];
        }
        const float t[3] = {r[3], r[7], r[11]};
        float Rmt[9];
        float Rc[9];
        m3tr(mb.Rm, Rmt);
        m3mul(R, Rmt, Rc);
        if (matAngle(Rc, g_cabMeasR) >= 0.07f) {
            continue;  // far from last frame's cab (4 deg): not this part
        }
        matToQuat(Rc, q[n]);
        if (n == 0) {
            memcpy(qref, q[0], sizeof qref);
        } else if (q[n][0] * qref[0] + q[n][1] * qref[1] + q[n][2] * qref[2] + q[n][3] * qref[3] < 0.0f) {
            for (int c = 0; c < 4; c++) {
                q[n][c] = -q[n][c];
            }
        }
        for (int c = 0; c < 3; c++) {
            gg[n][c] = t[c] - (Rc[c * 3 + 0] * mb.o[0] + Rc[c * 3 + 1] * mb.o[1] + Rc[c * 3 + 2] * mb.o[2]);
        }
        n++;
    }
    if (n < 3 || n * 2 < g_cfN) {
        return false;
    }
    float qa[4] = {0, 0, 0, 0};
    float ga[3] = {0, 0, 0};
    for (int i = 0; i < n; i++) {
        for (int c = 0; c < 4; c++) {
            qa[c] += q[i][c];
        }
        for (int c = 0; c < 3; c++) {
            ga[c] += gg[i][c];
        }
    }
    quatNormalize(qa);
    for (int c = 0; c < 3; c++) {
        ga[c] /= static_cast<float>(n);
    }
    for (int i = 0; i < n; i++) {
        const float d = std::fabs(q[i][0] * qa[0] + q[i][1] * qa[1] + q[i][2] * qa[2] + q[i][3] * qa[3]);
        const float ang = 2.0f * std::acos(d > 1.0f ? 1.0f : d);
        const float dx = gg[i][0] - ga[0];
        const float dy = gg[i][1] - ga[1];
        const float dz = gg[i][2] - ga[2];
        if (ang > 0.0035f || dx * dx + dy * dy + dz * dz > 0.012f * 0.012f) {
            return false;
        }
    }
    quatToMat(qa, Rout);
    memcpy(gout, ga, sizeof ga);
    nUsed = n;
    return true;
}

static void partFeed(PartBuf &pb) {  // once per frame and buffer, at its first part draw: rows near the camera become
                                     // cab lock candidates
    if (pb.fed == g_frame) {
        return;
    }
    pb.fed = g_frame;
    if (pb.frame + 1 < g_frame || pb.rows.empty()) {
        return;  // not uploaded this frame (or the last)
    }
    const int before = g_labN;
    float f[32];
    const size_t n = pb.rows.size() / 24;
    // Excavator: its upper body turns on the tracks, and the tracks' rows used to win the cab lock while the game
    // camera swung round with the cab, so the view drifted. In a vehicle only rows the camera stays put in (the eye
    // point in the row's own frame) are fed: tracks under a swinging cab, a loader's other half, wheels, booms and
    // buckets move against the eye.
    if (pb.nRows != n) {
        pb.nRows = n;
        pb.pc.assign(n * 3, 0.0f);
        pb.rate.assign(n, 0.05f);
        pb.nS.assign(n, 0);
    }
    int nNear = 0;
    int nSteady = 0;
    int nSwung = 0;
    float stYaw = 0.0f;
    bool haveSt = false;
    static unsigned char skip[4096];
    for (size_t i = 0; i < n && i < 4096; i++) {
        skip[i] = 1;
        const float *r = &pb.rows[i * 24];
        const float tx = r[3];
        const float ty = r[7];
        const float tz = r[11];
        if (!(tx * tx + ty * ty + tz * tz < 25.0f * 25.0f)) {
            pb.nS[i] = 0;
            continue;
        }
        nNear++;
        float pc[3];
        for (int j = 0; j < 3; j++) {
            const float cx = r[j];
            const float cy = r[4 + j];
            const float cz = r[8 + j];
            const float l2 = cx * cx + cy * cy + cz * cz;
            pc[j] = l2 > 1e-8f ? -(cx * tx + cy * ty + cz * tz) / l2 : 0.0f;
        }
        float *q = &pb.pc[i * 3];
        if (pb.nS[i] > 0) {
            const float dx = pc[0] - q[0];
            const float dy = pc[1] - q[1];
            const float dz = pc[2] - q[2];
            const float dm = std::fmin(0.05f, std::sqrt(dx * dx + dy * dy + dz * dz));
            pb.rate[i] = pb.nS[i] == 1 ? dm : 0.8f * pb.rate[i] + 0.2f * dm;
        }
        q[0] = pc[0];
        q[1] = pc[1];
        q[2] = pc[2];
        if (pb.nS[i] < 1000) {
            pb.nS[i]++;
        }
        skip[i] = 2;  // near, rate updated
    }
    // The game camera is not rigid in every cab: while an excavator swings it slides ~0.75 m/s inside the cab (its
    // rotation is smoothed and the position follows it), so a fixed limit threw the cab out with the tracks (which move
    // 5 m/s or more against the eye). Steady is relative to the steadiest parts: under 2.5x the 15th percentile of the
    // near rows' rates.
    static float rs[4096];
    int nr = 0;
    for (size_t i = 0; i < n && i < 4096; i++) {
        if (skip[i] == 2 && pb.nS[i] >= 5) {
            rs[nr++] = pb.rate[i];
        }
    }
    float thr = 0.0035f;
    if (nr >= 4) {
        const int k = nr * 15 / 100;
        std::nth_element(rs, rs + k, rs + nr);
        thr = std::fmax(0.0035f, std::fmin(0.03f, 2.5f * rs[k]));
    }
    // Excavator: the cab and the track frame both move ~0.8 m/s against the eye while it swings; only the track links
    // and the arm run far faster. Keep both frames (the cab lock tells them apart by which one turns with the camera).
    if (vehEffective() == 4) {
        thr = 0.03f;
    }
    g_partThr = thr;
    for (size_t i = 0; i < n && i < 4096; i++) {
        if (skip[i] != 2) {
            continue;
        }
        skip[i] = 1;
        const float *r = &pb.rows[i * 24];
        const bool steady = pb.nS[i] >= 5 && pb.rate[i] < thr;
        if (steady) {
            nSteady++;
        }
        if (!g_inVeh || steady) {
            skip[i] = 0;
        }
        // swing check: rows that stand upright (tracks, not spinning wheels) against the steady rows' heading
        const float ux = r[1];
        const float uy = r[5];
        const float uz = r[9];
        const float ul = std::sqrt(ux * ux + uy * uy + uz * uz);
        if (ul > 1e-4f && std::fabs(uy) / ul > 0.95f) {
            const float yaw = std::atan2(r[8], r[0]);
            if (steady && !haveSt) {
                stYaw = yaw;
                haveSt = true;
            } else if (!steady && pb.nS[i] >= 5 && pb.rate[i] > std::fmax(0.006f, 2.0f * thr) && haveSt) {
                float dy = yaw - stYaw;
                while (dy > 3.14159265f) {
                    dy -= 6.2831853f;
                }
                while (dy < -3.14159265f) {
                    dy += 6.2831853f;
                }
                if (std::fabs(dy) > 1.05f) {
                    nSwung++;
                }
            }
        }
    }
    // No steady row at all is more likely the rows being reordered than the whole machine moving against the eye: feed
    // them all.
    const bool allSkip = g_inVeh && nNear > 0 && nSteady == 0;
    if (g_inVeh) {
        g_excavN = nSwung >= 3 ? g_excavN + 1 : 0;
        if (g_excavN == 45 && !g_excavSeen) {
            g_excavSeen = true;
            logf(
                "vehicle: the cab swings round on its tracks (%d upright parts turned more than 60 deg against it): excavator",
                nSwung);
        }
    }
    static int loggedF = 0;
    if (g_inVeh && loggedF < 24 && (g_frame % 450) == 0 && nNear > 0) {
        loggedF++;
        logf(
            "part rows: buffer %d, %d near rows, %d move against the eye point (over %.2f m/s) and are left out of the cab lock%s",
            static_cast<int>(&pb - g_pb) + 1, nNear, nNear - nSteady, thr * 90.0f,
            allSkip ? " (none steady: all used)" : "");
    }
    // nearest rows first: the candidate list holds 256, and the game lists the undercarriage before the cab
    static int ordF[4096];
    int nf = 0;
    for (size_t i = 0; i < n && i < 4096; i++) {
        if (!((skip[i] != 0u) && !(allSkip && pb.nS[i] > 0))) {
            ordF[nf++] = static_cast<int>(i);
        }
    }
    std::sort(ordF, ordF + nf, [&pb](int x, int y) {
        const float *a = &pb.rows[static_cast<size_t>(x) * 24];
        const float *b = &pb.rows[static_cast<size_t>(y) * 24];
        return a[3] * a[3] + a[7] * a[7] + a[11] * a[11] < b[3] * b[3] + b[7] * b[7] + b[11] * b[11];
    });
    for (int oi = 0; oi < nf; oi++) {
        const size_t i = static_cast<size_t>(ordF[oi]);
        const float *r = &pb.rows[i * 24];
        const float tx = r[3];
        const float ty = r[7];
        const float tz = r[11];
        // columns of the 3x3: column j = (row0[j], row1[j], row2[j])
        for (int j = 0; j < 3; j++) {
            f[16 + 4 * j + 0] = r[j];
            f[16 + 4 * j + 1] = r[4 + j];
            f[16 + 4 * j + 2] = r[8 + j];
            f[16 + 4 * j + 3] = 0.0f;
        }
        f[28] = tx;
        f[29] = ty;
        f[30] = tz;
        f[31] = 1.0f;
        g_labBuf = static_cast<int>(&pb - g_pb);
        g_labRow = static_cast<int>(i);
        labSample(f);
        g_labBuf = g_labRow = -1;
    }
    g_partNear = g_labN - before;
    static int logged = 0;
    if (logged < 6 && g_partNear > 0 && (g_frame % 600) == 0) {
        logged++;
        logf("part rows: buffer %d, %zu rows uploaded, %d near the camera used by the cab lock",
             static_cast<int>(&pb - g_pb) + 1, n, g_partNear);
    }
}

// Full game: vehicle / machine parts (part_vs) are drawn instanced with their own 80-byte block {viewProj, uint4 base}
// in vertex slot 0. Its viewProj is a copy of the camera's; replace it with this eye's. (The shadow variant carries a
// light matrix, which does not match and is left alone.)
static bool patchPartBlockXR(float *f) {
    if (!g_haveM) {
        return false;
    }
    float err = 0.0f;
    float mag = 0.0f;
    for (int k = 0; k < 16; k++) {
        err = std::fmax(err, std::fabs(f[k] - g_M[k]));
        mag = std::fmax(mag, std::fabs(g_M[k]));
    }
    const bool ok = err <= 1e-4f + 1e-5f * mag;
    static int logged = 0;
    if (logged < 2 && (ok || logged == 0)) {
        logged = ok ? 2 : 1;
        logf("part block (80 bytes): viewProj %s the camera's (max difference %.6f)", ok ? "matches" : "does NOT match",
             err);
    }
    if (!ok) {
        return false;
    }
    PartBuf *pb = g_lastVsb ? partBufFind(g_lastVsb) : nullptr;
    if (g_lastVsb && !pb) {
        if (g_pbN < PB_MAX) {
            pb = &g_pb[g_pbN++];
            pb->b = g_lastVsb;
            logf("part rows: row buffer %d (%p) found", g_pbN, reinterpret_cast<void *>(g_lastVsb));
        } else {
            int old = 0;
            for (int i = 1; i < g_pbN; i++) {
                if (g_pb[i].used < g_pb[old].used) {
                    old = i;
                }
            }
            if (g_pb[old].used + 180 < g_frame) {
                static int nLog = 0;
                if (nLog++ < 40) {
                    logf("part rows: row buffer %p takes slot %d (its buffer unused for %llu frames)",
                         reinterpret_cast<void *>(g_lastVsb), old + 1, g_frame - g_pb[old].used);
                }
                g_pb[old] = PartBuf();
                pb = &g_pb[old];
                pb->b = g_lastVsb;
                g_cfN = 0;  // the cab group's rows may point into that slot; set again by the next cab solve
            }
        }
    }
    if (pb) {
        pb->used = g_frame;
    }
    if (pb && ((g_xrOk && g_xrFrameValid) || observeOnly()) && g_eye == 0) {
        partFeed(*pb);
    }
    memcpy(f, g_Mnew, 16 * sizeof(float));
    return true;
}

static bool patchDrawBlockXR(float *f) {
    if (!g_haveM || !drawBlockMatchesM(f)) {
        return false;
    }
    float out[16];
    for (int c = 0; c < 4; c++) {
        for (int r = 0; r < 4; r++) {
            float acc = 0.0f;
            for (int j = 0; j < 4; j++) {
                acc += g_Mnew[4 * j + r] * f[16 + 4 * c + j];
            }
            out[4 * c + r] = acc;
        }
    }
    memcpy(f, out, sizeof out);
    return true;
}
