// diagnostics/frame_timing.inl - frame timing and the performance log.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---- frame timing: where the time of a frame goes (game CPU, the mod, GPU) ----
static double qpcNow() {
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return static_cast<double>(q.QuadPart);
}

static double qpcToMs(double d) {
    static double f = 0;
    if (f == 0) {
        LARGE_INTEGER q;
        QueryPerformanceFrequency(&q);
        f = static_cast<double>(q.QuadPart);
    }
    return d * 1000.0 / f;
}

static unsigned long long g_tfN = 0;  // frame counter for timing (frame begins when the headset releases the game)
static double g_tfStart = 0;          // QPC when this frame's CPU work began
static double g_tfAcq = 0, g_tfSub = 0,
              g_tfRep = 0;  // ms spent this frame in swapchain acquire, SDL submit, right-eye replay

struct TfRec {
    unsigned long long n = ~0ull;
    float cpu{}, acq{}, sub{}, rep{}, modEnd{}, wait{};
    unsigned draws{}, ops{};
    float head{};
    int veh{};
    float ef[5]{};
    float dt{};
    int menu{};
};

static double g_efLast[5] = {0, 0, 0, 0, 0};  // the last vrxr::endFrame split (see vrxr::endFrameTimes)
static TfRec g_tfRing[16];
static FILE *g_tfCsv = nullptr;
static int g_tfLines = 0;

struct TfAcc {
    int n = 0, gn = 0, cpuOver = 0, gpuOver = 0, frameOver = 0;
    double cpu = 0, cpuMax = 0, acq = 0, sub = 0, rep = 0, modEnd = 0, ef[5] = {0, 0, 0, 0, 0},
           efMax[5] = {0, 0, 0, 0, 0}, gpu = 0, gpuMax = 0, busy = 0, after = 0, afterMax = 0;
};

static TfAcc g_tfAcc;

static void tfBegin() {  // the headset released the game: a new frame's CPU work starts now
    g_tfN++;
    const double now = qpcNow();
    const double P = vrxr::displayPeriodMs();
    if (g_tfStart > 0 && P > 1.0 && qpcToMs(now - g_tfStart) > 1.5 * P) {
        g_tfAcc.frameOver++;  // a headset frame was missed
    }
    g_tfStart = now;
    g_tfAcq = g_tfSub = g_tfRep = 0;
    vrxr::gpuMark(0, g_tfN);
}

static void tfPoll(double P) {  // finished GPU frames: write their row, add them to the per-second summary
    vrxr::GpuTime gt;
    while (vrxr::gpuPoll(gt)) {
        const TfRec &r = g_tfRing[gt.frame % 16];
        if (r.n != gt.frame) {
            continue;
        }
        const float gpu = static_cast<float>(qpcToMs(gt.endQpc - gt.startQpc));
        const float busy = static_cast<float>(std::fmax(
            0.0, qpcToMs(gt.startQpc - gt.markQpc[0])));  // GPU still working on earlier frames when this one began
        const float after = static_cast<float>(
            qpcToMs(gt.endQpc - gt.markQpc[1]));  // GPU finished this long after the CPU submitted the last work
        TfAcc &a = g_tfAcc;
        a.gn++;
        a.gpu += gpu;
        a.gpuMax = std::fmax(a.gpuMax, static_cast<double>(gpu));
        g_hudGpuMs += 0.1f * (gpu - g_hudGpuMs);
        a.busy += busy;
        a.after += after;
        a.afterMax = std::fmax(a.afterMax, static_cast<double>(after));
        if (P > 1.0 && gpu > P) {
            a.gpuOver++;
        }
        if (g_tfCsv && g_tfLines < 200000) {
            fprintf(
                g_tfCsv,
                "%llu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%u,%u,%.1f,%d,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%d\n",
                gt.frame, r.cpu, r.acq, r.sub, r.rep, r.modEnd, r.wait, gpu, busy, after, r.draws, r.ops, r.head, r.veh,
                r.ef[0], r.ef[1], r.ef[2], r.ef[3], r.ef[4], r.dt, r.menu);
            if ((++g_tfLines % 90) == 0) {
                fflush(g_tfCsv);
            }
        }
    }
}

static void tfSummary(double P) {  // once per perf log line
    TfAcc &a = g_tfAcc;
    if (a.n == 0) {
        return;
    }
    const double n = a.n;
    const double gn = a.gn > 0 ? a.gn : 1;
    const double cpu = a.cpu / n;
    const double gpu = a.gpu / gn;
    const double after = a.after / gn;
    const char *verdict = "headroom";
    if (a.frameOver > 0 || cpu > 0.9 * P || gpu > 0.9 * P) {
        if (after > 0.35 * P && gpu > 0.8 * P) {
            verdict = "GPU-bound (the GPU is still busy long after the CPU is done)";
        } else if (cpu > 0.85 * P) {
            verdict = "CPU-bound (the game thread needs most of the frame)";
        } else {
            verdict = "at the limit (mixed)";
        }
    }
    logf(
        "timing: cpu %.1f ms (max %.1f) = acquire %.1f + submit %.1f + right-eye replay %.1f + vr end %.1f + game; gpu %.1f ms (max %.1f), gpu busy with older frames %.1f, gpu done %.1f ms after cpu (max %.1f); "
        "over %.1f ms: cpu %d, gpu %d, missed %d of %d frames -> %s",
        cpu, a.cpuMax, a.acq / n, a.sub / n, a.rep / n, a.modEnd / n, gpu, a.gpuMax, a.busy / gn, after, a.afterMax, P,
        a.cpuOver, a.gpuOver, a.frameOver, a.n, verdict);
    logf(
        "timing: vr end split (avg / max ms): swapchain acquire+wait %.1f / %.1f, waiting for the GPU (command allocator) %.1f / %.1f, release %.1f / %.1f, xrEndFrame %.1f / %.1f, whole hand-off %.1f / %.1f",
        a.ef[0] / n, a.efMax[0], a.ef[1] / n, a.efMax[1], a.ef[2] / n, a.efMax[2], a.ef[3] / n, a.efMax[3], a.ef[4] / n,
        a.efMax[4]);
    a = TfAcc();
}

static void tfEnd(double tEntry, double tBeforeWait,
                  double P) {  // called when the frame was submitted, before the headset wait
    const unsigned long long n = g_tfN;
    TfRec &r = g_tfRing[n % 16];
    r.n = n;
    r.cpu = static_cast<float>(qpcToMs(tEntry - g_tfStart));
    r.acq = static_cast<float>(g_tfAcq);
    r.sub = static_cast<float>(g_tfSub);
    r.rep = static_cast<float>(g_tfRep);
    r.modEnd = static_cast<float>(qpcToMs(tBeforeWait - tEntry));
    g_hudCpuMs += 0.1f * (r.cpu + r.modEnd - g_hudCpuMs);
    r.dt = g_hudLastDt;
    r.menu = g_panelOpen ? 1 : (g_perfHud ? 2 : 0);
    r.wait = static_cast<float>(vrxr::waitMs());
    r.draws = g_tfDraws;
    r.ops = g_tfOps;
    r.head = std::atan2(-g_xe[0].Q[2], g_xe[0].Q[8]) * 57.29578f;
    r.veh = g_inVeh ? 1 : 0;
    for (int i = 0; i < 5; i++) {
        r.ef[i] = static_cast<float>(g_efLast[i]);
    }
    TfAcc &a = g_tfAcc;
    a.n++;
    a.cpu += r.cpu;
    a.cpuMax = std::fmax(a.cpuMax, static_cast<double>(r.cpu));
    a.acq += r.acq;
    a.sub += r.sub;
    a.rep += r.rep;
    a.modEnd += r.modEnd;
    for (int i = 0; i < 5; i++) {
        a.ef[i] += r.ef[i];
        a.efMax[i] = std::fmax(a.efMax[i], static_cast<double>(r.ef[i]));
    }
    if (P > 1.0 && r.cpu + r.modEnd > P) {
        a.cpuOver++;
    }
    if (!g_tfCsv && g_diag) {
        char path[MAX_PATH + 40];
        snprintf(path, sizeof path, "%svrprobe_perf.csv", g_dir);
        g_tfCsv = fopen(path, "w");
        if (g_tfCsv) {
            fprintf(
                g_tfCsv,
                "frame,cpu_ms,acquire_ms,submit_ms,replay_ms,vr_end_ms,prev_wait_ms,gpu_ms,gpu_busy_before_ms,gpu_done_after_cpu_ms,draws,replay_ops,head_yaw,in_vehicle,xr_acquire_ms,xr_alloc_wait_ms,xr_release_ms,xr_endframe_ms,xr_end_total_ms,frame_interval_ms,menu_or_overlay\n");
        }
    }
}

static void perfTick() {
    LARGE_INTEGER now;
    LARGE_INTEGER fq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&fq);
    static LARGE_INTEGER last{};
    if (last.QuadPart != 0) {
        hudFrame(static_cast<double>(now.QuadPart - last.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart));
    }
    last = now;
    if (g_perfT0.QuadPart == 0) {
        g_perfT0 = now;
        return;
    }
    g_perfFrames++;
    g_perfWait += vrxr::waitMs();
    const double dt = static_cast<double>(now.QuadPart - g_perfT0.QuadPart) / static_cast<double>(fq.QuadPart);
    if (dt >= 1.0) {
        g_fps = static_cast<float>(g_perfFrames / dt);
        g_waitAvg = static_cast<float>(g_perfWait / g_perfFrames);
        dynResTick();
        if (g_frame % 5 < 2 || g_frame < 600) {
            logf("input: PollEvent=%u mouse_motion_events=%u GetRelativeMouseState=%u (nonzero %u) GetMouseState=%u",
                 g_inPoll, g_inMotion, g_inRelCalls, g_inRelNonzero, g_inMouseState);
        }
        g_inPoll = g_inMotion = g_inRelCalls = g_inRelNonzero = g_inMouseState = 0;
        if (g_frame % 5 < 2 || g_frame < 600) {
            logf("perf: %.1f game fps (each eye %.1f), headset wait %.1f ms/frame, frame %.1f ms", g_fps,
                 g_dual ? g_fps : g_fps * 0.5f, g_waitAvg, 1000.0 / (g_fps > 0 ? g_fps : 1));
        }
        if (g_frame % 5 < 2 || g_frame < 600) {
            tfSummary(vrxr::displayPeriodMs());
        }
        g_perfT0 = now;
        g_perfFrames = 0;
        g_perfWait = 0.0;
    }
}
