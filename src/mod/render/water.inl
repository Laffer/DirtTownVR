// render/water.inl - per-eye camera state and the water fix: water pipelines, diagnostics, the rebased fragment camera.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
static float g_vwOff[2][3], g_vwVe[2][9], g_vwEyeP[2][3],
    g_vwEyeQ[2][4];  // v0.10.0: per eye: game camera -> eye (world axes), view rotation, headset pose
static unsigned long long g_vwFrame[2] = {~0ull, ~0ull};
static float g_eyeOffW[2][3];  // world offset of each eye from the game camera (0 where camWorld is already moved)
static std::vector<float> g_fragCam[2];  // the patched camera block last pushed to fragment slot 0, per eye
static std::unordered_set<SDL_GPUShader *> g_waterFs;
static std::unordered_set<SDL_GPUGraphicsPipeline *> g_waterPipe;
// Water diagnostics: water draws and instances (visible water cells, culled by the game against its own camera) per
// frame.
static SDL_GPURenderPass *g_waterPass = nullptr;
static unsigned g_wDraws = 0, g_wInst = 0, g_wPrevInst = 0, g_wMin = ~0u, g_wMax = 0, g_wFrames = 0, g_wDropLogs = 0,
                g_wDMin = ~0u, g_wDMax = 0;

static void waterDraw(SDL_GPURenderPass const *a, Uint32 inst) {
    if (a && a == g_waterPass) {
        g_wDraws++;
        g_wInst += inst;
    }
}

static void waterFrameEnd() {
    if (g_wInst < g_wMin) {
        g_wMin = g_wInst;
    }
    if (g_wInst > g_wMax) {
        g_wMax = g_wInst;
    }
    if (g_wDraws < g_wDMin) {
        g_wDMin = g_wDraws;
    }
    if (g_wDraws > g_wDMax) {
        g_wDMax = g_wDraws;
    }
    g_wFrames++;
    if (g_wDropLogs < 60 && g_wPrevInst >= 8 && g_wInst * 2 < g_wPrevInst) {
        g_wDropLogs++;
        logf("water: visible cells dropped %u -> %u (frame %llu, %s, eye offset from the game camera %.2f %.2f %.2f m)",
             g_wPrevInst, g_wInst, static_cast<unsigned long long>(g_frame),
             g_inVeh ? "in a vehicle" : (g_fpValid ? "first person" : "on foot"), g_eyeOffW[0][0], g_eyeOffW[0][1],
             g_eyeOffW[0][2]);
    }
    if (g_wFrames >= 450) {
        static int n = 0;
        if (n++ < 60 && g_wDMax > 0) {
            logf("water: last 5 s %u..%u water draws, %u..%u instances (visible cells) per frame (%s)", g_wDMin,
                 g_wDMax, g_wMin, g_wMax, g_inVeh ? "in a vehicle" : (g_fpValid ? "first person" : "on foot"));
        }
        g_wFrames = 0;
        g_wMin = ~0u;
        g_wMax = 0;
        g_wDMin = ~0u;
        g_wDMax = 0;
    }
    g_wPrevInst = g_wInst;
    g_wDraws = 0;
    g_wInst = 0;
}

static void waterBlock(const float *src, size_t nfl, int eye, float *out) {
    memcpy(out, src, nfl * sizeof(float));
    const float *e = g_eyeOffW[eye & 1];
    out[64] += e[0];
    out[65] += e[1];
    out[66] += e[2];
    for (int r = 0; r < 4; r++) {
        out[12 + r] += out[r] * e[0] + out[4 + r] * e[1] + out[8 + r] * e[2];
    }
    static int logged = 0;
    if (logged < 3 && (e[0] != 0.0f || e[1] != 0.0f || e[2] != 0.0f) && (g_frame % 300) == 0) {
        logged++;
        logf("water: camera block rebased onto eye %d (offset from the game camera %.2f %.2f %.2f m)", eye, e[0], e[1],
             e[2]);
    }
}

static void fragCamStore(int eye, const float *f, Uint32 len) {
    g_fragCam[eye & 1].assign(f, f + len / 4);
}
