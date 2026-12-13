// loading_screen.cpp - loading-screen watchdog that keeps the headset alive while the game is not rendering.
// Part of the vrxr module (see vrxr.h); state shared between its files is declared in xr_internal.h.
#include "xr_internal.h"

namespace vrxr {

static std::atomic<bool> g_loadEnabled{true}, g_wdStop{false};
LoadingRenderFn g_loadFn = nullptr;
static HANDLE g_wdThread = nullptr;
static ID3D12Resource *g_loadUpload = nullptr;
static UINT64 g_loadUploadSize = 0, g_loadFenceVal = 0;

// ---------------------------------------------------------------------------------------------------------------------------
// Loading screen watchdog
// ---------------------------------------------------------------------------------------------------------------------------
void setLoadingScreen(LoadingRenderFn fn, bool enabled) {
    g_loadFn = fn;
    g_loadEnabled = enabled;
}

void setLoadingEnabled(bool enabled) {
    g_loadEnabled = enabled;
}

static void loadingFrame(double t) {
    if (!g_inited || g_dead) {
        return;
    }
    if (g_ovr) {
        ovrLoadingFrame(t);
        return;
    }
    pollEvents();
    if (!g_running) {
        return;
    }
    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(g_sess, &wi, &fs))) {
        throw 1;
    }
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    if (XR_FAILED(xrBeginFrame(g_sess, &bi))) {
        throw 2;  // a frame the game left open is discarded by this call (success code)
    }
    g_frameBegun = true;
    XrCompositionLayerQuad ql{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader *layers[1];
    uint32_t nl = 0;
    if (fs.shouldRender && g_viewSpace != XR_NULL_HANDLE && g_loadFn) {
        static std::vector<uint8_t> pix;
        pix.resize((size_t)LOAD_W * LOAD_H * 4);
        g_loadFn(t, pix.data(), LOAD_W, LOAD_H);
        if (ensureSwapchain(g_load, "loading", LOAD_W, LOAD_H, 28, true) &&
            uploadImage(g_load, g_loadUpload, g_loadUploadSize, g_loadFenceVal, pix.data(), LOAD_W, LOAD_H)) {
            Quad q{};
            q.q[3] = 1.0f;
            q.p[2] = -1.6f;
            q.w = 1.2f;
            q.h = 0.6f;
            fillQuad(ql, g_load, q, 0, g_viewSpace);
            layers[nl++] = (const XrCompositionLayerBaseHeader *)&ql;
        }
    }
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = nl;
    ei.layers = nl ? layers : nullptr;
    const XrResult r = xrEndFrame(g_sess, &ei);
    g_frameBegun = false;
    if (XR_FAILED(r)) {
        throw 3;
    }
}

static DWORD WINAPI wdThread(LPVOID) {
    bool shown = false;
    ULONGLONG t0 = 0;
    int fails = 0;
    while (!g_wdStop && !g_dead) {
        Sleep(8);
        if (!g_loadEnabled || !g_loadFn) {
            shown = false;
            continue;
        }
        if (GetTickCount64() - g_lastActive < 250) {
            if (shown) {
                logf("loading screen: game rendering again after %.1f s", (GetTickCount64() - t0) / 1000.0);
                shown = false;
            }
            continue;
        }
        std::unique_lock<std::mutex> lk(g_mx, std::try_to_lock);
        if (!lk.owns_lock()) {
            continue;
        }
        if (GetTickCount64() - g_lastActive < 250) {
            continue;  // the game came back while we waited for the lock
        }
        if (!shown) {
            shown = true;
            t0 = GetTickCount64();
            logf("loading screen: no game frame for 250 ms, keeping the headset alive");
        }
        try {
            loadingFrame((GetTickCount64() - t0) / 1000.0);
            fails = 0;
        } catch (int code) {
            logf("loading screen: OpenXR call %d failed (%d in a row)", code, ++fails);
            if (fails >= 5) {
                g_loadEnabled = false;
                logf("loading screen: disabled after repeated failures");
            }
            Sleep(20);
        }
    }
    return 0;
}

void wdStart() {
    if (g_wdThread) {
        return;
    }
    g_wdThread = CreateThread(nullptr, 0, wdThread, nullptr, 0, nullptr);
}

}  // namespace vrxr
