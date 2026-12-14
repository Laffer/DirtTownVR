// ui/perf_overlay.inl - the performance overlay.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------------------------------------------------------
// Performance overlay (v0.9.74): game frame rate against the headset refresh, CPU / GPU load, and a frame time graph
// (green = the frame made the refresh, red = it missed). Its own compositor layer, so it can sit beside the menu / FFB
// card.
// ---------------------------------------------------------------------------------------------------------------------------
static const int HUD_W = 520, HUD_H = 270, HUD_N = 160;
static float g_hudFt[HUD_N];  // game frame times in ms (ring)
static unsigned g_hudFtN = 0;
static float g_hudCpuMs = 0.0f,
             g_hudGpuMs = 0.0f;  // smoothed: game thread time per frame, GPU time per frame (timestamps)
static std::atomic<float> g_loadCpu{-1.0f}, g_loadCore{-1.0f}, g_loadGpu{-1.0f};  // percent, -1 = no reading yet
static std::vector<unsigned char> g_hudPix;
static bool g_hudThread = false;
static std::mutex
    g_hudMx;  // v0.9.79: the overlay is drawn on its own thread; the game thread only swaps in the new image
static std::vector<unsigned char> g_hudNext;
static bool g_hudNew = false;
static void drawHud(double P, std::vector<unsigned char> &out);

static float g_hudLastDt = 0.0f;

static void hudFrame(double dtMs) {  // once per game frame
    g_hudFt[g_hudFtN % HUD_N] = static_cast<float>(dtMs);
    g_hudFtN++;
    g_hudLastDt = static_cast<float>(dtMs);
    // v0.9.78: a summary of exactly what the overlay graph shows, every 10 s while it is on
    static int n = 0;
    static int red = 0;
    static int amber = 0;
    static int hist[8] = {0};
    static float mx = 0.0f;
    static ULONGLONG t0 = 0;
    if (!g_perfHud) {
        n = red = amber = 0;
        mx = 0.0f;
        memset(hist, 0, sizeof hist);
        t0 = 0;
        return;
    }
    const double P = vrxr::displayPeriodMs();
    if (P <= 1.0) {
        return;
    }
    n++;
    if (dtMs > 1.25 * P) {
        red++;
    } else if (dtMs > 1.1 * P) {
        amber++;
    }
    if (dtMs > mx) {
        mx = static_cast<float>(dtMs);
    }
    int const b = static_cast<int>(dtMs / P * 4.0);  // quarter-period buckets: <0.25P .. >=1.75P
    hist[b < 0 ? 0 : (b > 7 ? 7 : b)]++;
    const ULONGLONG now = GetTickCount64();
    if (t0 == 0u) {
        t0 = now;
    }
    if (now - t0 >= 10000) {
        logf(
            "perf overlay: last %.0f s %d frames, %d red (over %.1f ms), %d over 1.1x, longest %.1f ms | per quarter period: %d %d %d %d %d %d %d %d | "
            "cpu %.0f%% core %.0f%% gpu %.0f%%, game thread %.1f ms, gpu %.1f ms, menu %s, both eyes %s",
            static_cast<double>(now - t0) / 1000.0, n, red, 1.25 * P, amber, mx, hist[0], hist[1], hist[2], hist[3],
            hist[4], hist[5], hist[6], hist[7], g_loadCpu.load(), g_loadCore.load(), g_loadGpu.load(), g_hudCpuMs,
            g_hudGpuMs, g_panelOpen ? "open" : "closed", g_dual ? "yes" : "no");
        n = red = amber = 0;
        mx = 0.0f;
        memset(hist, 0, sizeof hist);
        t0 = now;
    }
}

// CPU (all cores and the busiest core) and GPU 3D engine load from the Windows performance counters, twice a second.
static DWORD WINAPI hudLoadThread(void *) {
    PDH_HQUERY q = nullptr;
    PDH_HCOUNTER cGpu = nullptr;
    PDH_HCOUNTER cCpu = nullptr;
    ULONGLONG made = 0;
    std::vector<unsigned char> buf;
    auto const arr = [&](PDH_HCOUNTER c, DWORD &count) -> PDH_FMT_COUNTERVALUE_ITEM_W * {
        DWORD size = 0;
        count = 0;
        if (!c) {
            return nullptr;
        }
        PDH_STATUS st = PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count, nullptr);
        if (st != static_cast<PDH_STATUS>(PDH_MORE_DATA) || !size) {
            return nullptr;
        }
        buf.resize(size);
        st = PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count,
                                          reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buf.data()));
        return st == ERROR_SUCCESS ? reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buf.data()) : nullptr;
    };
    std::vector<unsigned char> img;
    ULONGLONG lastSample = 0;
    for (;;) {
        if (!g_perfHud) {
            if (q) {
                PdhCloseQuery(q);
                q = nullptr;
            }
            Sleep(200);
            continue;
        }
        {  // draw the card (~15 times a second) off the game thread: GDI+ text took ~8 ms and made every 6th frame late
            drawHud(vrxr::displayPeriodMs(), img);
            std::lock_guard<std::mutex> const lk(g_hudMx);
            g_hudNext.swap(img);
            g_hudNew = true;
        }
        Sleep(66);
        const ULONGLONG now = GetTickCount64();
        if (now - lastSample < 500) {
            continue;
        }
        lastSample = now;
        if (!q || now - made > 20000) {  // re-made now and then so new GPU engine instances (processes) are picked up
            if (q) {
                PdhCloseQuery(q);
            }
            q = nullptr;
            cGpu = cCpu = nullptr;
            if (PdhOpenQueryW(nullptr, 0, &q) == ERROR_SUCCESS) {
                if (PdhAddEnglishCounterW(q, L"\\GPU Engine(*)\\Utilization Percentage", 0, &cGpu) != ERROR_SUCCESS) {
                    cGpu = nullptr;
                }
                if (PdhAddEnglishCounterW(q, L"\\Processor(*)\\% Processor Time", 0, &cCpu) != ERROR_SUCCESS) {
                    cCpu = nullptr;
                }
                PdhCollectQueryData(q);
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    logf("perf overlay: load counters gpu=%s cpu=%s", cGpu ? "ok" : "missing", cCpu ? "ok" : "missing");
                }
            } else {
                q = nullptr;
            }
            made = now;
            continue;
        }
        if (PdhCollectQueryData(q) == ERROR_SUCCESS) {
            DWORD n = 0;
            if (PDH_FMT_COUNTERVALUE_ITEM_W const *it = arr(cCpu, n)) {
                double tot = -1.0;
                double mx = 0.0;
                for (DWORD i = 0; i < n; i++) {
                    if (it[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA &&
                        it[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) {
                        continue;
                    }
                    const double v = it[i].FmtValue.doubleValue;
                    if (wcsstr(it[i].szName, L"_Total")) {
                        tot = v;
                    } else if (v > mx) {
                        mx = v;
                    }
                }
                if (tot >= 0.0) {
                    g_loadCpu = static_cast<float>((std::min)(tot, 100.0));
                }
                g_loadCore = static_cast<float>((std::min)(mx, 100.0));
            }
            if (PDH_FMT_COUNTERVALUE_ITEM_W const *it = arr(cGpu, n)) {
                // instance names: pid_<p>_luid_<hi>_<lo>_phys_<n>_eng_<e>_engtype_<type>. Sum each engine (adapter +
                // engine) over the processes and show the busiest engine, as Task Manager does (v0.9.79; 3D only read
                // ~1 % here).
                std::vector<std::pair<std::wstring, double>> per;
                for (DWORD i = 0; i < n; i++) {
                    if (it[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA &&
                        it[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) {
                        continue;
                    }
                    const wchar_t *l = wcsstr(it[i].szName, L"luid_");
                    const wchar_t *e = l ? wcsstr(l, L"_engtype") : nullptr;
                    const std::wstring key = (l && e) ? std::wstring(l, e) : std::wstring(L"?");
                    bool found = false;
                    for (auto &pr : per) {
                        if (pr.first == key) {
                            pr.second += it[i].FmtValue.doubleValue;
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        per.push_back({key, it[i].FmtValue.doubleValue});
                    }
                }
                double mx = 0.0;
                for (auto const &pr : per) {
                    mx = (std::max)(mx, pr.second);
                }
                g_loadGpu = static_cast<float>((std::min)(mx, 100.0));
            }
        }
    }
}

static void drawHud(double P, std::vector<unsigned char> &out) {
    using namespace Gdiplus;
    Bitmap bmp(HUD_W, HUD_H, PixelFormat32bppARGB);
    {
        Graphics g(&bmp);
        g.Clear(Color(0, 0, 0, 0));
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        FontFamily fh(L"Bahnschrift");
        FontFamily fs(L"Segoe UI");
        FontFamily fmn(L"Consolas");
        FontFamily const *ff = (fh.IsAvailable() != 0) ? &fh : &fs;
        Font const fBig(ff, 46.0f, FontStyleBold, UnitPixel);
        Font fMid(ff, 20.0f, FontStyleBold, UnitPixel);
        Font const fSm(ff, 17.0f, FontStyleRegular, UnitPixel);
        Font fNum(fmn.IsAvailable() ? &fmn : ff, 18.0f, FontStyleBold, UnitPixel);
        const Color cTxt(255, 232, 226, 208);
        const Color cDim(255, 150, 146, 132);
        const Color cGood(255, 86, 196, 96);
        const Color cBad(255, 226, 64, 52);
        const Color cWarn(255, 230, 176, 60);
        auto text = [&](const std::wstring &t, const Font &f, const Color &c, float x, float y, float w,
                        StringAlignment al) {
            StringFormat sf(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
            sf.SetAlignment(al);
            SolidBrush br(c);
            g.DrawString(t.c_str(), -1, &f, RectF(x, y, w, 60.0f), &sf, &br);
        };
        {  // card
            GraphicsPath gp;
            const float r = 14.0f;
            const float w = static_cast<float>(HUD_W) - 2;
            const float h = static_cast<float>(HUD_H) - 2;
            gp.AddArc(1.0f, 1.0f, 2 * r, 2 * r, 180, 90);
            gp.AddArc(1.0f + w - 2 * r, 1.0f, 2 * r, 2 * r, 270, 90);
            gp.AddArc(1.0f + w - 2 * r, 1.0f + h - 2 * r, 2 * r, 2 * r, 0, 90);
            gp.AddArc(1.0f, 1.0f + h - 2 * r, 2 * r, 2 * r, 90, 90);
            gp.CloseFigure();
            SolidBrush bg(Color(200, 14, 16, 14));
            g.FillPath(&bg, &gp);
        }
        const bool haveP = P > 1.0;
        const double hz = haveP ? 1000.0 / P : 0.0;
        const double limit = P * 1.25;  // a frame longer than 1.25 refresh periods missed the refresh
        const unsigned have = g_hudFtN < static_cast<unsigned>(HUD_N) ? g_hudFtN : static_cast<unsigned>(HUD_N);
        // frame rate over the last ~half second of frames, misses over the whole graph
        double sum = 0.0;
        int k = 0;
        int miss = 0;
        for (unsigned i = 0; i < have; i++) {
            const float ft = g_hudFt[(g_hudFtN - 1 - i) % HUD_N];
            if (i < 45) {
                sum += ft;
                k++;
            }
            if (haveP && ft > limit) {
                miss++;
            }
        }
        const double fps = ((k != 0) && sum > 0.0) ? 1000.0 * k / sum : 0.0;
        const Color cFps = !haveP ? cTxt : (fps >= 0.95 * hz ? cGood : (fps >= 0.8 * hz ? cWarn : cBad));
        wchar_t s[96];
        swprintf(s, 96, L"%.0f", fps);
        text(s, fBig, cFps, 14, 4, 120, StringAlignmentFar);
        if (haveP) {
            swprintf(s, 96, L"FPS  /  %.0f Hz", hz);
        } else {
            swprintf(s, 96, L"FPS");
        }
        text(s, fMid, cTxt, 140, 14, 220, StringAlignmentNear);
        swprintf(s, 96, L"%.1f ms", (k != 0) ? sum / k : 0.0);
        text(s, fSm, cDim, 140, 38, 220, StringAlignmentNear);
        swprintf(s, 96, L"missed %d / %u", miss, have);
        text(s, fMid, (miss != 0) ? cBad : cGood, 300, 14, 206, StringAlignmentFar);
        swprintf(s, 96, L"%s", g_dual ? L"both eyes each frame" : L"eyes alternate");
        text(s, fSm, cDim, 300, 38, 206, StringAlignmentFar);
        // load bars
        auto const bar = [&](float y, const wchar_t *lab, float pct, const wchar_t *val) {
            text(lab, fMid, cTxt, 16, y - 2, 60, StringAlignmentNear);
            const float bx = 72.0f;
            const float bw = 170.0f;
            SolidBrush back(Color(255, 52, 54, 48));
            g.FillRectangle(&back, bx, y + 3.0f, bw, 16.0f);
            if (pct >= 0.0f) {
                SolidBrush fill(pct < 75.0f ? cGood : (pct < 92.0f ? cWarn : cBad));
                g.FillRectangle(&fill, bx, y + 3.0f, bw * clampf(pct, 0.0f, 100.0f) / 100.0f, 16.0f);
            }
            text(val, fNum, cTxt, 252, y, 254, StringAlignmentNear);
        };
        const float lc = g_loadCpu.load();
        const float lk = g_loadCore.load();
        const float lg = g_loadGpu.load();
        if (lc >= 0.0f) {
            swprintf(s, 96, L"%3.0f%%  core %3.0f%%  %4.1f ms", lc, lk, g_hudCpuMs);
        } else {
            swprintf(s, 96, L" --   %4.1f ms", g_hudCpuMs);
        }
        bar(70, L"CPU", lc, s);
        if (lg >= 0.0f) {
            swprintf(s, 96, L"%3.0f%%  %4.1f ms", lg, g_hudGpuMs);
        } else {
            swprintf(s, 96, L" --   %4.1f ms", g_hudGpuMs);
        }
        bar(98, L"GPU", lg, s);
        // frame time graph: 0 .. 2 refresh periods, newest at the right
        const float gx = 16.0f;
        const float gy = 132.0f;
        const float gw = static_cast<float>(HUD_W) - 32.0f;
        const float gh = static_cast<float>(HUD_H) - gy - 14.0f;
        SolidBrush gbg(Color(255, 30, 32, 28));
        g.FillRectangle(&gbg, gx, gy, gw, gh);
        const double top = haveP ? 2.0 * P : 50.0;
        g.SetSmoothingMode(SmoothingModeNone);
        SolidBrush bGood(cGood);
        SolidBrush bBad(cBad);
        const float bw = gw / static_cast<float>(HUD_N);
        for (unsigned i = 0; i < have; i++) {
            const float ft = g_hudFt[(g_hudFtN - 1 - i) % HUD_N];
            const float h = gh * static_cast<float>((std::min)(static_cast<double>(ft) / top, 1.0));
            const float x = gx + gw - static_cast<float>(i + 1) * bw;
            g.FillRectangle((haveP && ft > limit) ? &bBad : &bGood, x, gy + gh - h, (std::max)(bw - 1.0f, 1.0f), h);
        }
        if (haveP) {
            Pen tp(Color(220, 232, 226, 208), 1.5f);
            tp.SetDashStyle(DashStyleDash);
            const float ty = gy + gh * 0.5f;
            g.DrawLine(&tp, gx, ty, gx + gw, ty);
            swprintf(s, 96, L"%.1f ms", P);
            text(s, fSm, cDim, gx + 4, ty - 20, 120, StringAlignmentNear);
        }
    }
    out.resize(static_cast<size_t>(HUD_W) * HUD_H * 4);
    BitmapData bd{};
    Rect const rc(0, 0, HUD_W, HUD_H);
    if (bmp.LockBits(&rc, ImageLockModeRead, PixelFormat32bppARGB, &bd) == Ok) {
        for (int y = 0; y < HUD_H; y++) {
            const unsigned char *src =
                static_cast<const unsigned char *>(bd.Scan0) + static_cast<size_t>(y) * bd.Stride;
            unsigned char *dst = out.data() + static_cast<size_t>(y) * HUD_W * 4;
            for (int x = 0; x < HUD_W; x++) {
                dst[4 * x + 0] = src[4 * x + 2];
                dst[4 * x + 1] = src[4 * x + 1];
                dst[4 * x + 2] = src[4 * x + 0];
                dst[4 * x + 3] = src[4 * x + 3];
            }
        }
        bmp.UnlockBits(&bd);
    }
}
