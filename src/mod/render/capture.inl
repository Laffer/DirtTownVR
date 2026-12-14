// render/capture.inl - image dump and screenshots.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---- image dump (Shift + key left of 1) ----
static bool pngClsid(CLSID *out) {
    UINT n = 0;
    UINT sz = 0;
    Gdiplus::GetImageEncodersSize(&n, &sz);
    if ((n == 0u) || (sz == 0u)) {
        return false;
    }
    std::vector<char> buf(sz);
    Gdiplus::ImageCodecInfo *ci = reinterpret_cast<Gdiplus::ImageCodecInfo *>(buf.data());
    if (Gdiplus::GetImageEncoders(n, sz, ci) != Gdiplus::Ok) {
        return false;
    }
    for (UINT i = 0; i < n; i++) {
        if (wcscmp(ci[i].MimeType, L"image/png") == 0) {
            *out = ci[i].Clsid;
            return true;
        }
    }
    return false;
}

// Reads one eye texture back, halves it and writes a PNG. Returns true on success.
static bool dumpTexture(SDL_GPUTexture *tex, const std::string &path) {
    if (!tex || !g_device || g_eyeW < 2 || g_eyeH < 2) {
        return false;
    }
    const bool bgra =
        g_eyeFmt == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM || g_eyeFmt == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
    const bool rgba =
        g_eyeFmt == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM || g_eyeFmt == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
    if (!bgra && !rgba) {
        logf("dump: eye texture format %d is not supported by the dump", static_cast<int>(g_eyeFmt));
        return false;
    }
    const Uint32 w = g_eyeW;
    const Uint32 h = g_eyeH;
    const Uint32 pitchPx = (((w * 4u) + 255u) & ~255u) / 4u;
    SDL_GPUTransferBufferCreateInfo tci;
    memset(&tci, 0, sizeof tci);
    tci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tci.size = pitchPx * 4u * h;
    SDL_GPUTransferBuffer *tb = g_real.SDL_CreateGPUTransferBuffer(g_device, &tci);
    if (!tb) {
        return false;
    }
    bool ok = false;
    SDL_GPUCommandBuffer *cmd = g_real.SDL_AcquireGPUCommandBuffer(g_device);
    if (cmd) {
        SDL_GPUCopyPass *cp = g_real.SDL_BeginGPUCopyPass(cmd);
        SDL_GPUTextureRegion src;
        memset(&src, 0, sizeof src);
        src.texture = tex;
        src.w = w;
        src.h = h;
        src.d = 1;
        SDL_GPUTextureTransferInfo dst;
        memset(&dst, 0, sizeof dst);
        dst.transfer_buffer = tb;
        dst.pixels_per_row = pitchPx;
        dst.rows_per_layer = h;
        g_real.SDL_DownloadFromGPUTexture(cp, &src, &dst);
        g_real.SDL_EndGPUCopyPass(cp);
        SDL_GPUFence *f = g_real.SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        if (f) {
            g_real.SDL_WaitForGPUFences(g_device, true, &f, 1);
            g_real.SDL_ReleaseGPUFence(g_device, f);
            const Uint8 *px = static_cast<const Uint8 *>(g_real.SDL_MapGPUTransferBuffer(g_device, tb, false));
            if (px) {
                const Uint32 ow = w / 2;
                const Uint32 oh = h / 2;
                std::vector<Uint8> out(static_cast<size_t>(ow) * oh * 4);
                for (Uint32 y = 0; y < oh; y++) {
                    for (Uint32 x = 0; x < ow; x++) {
                        unsigned acc[3] = {0, 0, 0};
                        for (int dy = 0; dy < 2; dy++) {
                            for (int dx = 0; dx < 2; dx++) {
                                const Uint8 *q = px + static_cast<size_t>(2 * y + dy) * pitchPx * 4 +
                                                 static_cast<size_t>(2 * x + dx) * 4;
                                const int r = rgba ? q[0] : q[2];
                                const int g = q[1];
                                const int b = rgba ? q[2] : q[0];
                                acc[0] += r;
                                acc[1] += g;
                                acc[2] += b;
                            }
                        }
                        Uint8 *o =
                            &out[(static_cast<size_t>(y) * ow + x) * 4];  // GDI+ 32bpp ARGB = B, G, R, A in memory
                        o[0] = static_cast<Uint8>(acc[2] / 4);
                        o[1] = static_cast<Uint8>(acc[1] / 4);
                        o[2] = static_cast<Uint8>(acc[0] / 4);
                        o[3] = 255;
                    }
                }
                g_real.SDL_UnmapGPUTransferBuffer(g_device, tb);
                ensureGdip();
                CLSID clsid;
                if (pngClsid(&clsid)) {
                    Gdiplus::Bitmap bmp(static_cast<INT>(ow), static_cast<INT>(oh), static_cast<INT>(ow * 4),
                                        PixelFormat32bppARGB, out.data());
                    ok = bmp.Save(wide(path.c_str()).c_str(), &clsid, nullptr) == Gdiplus::Ok;
                }
            }
        }
    }
    g_real.SDL_ReleaseGPUTransferBuffer(g_device, tb);
    return ok;
}

static void doDump() {
    static int seq = 0;
    SYSTEMTIME st;
    GetLocalTime(&st);
    char stamp[64];
    snprintf(stamp, sizeof stamp, "%04d%02d%02d-%02d%02d%02d_%d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond, ++seq);
    const std::string base = std::string(g_dir) + "vrprobe_dump_" + stamp;
    if (!g_eyeTex[0] || !g_eyeTex[1]) {
        logf("dump: no eye images yet");
        return;
    }
    const bool l = dumpTexture(g_eyeTex[0], base + "_left.png");
    const bool r = dumpTexture(g_eyeTex[1], base + "_right.png");
    FILE *f = fopen((base + ".txt").c_str(), "wb");
    if (f) {
        fprintf(f, "vrprobe %s image dump %s\r\n", VR_VERSION, stamp);
        fprintf(f, "eye textures %ux%u fmt=%d, images written at half size (left %s, right %s)\r\n", g_eyeW, g_eyeH,
                static_cast<int>(g_eyeFmt), l ? "ok" : "FAILED", r ? "ok" : "FAILED");
        fprintf(
            f,
            "xr ok=%d frame valid=%d dual=%d replay ok=%d current eye=%d mirror=%d world scale=%.3f game IPD preview=%.1f mm\r\n",
            static_cast<int>(g_xrOk), static_cast<int>(g_xrFrameValid), static_cast<int>(g_dual),
            static_cast<int>(g_replayOk), g_eye, g_mirror, g_xrScale, g_ipd * 1000.0f);
        fprintf(f, "match headset projection=%d\r\n", static_cast<int>(g_matchFov));
        fprintf(f, "foveation mode=%d image=%d inner=%d outer=%d strength=%d\r\n", g_fovMode, g_vrsBuilt ? 1 : 0,
                g_fovInner, g_fovOuter, g_fovStrength);
        for (int i = 0; i < 2; i++) {
            const vrxr::Eye &e = vrxr::eye(i);
            fprintf(
                f,
                "eye %d (OpenXR LOCAL): pos %.4f %.4f %.4f  quat %.4f %.4f %.4f %.4f  tan L %.4f R %.4f U %.4f D %.4f\r\n",
                i, e.p[0], e.p[1], e.p[2], e.q[0], e.q[1], e.q[2], e.q[3], e.tanL, e.tanR, e.tanU, e.tanD);
            fprintf(f, "eye %d (game): offset in head frame %.4f %.4f %.4f  rendered frustum tanH %.4f tanV %.4f\r\n",
                    i, g_xe[i].ev[0], g_xe[i].ev[1], g_xe[i].ev[2], g_xe[i].tanH, g_xe[i].tanV);
        }
        fclose(f);
    }
    logf("dump: saved vrprobe_dump_%s (left %s, right %s)", stamp, l ? "ok" : "failed", r ? "ok" : "failed");
}

// ---- screenshot (hotkey, Bindings tab) ----
// Reads one eye texture back at 1/div size as BGRA (the memory order GDI+ calls 32bpp ARGB).
static bool readEyeBGRA(SDL_GPUTexture *tex, int div, std::vector<Uint8> &out, Uint32 &ow, Uint32 &oh) {
    if (!tex || !g_device || g_eyeW < 4 || g_eyeH < 4) {
        return false;
    }
    const bool bgra =
        g_eyeFmt == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM || g_eyeFmt == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
    const bool rgba =
        g_eyeFmt == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM || g_eyeFmt == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
    if (!bgra && !rgba) {
        logf("screenshot: eye texture format %d is not supported", static_cast<int>(g_eyeFmt));
        return false;
    }
    const Uint32 w = g_eyeW;
    const Uint32 h = g_eyeH;
    const Uint32 pitchPx = (((w * 4u) + 255u) & ~255u) / 4u;
    SDL_GPUTransferBufferCreateInfo tci;
    memset(&tci, 0, sizeof tci);
    tci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tci.size = pitchPx * 4u * h;
    SDL_GPUTransferBuffer *tb = g_real.SDL_CreateGPUTransferBuffer(g_device, &tci);
    if (!tb) {
        return false;
    }
    bool ok = false;
    SDL_GPUCommandBuffer *cmd = g_real.SDL_AcquireGPUCommandBuffer(g_device);
    if (cmd) {
        SDL_GPUCopyPass *cp = g_real.SDL_BeginGPUCopyPass(cmd);
        SDL_GPUTextureRegion src;
        memset(&src, 0, sizeof src);
        src.texture = tex;
        src.w = w;
        src.h = h;
        src.d = 1;
        SDL_GPUTextureTransferInfo dst;
        memset(&dst, 0, sizeof dst);
        dst.transfer_buffer = tb;
        dst.pixels_per_row = pitchPx;
        dst.rows_per_layer = h;
        g_real.SDL_DownloadFromGPUTexture(cp, &src, &dst);
        g_real.SDL_EndGPUCopyPass(cp);
        SDL_GPUFence *f = g_real.SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        if (f) {
            g_real.SDL_WaitForGPUFences(g_device, true, &f, 1);
            g_real.SDL_ReleaseGPUFence(g_device, f);
            const Uint8 *px = static_cast<const Uint8 *>(g_real.SDL_MapGPUTransferBuffer(g_device, tb, false));
            if (px) {
                const Uint32 d = static_cast<Uint32>(div);
                ow = w / d;
                oh = h / d;
                out.assign(static_cast<size_t>(ow) * oh * 4, 255);
                const unsigned n = d * d;
                for (Uint32 y = 0; y < oh; y++) {
                    for (Uint32 x = 0; x < ow; x++) {
                        unsigned acc[3] = {0, 0, 0};
                        for (Uint32 dy = 0; dy < d; dy++) {
                            for (Uint32 dx = 0; dx < d; dx++) {
                                const Uint8 *q = px + static_cast<size_t>(d * y + dy) * pitchPx * 4 +
                                                 static_cast<size_t>(d * x + dx) * 4;
                                acc[0] += rgba ? q[0] : q[2];
                                acc[1] += q[1];
                                acc[2] += rgba ? q[2] : q[0];
                            }
                        }
                        Uint8 *o = &out[(static_cast<size_t>(y) * ow + x) * 4];
                        o[0] = static_cast<Uint8>(acc[2] / n);
                        o[1] = static_cast<Uint8>(acc[1] / n);
                        o[2] = static_cast<Uint8>(acc[0] / n);
                        o[3] = 255;
                    }
                }
                g_real.SDL_UnmapGPUTransferBuffer(g_device, tb);
                ok = true;
            }
        }
    }
    g_real.SDL_ReleaseGPUTransferBuffer(g_device, tb);
    return ok;
}

static bool savePng(const std::string &path, const Uint8 *bgra, Uint32 w, Uint32 h) {
    ensureGdip();
    CLSID clsid;
    if (!pngClsid(&clsid)) {
        return false;
    }
    Gdiplus::Bitmap bmp(static_cast<INT>(w), static_cast<INT>(h), static_cast<INT>(w * 4), PixelFormat32bppARGB,
                        const_cast<BYTE *>(bgra));
    return bmp.Save(wide(path.c_str()).c_str(), &clsid, nullptr) == Gdiplus::Ok;
}

// What the headset shows: both eye images side by side in one PNG (screenshots\ next to the mod). With the VR menu
// open, the menu is saved too.
static void doScreenshot() {
    static int seq = 0;
    SYSTEMTIME st;
    GetLocalTime(&st);
    char stamp[64];
    snprintf(stamp, sizeof stamp, "%04d%02d%02d_%02d%02d%02d_%d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond, ++seq);
    const std::string dir = std::string(g_dir) + "screenshots\\";
    CreateDirectoryA(dir.c_str(), nullptr);
    if (!g_eyeTex[0] || !g_eyeTex[1]) {
        logf("screenshot: no eye images yet");
        return;
    }
    std::vector<Uint8> l;
    std::vector<Uint8> r;
    Uint32 lw = 0;
    Uint32 lh = 0;
    Uint32 rw = 0;
    Uint32 rh = 0;
    bool ok = false;
    if (readEyeBGRA(g_eyeTex[0], g_shotDiv, l, lw, lh) && readEyeBGRA(g_eyeTex[1], g_shotDiv, r, rw, rh) && lw == rw &&
        lh == rh) {
        std::vector<Uint8> both(static_cast<size_t>(lw) * 2 * lh * 4);
        for (Uint32 y = 0; y < lh; y++) {
            memcpy(&both[static_cast<size_t>(y) * lw * 2 * 4], &l[static_cast<size_t>(y) * lw * 4],
                   static_cast<size_t>(lw) * 4);
            memcpy(&both[(static_cast<size_t>(y) * lw * 2 + lw) * 4], &r[static_cast<size_t>(y) * lw * 4],
                   static_cast<size_t>(lw) * 4);
        }
        const std::string path = dir + "DirtTownVR_" + stamp + ".png";
        ok = savePng(path, both.data(), lw * 2, lh);
        logf("screenshot: %s (%ux%u, left eye | right eye) %s", path.c_str(), lw * 2, lh, ok ? "saved" : "FAILED");
    } else {
        logf("screenshot: reading the eye images failed");
    }
    if (g_panelOpen && !g_panelPix.empty()) {
        std::vector<Uint8> m(g_panelPix.size());
        for (size_t i = 0; i + 3 < m.size(); i += 4) {
            m[i] = g_panelPix[i + 2];
            m[i + 1] = g_panelPix[i + 1];
            m[i + 2] = g_panelPix[i];
            m[i + 3] = 255;
        }
        const std::string path = dir + "DirtTownVR_" + stamp + "_menu.png";
        logf("screenshot: VR menu %s %s", path.c_str(), savePng(path, m.data(), PANEL_W, PANEL_H) ? "saved" : "FAILED");
    }
    MessageBeep(ok ? MB_ICONASTERISK : MB_ICONHAND);
}
