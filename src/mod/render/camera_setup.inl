// render/camera_setup.inl - eye textures, camera block checks, and the preview mode patch.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
static int dxgiFromSdl(SDL_GPUTextureFormat f) {
    switch (f) {
        case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM:
            return 87;
        case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB:
            return 91;
        case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM:
            return 28;
        case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB:
            return 29;
        default:
            return 0;
    }
}

static void xrLogSink(const char *msg) {
    logf("%s", msg);
}

static void ensureEyeTextures() {
    if (!g_device || !g_window || g_swapW == 0 || g_swapH == 0) {
        return;
    }
    const SDL_GPUTextureFormat fmt = g_real.SDL_GetGPUSwapchainTextureFormat(g_device, g_window);
    if (g_eyeTex[0] && g_eyeW == g_swapW && g_eyeH == g_swapH && g_eyeFmt == fmt) {
        return;
    }
    for (int i = 0; i < 2; i++) {
        if (g_eyeTex[i]) {
            g_real.SDL_ReleaseGPUTexture(g_device, g_eyeTex[i]);
        }
        SDL_GPUTextureCreateInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.type = SDL_GPU_TEXTURETYPE_2D;
        ci.format = fmt;
        ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = g_swapW;
        ci.height = g_swapH;
        ci.layer_count_or_depth = 1;
        ci.num_levels = 1;
        ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
        g_eyeTex[i] = g_real.SDL_CreateGPUTexture(g_device, &ci);
    }
    {
        if (g_uiTex) {
            g_real.SDL_ReleaseGPUTexture(g_device, g_uiTex);
        }
        SDL_GPUTextureCreateInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.type = SDL_GPU_TEXTURETYPE_2D;
        ci.format = fmt;
        ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = g_swapW;
        ci.height = g_swapH;
        ci.layer_count_or_depth = 1;
        ci.num_levels = 1;
        ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
        g_uiTex = g_real.SDL_CreateGPUTexture(g_device, &ci);
    }
    g_eyeW = g_swapW;
    g_eyeH = g_swapH;
    g_eyeFmt = fmt;
    logf("stereo: eye textures %ux%u fmt=%d -> %p %p", g_eyeW, g_eyeH, static_cast<int>(fmt),
         reinterpret_cast<void *>(g_eyeTex[0]), reinterpret_cast<void *>(g_eyeTex[1]));
}

static bool passIsSceneSized(const PassRec &p) {
    if (p.ncolor == 0 || p.w == 0 || p.h == 0 || g_swapW == 0 || g_swapH == 0) {
        return false;
    }
    const double a = static_cast<double>(p.w) / static_cast<double>(p.h);
    const double s = static_cast<double>(g_swapW) / static_cast<double>(g_swapH);
    return std::fabs(a - s) < 0.02 * s;  // main scene, post chain; skips shadow (no colour) and square probes
}

// The scene-constants block: 1744 bytes in the demo, 2128 in the full game (v0.1.0). The fields the mod uses sit at the
// same place in both (the full game appended data); isCameraBlock checks that before anything is patched.
static void camLenSeen(const float *f, Uint32 n) {  // log once per size whether the block has the expected layout
    static Uint32 seen[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; i++) {
        if (seen[i] == n) {
            return;
        }
        if (seen[i] == 0u) {
            seen[i] = n;
            break;
        }
    }
    const bool ok = isCameraBlock(f);
    logf("camera block: %u bytes, layout %s (fovY %.1f deg, camera pos %.2f %.2f %.2f)", n,
         ok ? "as expected" : "NOT recognised",
         2.0 * std::atan(1.0 / (std::fabs(f[5]) > 1e-6f ? std::fabs(f[5]) : 1e-6f)) * 57.29578, f[64], f[65], f[66]);
    if (!ok) {
        for (Uint32 i = 0; i < n / 4; i += 8) {
            logf("  [%3u] %10.4f %10.4f %10.4f %10.4f %10.4f %10.4f %10.4f %10.4f", i, f[i], f[i + 1], f[i + 2],
                 f[i + 3], f[i + 4], f[i + 5], f[i + 6], f[i + 7]);
        }
    }
}

// Preview mode: fixed IPD, no head tracking. f = the scene-constants block (436 or 532 floats), patched in place.
static bool patchCameraBlock(float *f, int eye, bool patchCamPos) {
    if (!isCameraBlock(f)) {
        return false;
    }
    g_obsF5 = f[5];
    g_obsF0 = f[0];
    g_obsStamp = g_frame;
    const float h = (eye == 0 ? -0.5f : 0.5f) * g_ipd;  // left eye = -right
    const float ex = f[48] * h;
    const float ey = f[52] * h;
    const float ez = f[56] * h;  // world-space eye offset (row 0 of view = right)

    memcpy(g_M, f, sizeof g_M);  // remember the original M for validating / patching per-draw MVPs
    for (int k = 0; k < 4; k++) {
        g_D[k] = f[k] * ex + f[4 + k] * ey + f[8 + k] * ez;
    }
    g_haveM = true;

    for (int k = 0; k < 4; k++) {
        f[12 + k] -= g_D[k];  // M * (v - e)
    }
    // Geometry passes keep the original camera position (their model matrices are relative to it);
    // full-screen passes reconstruct world positions from depth and need the real eye position.
    if (patchCamPos) {
        f[64] += ex;
        f[65] += ey;
        f[66] += ez;
    }
    return true;
}
