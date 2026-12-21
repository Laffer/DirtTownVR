// vrxr.cpp - OpenXR (D3D12) bridge. Alternating-eye submission: every frame one eye image is refreshed and both
// latest eye images are submitted together, each with the pose it was rendered at.
#include "vrxr.h"

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openvr.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>
#include <unordered_map>

namespace vrxr {

static uint32_t g_recW = 0, g_recH = 0;  // v1.0.19: the size per eye the runtime asks for
void recommendedSize(uint32_t &w, uint32_t &h) { w = g_recW; h = g_recH; }

static bool g_ovr = false;  // OpenVR backend selected (vrprobe.ini backend_openvr=1)
void setBackend(int b) { g_ovr = (b == 1); }
int backend() { return g_ovr ? 1 : 0; }
static bool ovrInit();
static bool ovrBeginFrame();
static void ovrLoadingFrame(double t);
static void ovrEndFrame(int renderedEye, void *eyeResource, uint32_t w, uint32_t h, int dxgiFormat, float tH, float tV, const Overlay &ov);

static void (*g_log)(const char *) = nullptr;
void setLogger(void (*fn)(const char *)) { g_log = fn; }

static void logf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (g_log) g_log(buf);
}

#define CHECK(x)                                                         \
    do {                                                                 \
        XrResult r_ = (x);                                               \
        if (XR_FAILED(r_)) {                                             \
            logf("OpenXR: %s failed (result %d)", #x, (int)r_);          \
            return false;                                                \
        }                                                                \
    } while (0)

struct Swap {
    XrSwapchain sc = XR_NULL_HANDLE;
    std::vector<ID3D12Resource *> images;
    uint32_t w = 0, h = 0;
    int srcFmt = 0;
    bool everRendered = false;
    bool bgra = false;  // chosen format has B,G,R,A channel order
    XrPosef pose{};
    float tanH = 1.0f, tanV = 1.0f;
    bool exact = false;                         // submit tanL..tanD (the runtime's own view FOV) instead of the symmetric tanH / tanV
    float tanL = -1.0f, tanR = 1.0f, tanU = 1.0f, tanD = -1.0f;
};

static XrInstance g_inst = XR_NULL_HANDLE;
static XrSystemId g_sys = XR_NULL_SYSTEM_ID;
static XrSession g_sess = XR_NULL_HANDLE;
static XrSpace g_space = XR_NULL_HANDLE;
static bool g_inited = false, g_running = false, g_dead = false, g_frameBegun = false, g_shouldRender = false;
static bool g_viewsValid = false;
static XrTime g_displayTime = 0;
static Eye g_eye[2];
static float g_fovSH = 1.0f, g_fovSV = 1.0f;  // v1.0.34: field of view scale (setFovScale)
void setFovScale(float h, float v) { g_fovSH = h; g_fovSV = v; }
static Swap g_swap[2];
static Swap g_ui, g_cur, g_panel, g_load, g_hud, g_mus, g_aim, g_cam;
static XrSpace g_viewSpace = XR_NULL_HANDLE;
static std::mutex g_mx;                          // serialises the game thread's frame calls with the loading-screen watchdog
static std::atomic<unsigned long long> g_lastActive{0};
static std::atomic<bool> g_loadEnabled{true}, g_wdStop{false};
static LoadingRenderFn g_loadFn = nullptr;
static HANDLE g_wdThread = nullptr;
static ID3D12Resource *g_loadUpload = nullptr;
static UINT64 g_loadUploadSize = 0, g_loadFenceVal = 0;
static const uint32_t LOAD_W = 640, LOAD_H = 320;
static void wdStart();
static double g_waitMs = 0.0;
double waitMs() { return g_waitMs; }
static double g_periodMs = 0.0;
double displayPeriodMs() { return g_periodMs; }
long long displayTimeNs() { return (long long)g_displayTime; }

static ID3D12Device *g_dev = nullptr;
static ID3D12CommandQueue *g_queue = nullptr;
static ID3D12Fence *g_fence = nullptr;
static UINT64 g_fenceValue = 0;
static HANDLE g_fenceEvent = nullptr;
// v1.0.36: 16 allocators (was 3). Every copy list (eye images, each overlay picture upload) takes the next one; with the
// performance overlay redrawn every frame, 3 wrapped within about a frame and each list waited ~5 ms for the GPU to finish the last frame.
static const int kAllocN = 16;
static ID3D12CommandAllocator *g_alloc[kAllocN] = {};
static UINT64 g_allocFence[kAllocN] = {};
static ID3D12GraphicsCommandList *g_list = nullptr;
static int g_allocIdx = 0;
static unsigned g_framesSubmitted = 0;
static double g_efT[5] = {0, 0, 0, 0, 0};  // this frame's end: swapchain acquire+wait, command allocator wait, release, xrEndFrame, total (ms)
static double qms() { LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f); return (double)q.QuadPart * 1000.0 / (double)f.QuadPart; }
void endFrameTimes(double out[5]) { for (int i = 0; i < 5; i++) out[i] = g_efT[i]; }

bool running() { return g_inited && g_running && !g_dead; }
const Eye &eye(int i) { return g_eye[i & 1]; }


// ---- eye gaze (XR_EXT_eye_gaze_interaction): logging only for now ----
static bool g_gazeExt = false, g_gazeSupported = false, g_gazeReady = false;
static XrActionSet g_gazeSet = XR_NULL_HANDLE;
static XrAction g_gazeAct = XR_NULL_HANDLE;
static XrSpace g_gazeSpace = XR_NULL_HANDLE;
static float g_gazeYaw = 0.0f, g_gazePitch = 0.0f, g_gazeDir[3] = {0, 0, -1};
static bool g_gazeLive = false;
static unsigned g_gazeSamples = 0, g_gazeActive = 0;
static ULONGLONG g_gazeLogT = 0;

static void gazeInit() {
    if (!g_gazeExt) return;
    XrActionSetCreateInfo asi{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(asi.actionSetName, "gaze");
    strcpy(asi.localizedActionSetName, "Eye gaze");
    if (XR_FAILED(xrCreateActionSet(g_inst, &asi, &g_gazeSet))) { logf("OpenXR gaze: xrCreateActionSet failed"); return; }
    XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
    ai.actionType = XR_ACTION_TYPE_POSE_INPUT;
    strcpy(ai.actionName, "gaze_pose");
    strcpy(ai.localizedActionName, "Gaze pose");
    if (XR_FAILED(xrCreateAction(g_gazeSet, &ai, &g_gazeAct))) { logf("OpenXR gaze: xrCreateAction failed"); return; }
    XrPath prof = 0, pose = 0;
    xrStringToPath(g_inst, "/interaction_profiles/ext/eye_gaze_interaction", &prof);
    xrStringToPath(g_inst, "/user/eyes_ext/input/gaze_ext/pose", &pose);
    XrActionSuggestedBinding sb{g_gazeAct, pose};
    XrInteractionProfileSuggestedBinding ib{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    ib.interactionProfile = prof;
    ib.countSuggestedBindings = 1;
    ib.suggestedBindings = &sb;
    XrResult r = xrSuggestInteractionProfileBindings(g_inst, &ib);
    if (XR_FAILED(r)) { logf("OpenXR gaze: suggest bindings failed (%d)", (int)r); return; }
    XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    at.countActionSets = 1;
    at.actionSets = &g_gazeSet;
    r = xrAttachSessionActionSets(g_sess, &at);
    if (XR_FAILED(r)) { logf("OpenXR gaze: attach action sets failed (%d)", (int)r); return; }
    XrActionSpaceCreateInfo si{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    si.action = g_gazeAct;
    si.poseInActionSpace.orientation.w = 1.0f;
    r = xrCreateActionSpace(g_sess, &si, &g_gazeSpace);
    if (XR_FAILED(r)) { logf("OpenXR gaze: create action space failed (%d)", (int)r); return; }
    g_gazeReady = true;
    logf("OpenXR gaze: action ready (reading /user/eyes_ext/input/gaze_ext/pose)");
}

static void gazePoll() {
    if (!g_gazeReady) return;
    XrActiveActionSet as{g_gazeSet, XR_NULL_PATH};
    XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
    sync.countActiveActionSets = 1;
    sync.activeActionSets = &as;
    xrSyncActions(g_sess, &sync);
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = g_gazeAct;
    XrActionStatePose st{XR_TYPE_ACTION_STATE_POSE};
    g_gazeSamples++;
    g_gazeLive = false;
    if (XR_SUCCEEDED(xrGetActionStatePose(g_sess, &gi, &st)) && st.isActive) {
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        XrSpace base = g_space;  // LOCAL: the same space the eye poses are in
        if (XR_SUCCEEDED(xrLocateSpace(g_gazeSpace, base, g_displayTime, &loc)) &&
            (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
            const XrQuaternionf q = loc.pose.orientation;  // gaze looks down -z of this pose
            const float x = -2.0f * (q.x * q.z + q.w * q.y), y = -2.0f * (q.y * q.z - q.w * q.x),
                        z = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
            g_gazeDir[0] = x; g_gazeDir[1] = y; g_gazeDir[2] = z;
            g_gazeYaw = atan2f(x, -z) * 57.29578f;
            g_gazePitch = atan2f(y, sqrtf(x * x + z * z)) * 57.29578f;
            g_gazeLive = true;
            g_gazeActive++;
        }
    }
    const ULONGLONG now = GetTickCount64();
    if (now - g_gazeLogT > 5000) {
        g_gazeLogT = now;
        if (g_gazeLive)
            logf("OpenXR gaze: live (LOCAL space)  yaw %+.1f deg  pitch %+.1f deg  (valid samples %u of %u)", g_gazeYaw, g_gazePitch, g_gazeActive, g_gazeSamples);
        else
            logf("OpenXR gaze: no data (action %s, valid samples %u of %u)", st.isActive ? "active but pose invalid" : "inactive", g_gazeActive, g_gazeSamples);
    }
}

int gazeStatus() { return !g_gazeExt ? 0 : (g_gazeLive ? 2 : 1); }
bool gazeDir(float d[3]) {
    if (!g_gazeLive) return false;
    for (int i = 0; i < 3; i++) d[i] = g_gazeDir[i];
    return true;
}
bool gazeAngles(float *yawDeg, float *pitchDeg) {
    if (!g_gazeLive) return false;
    if (yawDeg) *yawDeg = g_gazeYaw;
    if (pitchDeg) *pitchDeg = g_gazePitch;
    return true;
}

// ---- variable rate shading ----
struct VrsOpt6 { BOOL additional; BOOL perPrimViewport; int tier; UINT tile; BOOL bg; };  // D3D12_FEATURE_DATA_D3D12_OPTIONS6

int vrsSupport(int *tileW, int *tileH, int *additionalRates) {
    VrsOpt6 o{};
    if (!g_dev || FAILED(g_dev->CheckFeatureSupport((D3D12_FEATURE)30, &o, sizeof o))) return 0;
    if (tileW) *tileW = (int)o.tile;
    if (tileH) *tileH = (int)o.tile;
    if (additionalRates) *additionalRates = o.additional ? 1 : 0;
    return o.tier;
}

static void gpuIdle() {
    if (!g_dev || !g_queue) return;
    ID3D12Fence *f = nullptr;
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) return;
    HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_queue->Signal(f, 1);
    if (f->GetCompletedValue() < 1) { f->SetEventOnCompletion(1, ev); WaitForSingleObject(ev, 5000); }
    CloseHandle(ev);
    f->Release();
}

struct VrsSlot {
    ID3D12CommandAllocator *al = nullptr;
    ID3D12GraphicsCommandList *cl = nullptr;
    ID3D12Resource *up = nullptr;
    uint8_t *map = nullptr;
    UINT64 fv = 0;  // fence value of the last copy that used this slot
};
struct VrsEye {
    ID3D12Resource *img = nullptr;
    UINT iw = 0, ih = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    VrsSlot slot[3];
    int next = 0;
};
static VrsEye g_vrsEye[2];
static ID3D12Fence *g_vrsFence = nullptr;
static UINT64 g_vrsFv = 0;
static HANDLE g_vrsEv = nullptr;

static void vrsFreeEye(VrsEye &E) {
    for (auto &sl : E.slot) {
        if (sl.map && sl.up) sl.up->Unmap(0, nullptr);
        if (sl.cl) sl.cl->Release();
        if (sl.al) sl.al->Release();
        if (sl.up) sl.up->Release();
        sl = VrsSlot();
    }
    if (E.img) E.img->Release();
    E = VrsEye();
}

void vrsRelease() {
    if (!g_vrsEye[0].img && !g_vrsEye[1].img) return;
    gpuIdle();
    vrsFreeEye(g_vrsEye[0]);
    vrsFreeEye(g_vrsEye[1]);
}

void *vrsImage(int eye) { return g_vrsEye[eye & 1].img; }

// Copies the tile data into the eye's image on the game's queue. first = the image was just created (state COPY_DEST).
static bool vrsUpload(VrsEye &E, const std::vector<uint8_t> &px, bool first) {
    VrsSlot &sl = E.slot[E.next];
    E.next = (E.next + 1) % 3;
    if (g_vrsFence->GetCompletedValue() < sl.fv) {
        g_vrsFence->SetEventOnCompletion(sl.fv, g_vrsEv);
        WaitForSingleObject(g_vrsEv, 2000);
    }
    for (UINT y = 0; y < E.ih; y++) memcpy(sl.map + E.fp.Offset + (size_t)y * E.fp.Footprint.RowPitch, &px[(size_t)y * E.iw], E.iw);
    if (FAILED(sl.al->Reset()) || FAILED(sl.cl->Reset(sl.al, nullptr))) return false;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = E.img;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (!first) {
        b.Transition.StateBefore = (D3D12_RESOURCE_STATES)0x1000000;  // SHADING_RATE_SOURCE
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        sl.cl->ResourceBarrier(1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = E.img;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = sl.up;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = E.fp;
    sl.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = (D3D12_RESOURCE_STATES)0x1000000;
    sl.cl->ResourceBarrier(1, &b);
    if (FAILED(sl.cl->Close())) return false;
    ID3D12CommandList *lists[1] = {sl.cl};
    g_queue->ExecuteCommandLists(1, lists);
    sl.fv = ++g_vrsFv;
    g_queue->Signal(g_vrsFence, sl.fv);
    if (first) {  // creation is a one-off: make sure the image is ready before the game's first pass uses it
        g_vrsFence->SetEventOnCompletion(sl.fv, g_vrsEv);
        WaitForSingleObject(g_vrsEv, 5000);
    }
    return true;
}

void *vrsBuild(int eye, const VrsParams &p) {
    VrsEye &E = g_vrsEye[eye & 1];
    int tw = 0, th = 0, add = 0;
    if (!g_dev || !g_queue || vrsSupport(&tw, &th, &add) < 2 || tw <= 0 || th <= 0 || p.w == 0 || p.h == 0) return nullptr;
    const UINT iw = (p.w + tw - 1) / tw, ih = (p.h + th - 1) / th;
    std::vector<uint8_t> px((size_t)iw * ih);
    for (UINT ty = 0; ty < ih; ty++)
        for (UINT tx = 0; tx < iw; tx++) {
            const float nx = (((tx + 0.5f) * tw) / (float)p.w - p.cx) * 2.0f, ny = (((ty + 0.5f) * th) / (float)p.h - p.cy) * 2.0f;
            const float r = sqrtf(nx * nx + ny * ny);
            px[(size_t)ty * iw + tx] = (uint8_t)(r < p.inner ? 0 : (r < p.outer ? p.midRate : p.outRate));
        }
    if (!g_vrsFence) {
        if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_vrsFence)))) return nullptr;
        g_vrsEv = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    }
    bool first = false;
    if (!E.img || E.iw != iw || E.ih != ih) {
        if (E.img) { gpuIdle(); vrsFreeEye(E); }
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = iw;
        rd.Height = ih;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8_UINT;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&E.img)))) {
            logf("VRS: could not create the %ux%u shading-rate image", iw, ih);
            E.img = nullptr;
            return nullptr;
        }
        E.iw = iw;
        E.ih = ih;
        UINT rows = 0;
        UINT64 rowSize = 0;
        g_dev->GetCopyableFootprints(&rd, 0, 1, 0, &E.fp, &rows, &rowSize, &E.total);
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = E.total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES up{};
        up.Type = D3D12_HEAP_TYPE_UPLOAD;
        bool ok = true;
        for (auto &sl : E.slot) {
            ok = ok && SUCCEEDED(g_dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&sl.up)));
            D3D12_RANGE none{0, 0};
            void *m = nullptr;
            ok = ok && sl.up && SUCCEEDED(sl.up->Map(0, &none, &m));
            sl.map = (uint8_t *)m;
            ok = ok && SUCCEEDED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&sl.al))) &&
                 SUCCEEDED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, sl.al, nullptr, IID_PPV_ARGS(&sl.cl)));
            if (ok) sl.cl->Close();
        }
        if (!ok) { logf("VRS: could not create the upload resources"); vrsFreeEye(E); return nullptr; }
        first = true;
        logf("VRS: eye %d shading-rate image %ux%u tiles (tile %dx%d) for a %ux%u target", eye & 1, iw, ih, tw, th, p.w, p.h);
    }
    if (!vrsUpload(E, px, first)) { logf("VRS: updating the shading-rate image failed"); return nullptr; }
    return E.img;
}

// ---- hardware summary for the log ----
static void logHardware() {
    char cpu[128] = "";
    HKEY h;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &h) == ERROR_SUCCESS) {
        DWORD sz = sizeof cpu - 1, type = 0;
        RegQueryValueExA(h, "ProcessorNameString", nullptr, &type, (LPBYTE)cpu, &sz);
        RegCloseKey(h);
    }
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    logf("hardware: CPU %s (%lu logical cores), RAM %.1f GB", cpu[0] ? cpu : "unknown", (unsigned long)si.dwNumberOfProcessors,
         (double)ms.ullTotalPhys / (1024.0 * 1024.0 * 1024.0));
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
    if (HMODULE nt = GetModuleHandleA("ntdll.dll")) {
        RtlGetVersionFn fn = (RtlGetVersionFn)GetProcAddress(nt, "RtlGetVersion");
        OSVERSIONINFOW vi{};
        vi.dwOSVersionInfoSize = sizeof vi;
        if (fn && fn(&vi) == 0) logf("hardware: Windows %lu.%lu build %lu", vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber);
    }
    if (!g_dev) return;
    const LUID luid = g_dev->GetAdapterLuid();
    HMODULE dx = LoadLibraryA("dxgi.dll");
    typedef HRESULT(WINAPI * CreateFactoryFn)(REFIID, void **);
    CreateFactoryFn cf = dx ? (CreateFactoryFn)GetProcAddress(dx, "CreateDXGIFactory1") : nullptr;
    IDXGIFactory4 *fac = nullptr;
    if (cf && SUCCEEDED(cf(__uuidof(IDXGIFactory4), (void **)&fac))) {
        IDXGIAdapter1 *ad = nullptr;
        if (SUCCEEDED(fac->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), (void **)&ad))) {
            DXGI_ADAPTER_DESC1 d{};
            ad->GetDesc1(&d);
            char name[256];
            WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name, nullptr, nullptr);
            LARGE_INTEGER drv{};
            const bool haveDrv = SUCCEEDED(ad->CheckInterfaceSupport(__uuidof(IDXGIDevice), &drv));
            char dv[64] = "unknown";
            if (haveDrv) snprintf(dv, sizeof dv, "%u.%u.%u.%u", (unsigned)HIWORD(drv.HighPart), (unsigned)LOWORD(drv.HighPart), (unsigned)HIWORD(drv.LowPart), (unsigned)LOWORD(drv.LowPart));
            logf("hardware: GPU %s, vendor 0x%04x, %.1f GB dedicated VRAM, driver %s", name, d.VendorId,
                 (double)d.DedicatedVideoMemory / (1024.0 * 1024.0 * 1024.0), dv);
            ad->Release();
        }
        fac->Release();
    }
    int tw = 0, th = 0, add = 0;
    const int tier = vrsSupport(&tw, &th, &add);
    logf("hardware: variable rate shading tier %d%s", tier, tier >= 2 ? "" : " (fixed foveation needs tier 2)");
    if (tier >= 2) logf("hardware: shading-rate image tile %dx%d, 4x4 rates %s", tw, th, add ? "supported" : "not supported");
}

// Log the OpenXR API layers the loader sees (implicit layers load for every OpenXR app and can interfere),
// plus the registry manifests and the layer environment variables.
static void logApiLayers() {
    uint32_t nl = 0;
    if (XR_SUCCEEDED(xrEnumerateApiLayerProperties(0, &nl, nullptr))) {
        std::vector<XrApiLayerProperties> lp(nl, {XR_TYPE_API_LAYER_PROPERTIES});
        if (nl && XR_SUCCEEDED(xrEnumerateApiLayerProperties(nl, &nl, lp.data())))
            for (auto &l : lp) logf("OpenXR API layer: %s (spec %u.%u.%u, impl %u) %s", l.layerName,
                                    XR_VERSION_MAJOR(l.specVersion), XR_VERSION_MINOR(l.specVersion), XR_VERSION_PATCH(l.specVersion),
                                    l.layerVersion, l.description);
        logf("OpenXR API layers found by the loader: %u", nl);
    } else {
        logf("OpenXR API layers: could not enumerate");
    }
    const char *envs[] = {"XR_API_LAYER_PATH", "XR_ENABLE_API_LAYERS", "XR_RUNTIME_JSON", "XR_LOADER_DEBUG"};
    for (const char *e : envs) {
        char buf[1024];
        const DWORD got = GetEnvironmentVariableA(e, buf, sizeof buf);
        if (got > 0 && got < sizeof buf) logf("OpenXR env %s=%s", e, buf);
    }
    const struct { HKEY root; const char *rn; const wchar_t *sub; const char *kind; } keys[] = {
        {HKEY_LOCAL_MACHINE, "HKLM", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", "implicit"},
        {HKEY_LOCAL_MACHINE, "HKLM", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Explicit", "explicit"},
        {HKEY_CURRENT_USER, "HKCU", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", "implicit"},
        {HKEY_CURRENT_USER, "HKCU", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Explicit", "explicit"}};
    for (auto &k : keys) {
        HKEY h;
        if (RegOpenKeyExW(k.root, k.sub, 0, KEY_READ | KEY_WOW64_64KEY, &h) != ERROR_SUCCESS) continue;
        for (DWORD i = 0;; i++) {
            wchar_t name[1024];
            DWORD nlen = 1024, type = 0, data = 0, dlen = sizeof data;
            if (RegEnumValueW(h, i, name, &nlen, nullptr, &type, (LPBYTE)&data, &dlen) != ERROR_SUCCESS) break;
            char u[2048];
            WideCharToMultiByte(CP_UTF8, 0, name, -1, u, sizeof u, nullptr, nullptr);
            logf("OpenXR registry layer (%s %s): %s [%s]", k.rn, k.kind, u, (type == REG_DWORD && data != 0) ? "disabled" : "enabled");
        }
        RegCloseKey(h);
    }
}

static bool initD3dCopy() {
    // D3D12 copy machinery (runs on SDL's queue, so it is ordered after SDL's own submissions)
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) { logf("CreateFence failed"); return false; }
    g_fenceEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    for (int i = 0; i < kAllocN; i++)
        if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_alloc[i])))) {
            logf("CreateCommandAllocator failed");
            return false;
        }
    if (FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0], nullptr, IID_PPV_ARGS(&g_list)))) {
        logf("CreateCommandList failed");
        return false;
    }
    g_list->Close();
    return true;
}

bool init(void *d3d12Device, void *d3d12Queue) {
    if (g_inited) return true;
    g_dev = (ID3D12Device *)d3d12Device;
    g_queue = (ID3D12CommandQueue *)d3d12Queue;
    if (!g_dev || !g_queue) { logf("OpenXR: no D3D12 device/queue"); return false; }

    logHardware();
    if (g_ovr) {
        if (ovrInit()) return true;
        logf("OpenVR: backend failed, falling back to OpenXR");
        g_ovr = false;
    }
    logApiLayers();

    uint32_t n = 0;
    CHECK(xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr));
    std::vector<XrExtensionProperties> exts(n, {XR_TYPE_EXTENSION_PROPERTIES});
    CHECK(xrEnumerateInstanceExtensionProperties(nullptr, n, &n, exts.data()));
    bool hasD3D12 = false;
    for (auto &e : exts) if (strcmp(e.extensionName, XR_KHR_D3D12_ENABLE_EXTENSION_NAME) == 0) hasD3D12 = true;
    if (!hasD3D12) { logf("OpenXR: runtime has no XR_KHR_D3D12_enable (is SteamVR the active OpenXR runtime?)"); return false; }

    for (auto &e : exts) if (strcmp(e.extensionName, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0) g_gazeExt = true;
    logf("OpenXR extension %s: %s", XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME, g_gazeExt ? "available" : "not offered by the runtime");
    const char *extNames[2] = {XR_KHR_D3D12_ENABLE_EXTENSION_NAME, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME};
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    strncpy(ci.applicationInfo.applicationName, "dirttown-vr", XR_MAX_APPLICATION_NAME_SIZE - 1);
    strncpy(ci.applicationInfo.engineName, "vrprobe", XR_MAX_ENGINE_NAME_SIZE - 1);
    ci.applicationInfo.applicationVersion = 1;
    ci.applicationInfo.engineVersion = 1;
    // Ask for OpenXR 1.0: runtimes that only implement 1.0 (SteamVR) reject newer versions with
    // XR_ERROR_API_VERSION_UNSUPPORTED (-4), while 1.1 runtimes accept a 1.0 request.
    ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
    ci.enabledExtensionCount = g_gazeExt ? 2 : 1;
    ci.enabledExtensionNames = extNames;
    CHECK(xrCreateInstance(&ci, &g_inst));

    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    xrGetInstanceProperties(g_inst, &ip);
    logf("OpenXR runtime: %s (%u.%u.%u)", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
         XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));

    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    CHECK(xrGetSystem(g_inst, &sgi, &g_sys));
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
    XrSystemEyeGazeInteractionPropertiesEXT gazeProps{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
    if (g_gazeExt) sp.next = &gazeProps;
    xrGetSystemProperties(g_inst, g_sys, &sp);
    logf("OpenXR system: %s", sp.systemName);
    if (g_gazeExt) {
        g_gazeSupported = gazeProps.supportsEyeGazeInteraction != 0;
        logf("OpenXR eye tracking: system %s eye gaze interaction", g_gazeSupported ? "SUPPORTS" : "does NOT support");
    }

    PFN_xrGetD3D12GraphicsRequirementsKHR getReq = nullptr;
    CHECK(xrGetInstanceProcAddr(g_inst, "xrGetD3D12GraphicsRequirementsKHR", (PFN_xrVoidFunction *)&getReq));
    XrGraphicsRequirementsD3D12KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
    CHECK(getReq(g_inst, g_sys, &req));
    logf("OpenXR wants adapter LUID %08x:%08x, min feature level 0x%x", (unsigned)req.adapterLuid.HighPart,
         (unsigned)req.adapterLuid.LowPart, (unsigned)req.minFeatureLevel);

    XrGraphicsBindingD3D12KHR gb{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    gb.device = g_dev;
    gb.queue = g_queue;
    XrSessionCreateInfo si{XR_TYPE_SESSION_CREATE_INFO};
    si.next = &gb;
    si.systemId = g_sys;
    CHECK(xrCreateSession(g_inst, &si, &g_sess));

    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1.0f;
    CHECK(xrCreateReferenceSpace(g_sess, &rs, &g_space));
    gazeInit();
    {   // head-locked space for the loading screen (best effort)
        XrReferenceSpaceCreateInfo vs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        vs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        vs.poseInReferenceSpace.orientation.w = 1.0f;
        if (XR_FAILED(xrCreateReferenceSpace(g_sess, &vs, &g_viewSpace))) g_viewSpace = XR_NULL_HANDLE;
    }

    uint32_t vn = 0;
    xrEnumerateViewConfigurationViews(g_inst, g_sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &vn, nullptr);
    std::vector<XrViewConfigurationView> cv(vn, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    if (vn && XR_SUCCEEDED(xrEnumerateViewConfigurationViews(g_inst, g_sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, vn,
                                                              &vn, cv.data())))
        for (uint32_t i = 0; i < vn; i++) {
            logf("OpenXR view %u: recommended %ux%u, max %ux%u", i, cv[i].recommendedImageRectWidth,
                 cv[i].recommendedImageRectHeight, cv[i].maxImageRectWidth, cv[i].maxImageRectHeight);
            if (cv[i].recommendedImageRectWidth > g_recW) g_recW = cv[i].recommendedImageRectWidth;
            if (cv[i].recommendedImageRectHeight > g_recH) g_recH = cv[i].recommendedImageRectHeight;
        }

    if (!initD3dCopy()) return false;

    g_inited = true;
    g_lastActive = GetTickCount64();
    wdStart();
    logf("OpenXR session created, waiting for READY");
    return true;
}

static int g_sessState = 0;
static ULONGLONG g_sessStateT = 0;
static bool g_syncWarned = false;

static void pollEvents() {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(g_inst, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const XrEventDataSessionStateChanged *s = (const XrEventDataSessionStateChanged *)&ev;
            logf("OpenXR session state -> %d", (int)s->state);
            g_sessState = (int)s->state; g_sessStateT = GetTickCount64(); g_syncWarned = false;
            if (s->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                if (XR_SUCCEEDED(xrBeginSession(g_sess, &bi))) { g_running = true; logf("OpenXR session running"); }
            } else if (s->state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(g_sess);
                g_running = false;
            } else if (s->state == XR_SESSION_STATE_EXITING || s->state == XR_SESSION_STATE_LOSS_PENDING) {
                g_running = false;
                g_dead = true;
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            g_dead = true;
        }
        ev = XrEventDataBuffer{XR_TYPE_EVENT_DATA_BUFFER};
    }
}

bool beginFrame() {
    g_lastActive = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_mx);
    g_lastActive = GetTickCount64();
    g_viewsValid = false;
    if (!g_inited || g_dead) return false;
    if (g_ovr) return ovrBeginFrame();
    pollEvents();
    if (!g_running) return false;
    if (g_sessState == XR_SESSION_STATE_SYNCHRONIZED && !g_syncWarned && GetTickCount64() - g_sessStateT > 6000) {
        g_syncWarned = true;
        logf("OpenXR: SteamVR has not shown the game in the headset (session still 'synchronized' after 6 s). The SteamVR dashboard or Home may be in front, or the headset is asleep / not worn. Click 'Resume Game' in the dashboard, or put the headset on. The state should then change to 4 (visible) and 5 (focused).");
    }

    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    LARGE_INTEGER q0, q1, qf;
    QueryPerformanceCounter(&q0);
    if (XR_FAILED(xrWaitFrame(g_sess, &wi, &fs))) return false;
    QueryPerformanceCounter(&q1);
    QueryPerformanceFrequency(&qf);
    g_waitMs = (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    if (XR_FAILED(xrBeginFrame(g_sess, &bi))) return false;
    g_frameBegun = true;
    g_displayTime = fs.predictedDisplayTime;
    if (fs.predictedDisplayPeriod > 0) g_periodMs = (double)fs.predictedDisplayPeriod / 1.0e6;
    g_shouldRender = fs.shouldRender != 0;
    gazePoll();

    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = g_displayTime;
    li.space = g_space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    uint32_t cnt = 0;
    if (XR_FAILED(xrLocateViews(g_sess, &li, &vs, 2, &cnt, views)) || cnt < 2) return false;
    if (!(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) return false;

    for (int i = 0; i < 2; i++) {
        const XrPosef &p = views[i].pose;
        g_eye[i].q[0] = p.orientation.x; g_eye[i].q[1] = p.orientation.y;
        g_eye[i].q[2] = p.orientation.z; g_eye[i].q[3] = p.orientation.w;
        g_eye[i].p[0] = p.position.x; g_eye[i].p[1] = p.position.y; g_eye[i].p[2] = p.position.z;
        g_eye[i].tanL = std::tan(views[i].fov.angleLeft);
        g_eye[i].tanR = std::tan(views[i].fov.angleRight);
        g_eye[i].tanU = std::tan(views[i].fov.angleUp);
        g_eye[i].tanD = std::tan(views[i].fov.angleDown);
        g_eye[i].tanL *= g_fovSH; g_eye[i].tanR *= g_fovSH; g_eye[i].tanU *= g_fovSV; g_eye[i].tanD *= g_fovSV;
    }
    g_viewsValid = true;
    return true;
}

static void destroySwap(Swap &s) {
    if (s.sc != XR_NULL_HANDLE) xrDestroySwapchain(s.sc);
    s = Swap();
}

static bool ensureSwapchain(Swap &s, const char *name, uint32_t w, uint32_t h, int dxgiFormat, bool relaxed) {
    if (s.sc != XR_NULL_HANDLE && s.w == w && s.h == h && s.srcFmt == dxgiFormat) return true;
    destroySwap(s);

    uint32_t n = 0;
    CHECK(xrEnumerateSwapchainFormats(g_sess, 0, &n, nullptr));
    std::vector<int64_t> fmts(n);
    CHECK(xrEnumerateSwapchainFormats(g_sess, n, &n, fmts.data()));
    // DXGI: 87 B8G8R8A8_UNORM, 91 B8G8R8A8_UNORM_SRGB, 28 R8G8B8A8_UNORM, 29 R8G8B8A8_UNORM_SRGB.
    // Copies need the same channel order; the game's output is display-encoded, so prefer the sRGB view.
    int64_t prefer[4] = {0, 0, 0, 0};
    if (dxgiFormat == 87 || dxgiFormat == 91) { prefer[0] = 91; prefer[1] = 87; }
    else if (dxgiFormat == 28 || dxgiFormat == 29) { prefer[0] = 29; prefer[1] = 28; }
    if (relaxed) { prefer[2] = 91; prefer[3] = 87; }  // black/white cursor: channel order does not matter
    int64_t chosen = 0;
    for (int k = 0; k < 4 && !chosen; k++)
        if (prefer[k]) for (int64_t f : fmts) if (f == prefer[k]) { chosen = f; break; }
    if (!chosen) { logf("OpenXR: no swapchain format compatible with source DXGI format %d (%s)", dxgiFormat, name); return false; }

    XrSwapchainCreateInfo sci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sci.format = chosen;
    sci.sampleCount = 1;
    sci.width = w;
    sci.height = h;
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;
    CHECK(xrCreateSwapchain(g_sess, &sci, &s.sc));
    uint32_t cnt = 0;
    CHECK(xrEnumerateSwapchainImages(s.sc, 0, &cnt, nullptr));
    std::vector<XrSwapchainImageD3D12KHR> imgs(cnt, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    CHECK(xrEnumerateSwapchainImages(s.sc, cnt, &cnt, (XrSwapchainImageBaseHeader *)imgs.data()));
    for (auto &im : imgs) s.images.push_back(im.texture);
    s.w = w; s.h = h; s.srcFmt = dxgiFormat;
    s.bgra = (chosen == 87 || chosen == 91);
    logf("OpenXR %s swapchain %ux%u format %lld, %u images", name, w, h, (long long)chosen, cnt);
    return true;
}

static D3D12_RESOURCE_BARRIER transition(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x;
    memset(&x, 0, sizeof x);
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r;
    x.Transition.StateBefore = a;
    x.Transition.StateAfter = b;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return x;
}

static int beginList() {  // returns the allocator index in use
    const int a = g_allocIdx;
    g_allocIdx = (g_allocIdx + 1) % kAllocN;
    if (g_fence->GetCompletedValue() < g_allocFence[a]) {
        const double t0 = qms();
        g_fence->SetEventOnCompletion(g_allocFence[a], g_fenceEvent);
        WaitForSingleObject(g_fenceEvent, 2000);
        g_efT[1] += qms() - t0;
    }
    g_alloc[a]->Reset();
    g_list->Reset(g_alloc[a], nullptr);
    return a;
}

static void endList(int a) {
    g_list->Close();
    ID3D12CommandList *lists[1] = {g_list};
    g_queue->ExecuteCommandLists(1, lists);
    g_queue->Signal(g_fence, ++g_fenceValue);
    g_allocFence[a] = g_fenceValue;
}

static bool acquire(Swap &s, ID3D12Resource **dst) {
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t idx = 0;
    const double t0 = qms();
    CHECK(xrAcquireSwapchainImage(s.sc, &ai, &idx));
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    const XrResult wr = xrWaitSwapchainImage(s.sc, &wi);
    g_efT[0] += qms() - t0;
    if (XR_FAILED(wr)) { logf("OpenXR: xrWaitSwapchainImage failed (result %d)", (int)wr); return false; }
    if (idx >= s.images.size()) return false;
    *dst = s.images[idx];
    return true;
}

static bool release(Swap &s) {
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    const double t0 = qms();
    const XrResult rr = xrReleaseSwapchainImage(s.sc, &ri);
    g_efT[2] += qms() - t0;
    if (XR_FAILED(rr)) { logf("OpenXR: xrReleaseSwapchainImage failed (result %d)", (int)rr); return false; }
    return true;
}

static bool copyToSwap(Swap &s, ID3D12Resource *src) {
    ID3D12Resource *dst = nullptr;
    if (!acquire(s, &dst)) return false;
    const int a = beginList();
    const D3D12_RESOURCE_STATES SRV = (D3D12_RESOURCE_STATES)0xC0;  // ALL_SHADER_RESOURCE: SDL_GPU's default for sampled textures
    D3D12_RESOURCE_BARRIER pre[2] = {transition(dst, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST),
                                     transition(src, SRV, D3D12_RESOURCE_STATE_COPY_SOURCE)};
    g_list->ResourceBarrier(2, pre);
    g_list->CopyResource(dst, src);
    D3D12_RESOURCE_BARRIER post[2] = {transition(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                      transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, SRV)};
    g_list->ResourceBarrier(2, post);
    endList(a);
    return release(s);
}

// ---- mouse cursor image (64x64 straight-alpha RGBA, arrow tip at the top-left) ----
static uint8_t g_curPix[64 * 64 * 4];
static bool g_curMade = false;
static ID3D12Resource *g_curUpload = nullptr;
static UINT64 g_curUploadSize = 0, g_curFenceVal = 0;

static void makeCursor() {
    static const float P[7][2] = {{2, 2}, {2, 38}, {11, 30}, {17, 43}, {24, 40}, {18, 28}, {30, 28}};
    auto inside = [&](float x, float y) {
        bool in = false;
        for (int i = 0, j = 6; i < 7; j = i++)
            if (((P[i][1] > y) != (P[j][1] > y)) &&
                (x < (P[j][0] - P[i][0]) * (y - P[i][1]) / (P[j][1] - P[i][1]) + P[i][0]))
                in = !in;
        return in;
    };
    auto dist = [&](float x, float y) {
        float best = 1e9f;
        for (int i = 0, j = 6; i < 7; j = i++) {
            const float ax = P[j][0], ay = P[j][1], bx = P[i][0], by = P[i][1];
            const float dx = bx - ax, dy = by - ay;
            float t = ((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy);
            t = t < 0 ? 0 : (t > 1 ? 1 : t);
            const float cx = ax + t * dx - x, cy = ay + t * dy - y;
            const float d = std::sqrt(cx * cx + cy * cy);
            if (d < best) best = d;
        }
        return best;
    };
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            int nW = 0, nB = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    const float fx = x + (sx + 0.5f) / 4.0f, fy = y + (sy + 0.5f) / 4.0f;
                    const bool in = inside(fx, fy);
                    const float d = dist(fx, fy);
                    if (in && d > 2.0f) nW++;
                    else if (in || d <= 2.0f) nB++;
                }
            uint8_t *px = &g_curPix[(y * 64 + x) * 4];
            const int n = nW + nB;
            px[0] = px[1] = px[2] = n ? (uint8_t)(255 * nW / n) : 0;
            px[3] = (uint8_t)(255 * n / 16);
        }
}

// v1.0.36: each picture uploads through 3 buffers in turn (was 1): a picture redrawn every frame (the performance overlay) waited
// ~5 ms for the GPU to finish last frame's copy before it could write the buffer again.
struct UpRing { ID3D12Resource *r[3] = {}; UINT64 size[3] = {}, fence[3] = {}; int next = 0; };
static std::unordered_map<ID3D12Resource **, UpRing> g_upRings;
static bool uploadImage(Swap &s, ID3D12Resource *&upCaller, UINT64 &, UINT64 &, const uint8_t *pix, uint32_t pw,
                        uint32_t ph) {
    UpRing &ring = g_upRings[&upCaller];
    const int slot = ring.next;
    ring.next = (ring.next + 1) % 3;
    ID3D12Resource *&up = ring.r[slot];
    UINT64 &upSize = ring.size[slot], &upFence = ring.fence[slot];
    ID3D12Resource *dst = nullptr;
    if (!acquire(s, &dst)) return false;

    const D3D12_RESOURCE_DESC desc = dst->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows = 0;
    UINT64 rowSize = 0, total = 0;
    g_dev->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowSize, &total);

    if (g_fence->GetCompletedValue() < upFence) {  // previous copy still reading the upload buffer
        g_fence->SetEventOnCompletion(upFence, g_fenceEvent);
        WaitForSingleObject(g_fenceEvent, 2000);
    }
    if (!up || upSize < total) {
        if (up) { up->Release(); up = nullptr; }
        D3D12_HEAP_PROPERTIES hp;
        memset(&hp, 0, sizeof hp);
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&up)))) {
            logf("OpenXR: cursor upload buffer failed");
            release(s);
            return false;
        }
        upSize = total;
    }
    uint8_t *mapped = nullptr;
    D3D12_RANGE none{0, 0};
    if (FAILED(up->Map(0, &none, (void **)&mapped))) { release(s); return false; }
    for (UINT y = 0; y < rows && y < ph; y++) {
        uint8_t *dstRow = mapped + fp.Offset + (size_t)y * fp.Footprint.RowPitch;
        const uint8_t *srcRow = pix + (size_t)y * pw * 4;
        if (!s.bgra) memcpy(dstRow, srcRow, (size_t)pw * 4);
        else for (uint32_t x = 0; x < pw; x++) {
            dstRow[4 * x + 0] = srcRow[4 * x + 2];
            dstRow[4 * x + 1] = srcRow[4 * x + 1];
            dstRow[4 * x + 2] = srcRow[4 * x + 0];
            dstRow[4 * x + 3] = srcRow[4 * x + 3];
        }
    }
    up->Unmap(0, nullptr);

    const int a = beginList();
    D3D12_RESOURCE_BARRIER pre = transition(dst, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
    g_list->ResourceBarrier(1, &pre);
    D3D12_TEXTURE_COPY_LOCATION dl, sl;
    memset(&dl, 0, sizeof dl);
    memset(&sl, 0, sizeof sl);
    dl.pResource = dst;
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dl.SubresourceIndex = 0;
    sl.pResource = up;
    sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint = fp;
    g_list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    D3D12_RESOURCE_BARRIER post = transition(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g_list->ResourceBarrier(1, &post);
    endList(a);
    upFence = g_fenceValue;
    return release(s);
}

static void quatToMat(const float q[4], float m[9]) {  // row-major rotation matrix of the unit quaternion x,y,z,w
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y - z * w);     m[2] = 2 * (x * z + y * w);
    m[3] = 2 * (x * y + z * w);     m[4] = 1 - 2 * (x * x + z * z); m[5] = 2 * (y * z - x * w);
    m[6] = 2 * (x * z - y * w);     m[7] = 2 * (y * z + x * w);     m[8] = 1 - 2 * (x * x + y * y);
}
static Swap g_dbgSw[2], g_vigSw[2];
static ID3D12Resource *g_vigUp[2] = {nullptr, nullptr};
static UINT64 g_vigUpSize[2] = {0, 0}, g_vigFence[2] = {0, 0};
static ID3D12Resource *g_dbgUp[2] = {nullptr, nullptr};
static UINT64 g_dbgUpSize[2] = {0, 0}, g_dbgFence[2] = {0, 0};
static ID3D12Resource *g_panelUpload = nullptr;
static UINT64 g_panelUploadSize = 0, g_panelFenceVal = 0;
static ID3D12Resource *g_hudUpload = nullptr;
static UINT64 g_hudUploadSize = 0, g_hudFenceVal = 0;
static ID3D12Resource *g_musUpload = nullptr;
static ID3D12Resource *g_aimUpload = nullptr;
static UINT64 g_aimUploadSize = 0, g_aimFenceVal = 0;
static UINT64 g_musUploadSize = 0, g_musFenceVal = 0;
static ID3D12Resource *g_camUpload = nullptr;
static UINT64 g_camUploadSize = 0, g_camFenceVal = 0;

static bool uploadCursor(Swap &s) {
    if (!g_curMade) { makeCursor(); g_curMade = true; }
    return uploadImage(s, g_curUpload, g_curUploadSize, g_curFenceVal, g_curPix, 64, 64);
}

static void fillQuad(XrCompositionLayerQuad &l, const Swap &s, const Quad &q, XrCompositionLayerFlags flags, XrSpace sp = XR_NULL_HANDLE) {
    l.layerFlags = flags;
    l.space = sp != XR_NULL_HANDLE ? sp : g_space;
    l.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    l.subImage.swapchain = s.sc;
    l.subImage.imageRect.offset = {0, 0};
    l.subImage.imageRect.extent = {(int32_t)s.w, (int32_t)s.h};
    l.subImage.imageArrayIndex = 0;
    l.pose.orientation = {q.q[0], q.q[1], q.q[2], q.q[3]};
    l.pose.position = {q.p[0], q.p[1], q.p[2]};
    l.size = {q.w, q.h};
}

// ---------------------------------------------------------------------------------------------------------------------------
// OpenVR backend (vrprobe.ini backend_openvr=1): same frame contract as the OpenXR path, talking to SteamVR through openvr_api.dll.
// Scene: the two eye images are copied into private D3D12 textures and handed to IVRCompositor::Submit with the head pose they were
// rendered at. UI / options panel / cursor / loading screen are IVROverlay overlays. No eye gaze, no per-eye debug quads.
// ---------------------------------------------------------------------------------------------------------------------------
static vr::IVRSystem *g_vrs = nullptr;
static vr::IVRCompositor *g_vrc = nullptr;
static vr::IVROverlay *g_vro = nullptr;
struct OvrTex { ID3D12Resource *res = nullptr; uint32_t w = 0, h = 0; int fmt = 0; };
static OvrTex g_ovrEye[2], g_ovrUi;
static float g_ovrHead[2][12];                 // head pose (row-major 3x4) each eye image was rendered at
static float g_ovrHeadNow[12];
static bool g_ovrRendered[2] = {false, false}, g_ovrExact[2] = {false, false};
static float g_ovrTH[2] = {1, 1}, g_ovrTV[2] = {1, 1};
struct OvrOv { vr::VROverlayHandle_t h = vr::k_ulOverlayHandleInvalid; bool shown = false; OvrTex tex; ID3D12Resource *up = nullptr; UINT64 upSize = 0, upFence = 0; };
static OvrOv g_ovUi, g_ovPanel, g_ovCur, g_ovLoad, g_ovHud, g_ovVig, g_ovMus, g_ovAim, g_ovCam;
static std::vector<uint8_t> g_ovVigLast;  // the vignette image last sent (uploaded again only when it changes)
static unsigned g_ovrErrs = 0;
static int g_ovrLastErr = 0;

static void mul34(const float a[12], const float b[12], float o[12]) {  // o = a * b (both row-major 3x4, affine)
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) o[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c];
        o[r * 4 + 3] = a[r * 4] * b[3] + a[r * 4 + 1] * b[7] + a[r * 4 + 2] * b[11] + a[r * 4 + 3];
    }
}

static void matToQuat(const float m[12], float q[4]) {  // rotation part of a row-major 3x4 -> quaternion x,y,z,w
    const float r00 = m[0], r01 = m[1], r02 = m[2], r10 = m[4], r11 = m[5], r12 = m[6], r20 = m[8], r21 = m[9], r22 = m[10];
    const float tr = r00 + r11 + r22;
    if (tr > 0.0f) {
        const float s = std::sqrt(tr + 1.0f) * 2.0f;
        q[3] = 0.25f * s; q[0] = (r21 - r12) / s; q[1] = (r02 - r20) / s; q[2] = (r10 - r01) / s;
    } else if (r00 > r11 && r00 > r22) {
        const float s = std::sqrt(1.0f + r00 - r11 - r22) * 2.0f;
        q[3] = (r21 - r12) / s; q[0] = 0.25f * s; q[1] = (r01 + r10) / s; q[2] = (r02 + r20) / s;
    } else if (r11 > r22) {
        const float s = std::sqrt(1.0f + r11 - r00 - r22) * 2.0f;
        q[3] = (r02 - r20) / s; q[0] = (r01 + r10) / s; q[1] = 0.25f * s; q[2] = (r12 + r21) / s;
    } else {
        const float s = std::sqrt(1.0f + r22 - r00 - r11) * 2.0f;
        q[3] = (r10 - r01) / s; q[0] = (r02 + r20) / s; q[1] = (r12 + r21) / s; q[2] = 0.25f * s;
    }
    const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (n > 0.0f) for (int i = 0; i < 4; i++) q[i] /= n;
}

static void quadToMat34(const Quad &q, vr::HmdMatrix34_t &o) {
    float R[9];
    quatToMat(q.q, R);
    for (int r = 0; r < 3; r++) { for (int c = 0; c < 3; c++) o.m[r][c] = R[3 * r + c]; o.m[r][3] = q.p[r]; }
}

static void logTrackedString(const char *label, vr::ETrackedDeviceProperty prop) {
    char buf[256] = {};
    vr::ETrackedPropertyError pe = vr::TrackedProp_Success;
    g_vrs->GetStringTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, prop, buf, sizeof buf, &pe);
    if (pe == vr::TrackedProp_Success) logf("OpenVR %s: %s", label, buf);
}

static bool ovrInit() {
    if (!LoadLibraryA("openvr_api.dll")) {
        logf("OpenVR: openvr_api.dll not found next to vrprobe.dll (press INSTALL AND UPDATE in the launcher)");
        return false;
    }
    if (!vr::VR_IsRuntimeInstalled()) { logf("OpenVR: no SteamVR runtime installed"); return false; }
    vr::EVRInitError err = vr::VRInitError_None;
    g_vrs = vr::VR_Init(&err, vr::VRApplication_Scene);
    if (!g_vrs || err != vr::VRInitError_None) {
        logf("OpenVR: VR_Init failed: %s", vr::VR_GetVRInitErrorAsEnglishDescription(err));
        g_vrs = nullptr;
        return false;
    }
    g_vrc = vr::VRCompositor();
    g_vro = vr::VROverlay();
    if (!g_vrc) {
        logf("OpenVR: compositor interface unavailable");
        vr::VR_Shutdown();
        g_vrs = nullptr;
        return false;
    }
    logf("OpenVR: initialised (scene application), overlay interface %s", g_vro ? "available" : "MISSING");
    logTrackedString("tracking system", vr::Prop_TrackingSystemName_String);
    logTrackedString("headset model", vr::Prop_ModelNumber_String);
    logTrackedString("driver", vr::Prop_ManufacturerName_String);
    uint32_t rw = 0, rh = 0;
    g_vrs->GetRecommendedRenderTargetSize(&rw, &rh);
    logf("OpenVR recommended render target per eye: %ux%u", rw, rh);
    g_recW = rw; g_recH = rh;
    {
        vr::ETrackedPropertyError pe = vr::TrackedProp_Success;
        const float hz = g_vrs->GetFloatTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_DisplayFrequency_Float, &pe);
        if (pe == vr::TrackedProp_Success && hz > 20.0f) { g_periodMs = 1000.0 / (double)hz; logf("OpenVR display refresh: %.1f Hz", hz); }
    }
    g_vrc->SetTrackingSpace(vr::TrackingUniverseSeated);
    if (!initD3dCopy()) { vr::VR_Shutdown(); g_vrs = nullptr; return false; }
    g_inited = true;
    g_running = true;
    g_lastActive = GetTickCount64();
    wdStart();
    logf("OpenVR backend running");
    return true;
}

static bool ovrBeginFrame() {
    vr::VREvent_t ev;
    while (g_vrs->PollNextEvent(&ev, sizeof ev)) {
        if (ev.eventType == vr::VREvent_Quit) {
            logf("OpenVR: SteamVR asked the application to quit");
            g_vrs->AcknowledgeQuit_Exiting();
            g_running = false;
            g_dead = true;
        }
    }
    if (!g_running) return false;
    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
    LARGE_INTEGER q0, q1, qf;
    QueryPerformanceCounter(&q0);
    const vr::EVRCompositorError ce = g_vrc->WaitGetPoses(poses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
    QueryPerformanceCounter(&q1);
    QueryPerformanceFrequency(&qf);
    g_waitMs = (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
    g_frameBegun = true;
    g_shouldRender = (ce == vr::VRCompositorError_None);
    {  // display time for the steady game clock: SteamVR's vsync counter x refresh period, so it moves in exact display steps
        float sinceVs = 0.0f;
        uint64_t vsN = 0;
        if (g_periodMs > 0.0 && g_vrs->GetTimeSinceLastVsync(&sinceVs, &vsN))
            g_displayTime = (XrTime)((double)(vsN + 2) * g_periodMs * 1e6);
        else  // no vsync info: wall clock (the steady clock then follows real time, like before)
            g_displayTime = (XrTime)((double)q1.QuadPart * 1e9 / (double)qf.QuadPart);
    }
    if ((int)ce != g_ovrLastErr) {
        g_ovrLastErr = (int)ce;
        logf("OpenVR: WaitGetPoses result %d%s", (int)ce, ce == vr::VRCompositorError_None ? " (ok)" : (ce == vr::VRCompositorError_DoNotHaveFocus ? " (do not have focus: dashboard or another app is in front)" : ""));
    }
    const vr::TrackedDevicePose_t &hp = poses[vr::k_unTrackedDeviceIndex_Hmd];
    if (!hp.bPoseIsValid || !hp.bDeviceIsConnected) return false;
    for (int r = 0; r < 3; r++) for (int c = 0; c < 4; c++) g_ovrHeadNow[r * 4 + c] = hp.mDeviceToAbsoluteTracking.m[r][c];
    for (int i = 0; i < 2; i++) {
        const vr::HmdMatrix34_t t = g_vrs->GetEyeToHeadTransform(i ? vr::Eye_Right : vr::Eye_Left);
        float T[12], E[12];
        for (int r = 0; r < 3; r++) for (int c = 0; c < 4; c++) T[r * 4 + c] = t.m[r][c];
        mul34(g_ovrHeadNow, T, E);
        matToQuat(E, g_eye[i].q);
        g_eye[i].p[0] = E[3]; g_eye[i].p[1] = E[7]; g_eye[i].p[2] = E[11];
        float l, r, tp, bt;
        g_vrs->GetProjectionRaw(i ? vr::Eye_Right : vr::Eye_Left, &l, &r, &tp, &bt);
        // OpenVR reports top/bottom with y pointing down (top is negative); normalise to up-positive tangents
        g_eye[i].tanL = l; g_eye[i].tanR = r;
        g_eye[i].tanU = std::fmax(-tp, -bt);
        g_eye[i].tanD = std::fmin(-tp, -bt);
        g_eye[i].tanL *= g_fovSH; g_eye[i].tanR *= g_fovSH; g_eye[i].tanU *= g_fovSV; g_eye[i].tanD *= g_fovSV;
    }
    g_viewsValid = true;
    return true;
}

static bool ovrEnsureTex(OvrTex &t, uint32_t w, uint32_t h, int fmt) {
    if (t.res && t.w == w && t.h == h && t.fmt == fmt) return true;
    if (t.res) { gpuIdle(); t.res->Release(); t.res = nullptr; }
    D3D12_HEAP_PROPERTIES hp;
    memset(&hp, 0, sizeof hp);
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d;
    memset(&d, 0, sizeof d);
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = (DXGI_FORMAT)fmt;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, (D3D12_RESOURCE_STATES)0x80, nullptr, IID_PPV_ARGS(&t.res)))) {
        logf("OpenVR: could not create a %ux%u texture (format %d)", w, h, fmt);
        t.res = nullptr;
        return false;
    }
    t.w = w; t.h = h; t.fmt = fmt;
    logf("OpenVR: created %ux%u texture (format %d)", w, h, fmt);
    return true;
}

static void ovrCopyTex(OvrTex &t, ID3D12Resource *src) {  // t.res is kept in PIXEL_SHADER_RESOURCE, as Submit / SetOverlayTexture want
    const D3D12_RESOURCE_STATES PSR = (D3D12_RESOURCE_STATES)0x80;
    const D3D12_RESOURCE_STATES SRV = (D3D12_RESOURCE_STATES)0xC0;
    const int a = beginList();
    D3D12_RESOURCE_BARRIER pre[2] = {transition(t.res, PSR, D3D12_RESOURCE_STATE_COPY_DEST), transition(src, SRV, D3D12_RESOURCE_STATE_COPY_SOURCE)};
    g_list->ResourceBarrier(2, pre);
    g_list->CopyResource(t.res, src);
    D3D12_RESOURCE_BARRIER post[2] = {transition(t.res, D3D12_RESOURCE_STATE_COPY_DEST, PSR), transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, SRV)};
    g_list->ResourceBarrier(2, post);
    endList(a);
}

static bool ovrOvEnsure(OvrOv &o, const char *key, const char *name, uint32_t sort) {
    if (!g_vro) return false;
    if (o.h != vr::k_ulOverlayHandleInvalid) return true;
    if (g_vro->CreateOverlay(key, name, &o.h) != vr::VROverlayError_None) { o.h = vr::k_ulOverlayHandleInvalid; return false; }
    g_vro->SetOverlaySortOrder(o.h, sort);
    g_vro->SetOverlayAlpha(o.h, 1.0f);
    return true;
}

static void ovrOvHide(OvrOv &o) {
    if (o.shown && g_vro && o.h != vr::k_ulOverlayHandleInvalid) g_vro->HideOverlay(o.h);
    o.shown = false;
}

static void ovrOvShow(OvrOv &o, const Quad &q) {
    vr::HmdMatrix34_t m;
    quadToMat34(q, m);
    g_vro->SetOverlayWidthInMeters(o.h, q.w);
    g_vro->SetOverlayTransformAbsolute(o.h, vr::TrackingUniverseSeated, &m);
    if (!o.shown) { g_vro->ShowOverlay(o.h); o.shown = true; }
}

// CPU image (RGBA8, straight alpha) -> private GPU texture -> SetOverlayTexture, refreshed every call.
static void ovrOvImage(OvrOv &o, const uint8_t *pix, uint32_t pw, uint32_t ph) {
    if (!ovrEnsureTex(o.tex, pw, ph, 28)) return;
    const D3D12_RESOURCE_DESC desc = o.tex.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows = 0;
    UINT64 rowSize = 0, total = 0;
    g_dev->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowSize, &total);
    if (g_fence->GetCompletedValue() < o.upFence) {
        g_fence->SetEventOnCompletion(o.upFence, g_fenceEvent);
        WaitForSingleObject(g_fenceEvent, 2000);
    }
    if (!o.up || o.upSize < total) {
        if (o.up) { o.up->Release(); o.up = nullptr; }
        D3D12_HEAP_PROPERTIES hp;
        memset(&hp, 0, sizeof hp);
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd;
        memset(&bd, 0, sizeof bd);
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&o.up)))) {
            logf("OpenVR: overlay upload buffer failed");
            o.up = nullptr;
            return;
        }
        o.upSize = total;
    }
    uint8_t *mapped = nullptr;
    D3D12_RANGE none{0, 0};
    if (FAILED(o.up->Map(0, &none, (void **)&mapped))) return;
    for (UINT y = 0; y < rows && y < ph; y++) memcpy(mapped + fp.Offset + (size_t)y * fp.Footprint.RowPitch, pix + (size_t)y * pw * 4, (size_t)pw * 4);
    o.up->Unmap(0, nullptr);
    const D3D12_RESOURCE_STATES PSR = (D3D12_RESOURCE_STATES)0x80;
    const int a = beginList();
    D3D12_RESOURCE_BARRIER pre = transition(o.tex.res, PSR, D3D12_RESOURCE_STATE_COPY_DEST);
    g_list->ResourceBarrier(1, &pre);
    D3D12_TEXTURE_COPY_LOCATION dl, sl;
    memset(&dl, 0, sizeof dl);
    memset(&sl, 0, sizeof sl);
    dl.pResource = o.tex.res;
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sl.pResource = o.up;
    sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint = fp;
    g_list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    D3D12_RESOURCE_BARRIER post = transition(o.tex.res, D3D12_RESOURCE_STATE_COPY_DEST, PSR);
    g_list->ResourceBarrier(1, &post);
    endList(a);
    o.upFence = g_fenceValue;
    vr::D3D12TextureData_t td;
    td.m_pResource = o.tex.res;
    td.m_pCommandQueue = g_queue;
    td.m_nNodeMask = 0;
    vr::Texture_t tex;
    tex.handle = &td;
    tex.eType = vr::TextureType_DirectX12;
    tex.eColorSpace = vr::ColorSpace_Auto;
    const vr::EVROverlayError oe = g_vro->SetOverlayTexture(o.h, &tex);
    if (oe != vr::VROverlayError_None && ++g_ovrErrs <= 10) logf("OpenVR: SetOverlayTexture failed (%d)", (int)oe);
}

// Comfort vignette: OpenVR overlays cannot be limited to one eye, so one head-locked overlay covers both eyes' views.
// It sits 2.5 m out, where the two eyes see it within about 1.5 % of its width of each other, so the soft edge shows no double image.
static void ovrVignette(const Overlay &ov) {
    if (!(g_shouldRender && g_viewsValid && ov.vigPix && ov.vigW && ov.vigH) ||
        !ovrOvEnsure(g_ovVig, "dirttown.vr.vignette", "Dirt Town VR Vignette", 5)) {
        ovrOvHide(g_ovVig);
        return;
    }
    const float D = 2.5f;
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (int i = 0; i < 2; i++) {  // each eye's view corners in head space, met with the plane z = -D
        const vr::HmdMatrix34_t t = g_vrs->GetEyeToHeadTransform(i ? vr::Eye_Right : vr::Eye_Left);
        float l, r, tp, bt;
        g_vrs->GetProjectionRaw(i ? vr::Eye_Right : vr::Eye_Left, &l, &r, &tp, &bt);
        const float xs[2] = {l, r}, ys[2] = {-tp, -bt};
        for (int a = 0; a < 2; a++)
            for (int b = 0; b < 2; b++) {
                const float d[3] = {xs[a], ys[b], -1.0f};
                float w[3];
                for (int k = 0; k < 3; k++) w[k] = t.m[k][0] * d[0] + t.m[k][1] * d[1] + t.m[k][2] * d[2];
                if (w[2] > -0.05f) continue;  // a corner at 90 deg or more to the side: leave it to the others
                const float s = (-D - t.m[2][3]) / w[2];
                const float px = t.m[0][3] + w[0] * s, py = t.m[1][3] + w[1] * s;
                x0 = std::fmin(x0, px); x1 = std::fmax(x1, px);
                y0 = std::fmin(y0, py); y1 = std::fmax(y1, py);
            }
    }
    if (!(x1 > x0 + 0.1f && y1 > y0 + 0.1f)) { ovrOvHide(g_ovVig); return; }
    const size_t n = (size_t)ov.vigW * ov.vigH * 4;
    if (g_ovVigLast.size() != n || memcmp(g_ovVigLast.data(), ov.vigPix, n) != 0) {
        g_ovVigLast.assign(ov.vigPix, ov.vigPix + n);
        ovrOvImage(g_ovVig, ov.vigPix, ov.vigW, ov.vigH);
    }
    const float W = x1 - x0, H = y1 - y0;
    vr::HmdMatrix34_t m = {{{1, 0, 0, 0.5f * (x0 + x1)}, {0, 1, 0, 0.5f * (y0 + y1)}, {0, 0, 1, -D}}};
    g_vro->SetOverlayWidthInMeters(g_ovVig.h, W);
    g_vro->SetOverlayTexelAspect(g_ovVig.h, (W / (float)ov.vigW) / (H / (float)ov.vigH));
    g_vro->SetOverlayTransformTrackedDeviceRelative(g_ovVig.h, vr::k_unTrackedDeviceIndex_Hmd, &m);
    if (!g_ovVig.shown) {
        g_vro->ShowOverlay(g_ovVig.h);
        g_ovVig.shown = true;
        logf("OpenVR vignette overlay: %.2f x %.2f m at %.1f m, centre %.3f %.3f", W, H, D, 0.5f * (x0 + x1), 0.5f * (y0 + y1));
    }
}

static void ovrEndFrame(int renderedEye, void *eyeResource, uint32_t w, uint32_t h, int dxgiFormat, float tH, float tV, const Overlay &ov) {
    auto copyEye = [&](int e, void *res, float th, float tv) {
        if (!(g_shouldRender && g_viewsValid && (e == 0 || e == 1) && res)) return;
        if (!ovrEnsureTex(g_ovrEye[e], w, h, dxgiFormat)) return;
        ovrCopyTex(g_ovrEye[e], (ID3D12Resource *)res);
        memcpy(g_ovrHead[e], g_ovrHeadNow, sizeof g_ovrHeadNow);
        g_ovrTH[e] = th; g_ovrTV[e] = tv; g_ovrExact[e] = ov.exactFov;
        g_ovrRendered[e] = true;
    };
    copyEye(renderedEye, eyeResource, tH, tV);
    copyEye(ov.eye2, ov.eye2Res, ov.eye2TanH, ov.eye2TanV);

    if (g_shouldRender && g_viewsValid && g_ovrRendered[0] && g_ovrRendered[1]) {
        for (int i = 0; i < 2; i++) {
            vr::D3D12TextureData_t td;
            td.m_pResource = g_ovrEye[i].res;
            td.m_pCommandQueue = g_queue;
            td.m_nNodeMask = 0;
            vr::VRTextureWithPose_t tex;
            tex.handle = &td;
            tex.eType = vr::TextureType_DirectX12;
            tex.eColorSpace = vr::ColorSpace_Auto;
            for (int r = 0; r < 3; r++) for (int c = 0; c < 4; c++) tex.mDeviceToAbsoluteTracking.m[r][c] = g_ovrHead[i][r * 4 + c];
            vr::VRTextureBounds_t b = {0.0f, 0.0f, 1.0f, 1.0f};
            if (!g_ovrExact[i]) {  // the image covers a symmetric frustum: crop it to what this eye's lens actually shows
                const Eye &E = g_eye[i];
                const float th = g_ovrTH[i], tv = g_ovrTV[i];
                auto cl = [](float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); };
                b.uMin = cl((E.tanL + th) / (2.0f * th));
                b.uMax = cl((E.tanR + th) / (2.0f * th));
                b.vMin = cl((tv - E.tanU) / (2.0f * tv));
                b.vMax = cl((tv - E.tanD) / (2.0f * tv));
            }
            const vr::EVRCompositorError se = g_vrc->Submit(i ? vr::Eye_Right : vr::Eye_Left, &tex, &b, vr::Submit_TextureWithPose);
            if (se != vr::VRCompositorError_None && ++g_ovrErrs <= 10) logf("OpenVR: Submit eye %d failed (%d)", i, (int)se);
        }
    }

    ovrOvHide(g_ovLoad);  // the game is rendering again
    if (g_vro) {
        ovrVignette(ov);
        bool uiOk = false;
        if (g_shouldRender && ov.uiRes && ovrEnsureTex(g_ovrUi, ov.uiW, ov.uiH, ov.uiFmt) && ovrOvEnsure(g_ovUi, "dirttown.vr.ui", "Dirt Town VR UI", 10)) {
            ovrCopyTex(g_ovrUi, (ID3D12Resource *)ov.uiRes);
            vr::D3D12TextureData_t td;
            td.m_pResource = g_ovrUi.res;
            td.m_pCommandQueue = g_queue;
            td.m_nNodeMask = 0;
            vr::Texture_t tex;
            tex.handle = &td;
            tex.eType = vr::TextureType_DirectX12;
            tex.eColorSpace = vr::ColorSpace_Auto;
            g_vro->SetOverlayFlag(g_ovUi.h, vr::VROverlayFlags_IsPremultiplied, true);
            g_vro->SetOverlayTexture(g_ovUi.h, &tex);
            ovrOvShow(g_ovUi, ov.ui);
            uiOk = true;
        }
        if (!uiOk) ovrOvHide(g_ovUi);

        if (g_shouldRender && ov.panelPix && ov.panelW && ov.panelH && ovrOvEnsure(g_ovPanel, "dirttown.vr.panel", "Dirt Town VR Menu", 20)) {
            ovrOvImage(g_ovPanel, ov.panelPix, ov.panelW, ov.panelH);
            ovrOvShow(g_ovPanel, ov.panel);
        } else ovrOvHide(g_ovPanel);

        if (g_shouldRender && ov.hudPix && ov.hudW && ov.hudH && ovrOvEnsure(g_ovHud, "dirttown.vr.perf", "Dirt Town VR Performance", 25)) {
            ovrOvImage(g_ovHud, ov.hudPix, ov.hudW, ov.hudH);
            ovrOvShow(g_ovHud, ov.hud);
        } else ovrOvHide(g_ovHud);
        if (g_shouldRender && ov.musPix && ov.musW && ov.musH && ovrOvEnsure(g_ovMus, "dirttown.vr.music", "Dirt Town VR Music", 26)) {
            ovrOvImage(g_ovMus, ov.musPix, ov.musW, ov.musH);
            ovrOvShow(g_ovMus, ov.mus);
        } else ovrOvHide(g_ovMus);
        if (g_shouldRender && ov.aimPix && ov.aimW && ov.aimH && ovrOvEnsure(g_ovAim, "dirttown.vr.aim", "Dirt Town VR Aim", 27)) {
            ovrOvImage(g_ovAim, ov.aimPix, ov.aimW, ov.aimH);
            ovrOvShow(g_ovAim, ov.aim);
        } else ovrOvHide(g_ovAim);
        if (g_shouldRender && ov.camPix && ov.camW && ov.camH && ovrOvEnsure(g_ovCam, "dirttown.vr.rearcam", "Dirt Town VR Reverse Camera", 24)) {
            ovrOvImage(g_ovCam, ov.camPix, ov.camW, ov.camH);
            ovrOvShow(g_ovCam, ov.cam);
        } else ovrOvHide(g_ovCam);

        if (g_shouldRender && uiOk && ov.cursor && ovrOvEnsure(g_ovCur, "dirttown.vr.cursor", "Dirt Town VR Cursor", 30)) {
            if (!g_curMade) { makeCursor(); g_curMade = true; }
            ovrOvImage(g_ovCur, g_curPix, 64, 64);
            ovrOvShow(g_ovCur, ov.cur);
        } else ovrOvHide(g_ovCur);
    }
    g_frameBegun = false;
    g_framesSubmitted++;
    if (g_framesSubmitted == 1 || g_framesSubmitted % 1800 == 0)
        logf("OpenVR frames submitted: %u (shouldRender %d, submit errors %u)", g_framesSubmitted, g_shouldRender ? 1 : 0, g_ovrErrs);
}

// Loading screen: a head-locked overlay (the scene keeps its last frame) while WaitGetPoses keeps the compositor loop alive.
static void ovrLoadingShow(double t);
static void ovrLoadingFrame(double t) {
    if (!g_running || !g_vrc) return;
    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
    g_vrc->WaitGetPoses(poses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
    ovrLoadingShow(t);
}
static void ovrLoadingShow(double t) {  // v1.1.0: also used for game frames while the loading screen is held
    if (!g_running || !g_vrc) return;
    ovrOvHide(g_ovVig);  // no vignette over the loading screen
    if (!g_loadFn || !g_vro || !ovrOvEnsure(g_ovLoad, "dirttown.vr.loading", "Dirt Town VR Loading", 40)) return;
    static std::vector<uint8_t> pix;
    pix.resize((size_t)LOAD_W * LOAD_H * 4);
    g_loadFn(t, pix.data(), LOAD_W, LOAD_H);
    ovrOvImage(g_ovLoad, pix.data(), LOAD_W, LOAD_H);
    vr::HmdMatrix34_t m = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -1.6f}}};
    g_vro->SetOverlayWidthInMeters(g_ovLoad.h, 1.2f);
    g_vro->SetOverlayTransformTrackedDeviceRelative(g_ovLoad.h, vr::k_unTrackedDeviceIndex_Hmd, &m);
    if (!g_ovLoad.shown) { g_vro->ShowOverlay(g_ovLoad.h); g_ovLoad.shown = true; }
}


// v1.1.0: while the game loads, the loading screen is held: it keeps one animation clock (from the hold's start) whether the game
// sends frames or stalls, and it stays where it was first put in the room (1.6 m ahead of your head, level), instead of being
// stuck to the headset.
static std::atomic<unsigned long long> g_loadHoldT0{0};
static bool g_loadPlaced = false;
static XrPosef g_loadPose{};
void setLoadingHold(bool on) {
    if (on) { unsigned long long z = 0; g_loadHoldT0.compare_exchange_strong(z, GetTickCount64()); }
    else g_loadHoldT0 = 0;
}
static bool loadingLayer(XrCompositionLayerQuad &ql, double t) {  // renders the loading picture and fills its layer (under g_mx)
    if (g_viewSpace == XR_NULL_HANDLE || !g_loadFn) return false;
    static std::vector<uint8_t> pix;
    pix.resize((size_t)LOAD_W * LOAD_H * 4);
    g_loadFn(t, pix.data(), LOAD_W, LOAD_H);
    if (!ensureSwapchain(g_load, "loading", LOAD_W, LOAD_H, 28, true) ||
        !uploadImage(g_load, g_loadUpload, g_loadUploadSize, g_loadFenceVal, pix.data(), LOAD_W, LOAD_H))
        return false;
    if (!g_loadPlaced && g_viewsValid) {
        const float *q = g_eye[0].q;  // forward of the left eye (-z), level
        const float fx = -2.0f * (q[0] * q[2] + q[3] * q[1]), fz = -(1.0f - 2.0f * (q[0] * q[0] + q[1] * q[1]));
        const float n = std::sqrt(fx * fx + fz * fz);
        if (n > 1e-3f) {
            const float ux = fx / n, uz = fz / n, th = std::atan2(-ux, -uz);
            g_loadPose.orientation = {0.0f, std::sin(th * 0.5f), 0.0f, std::cos(th * 0.5f)};
            g_loadPose.position = {(g_eye[0].p[0] + g_eye[1].p[0]) * 0.5f + 1.6f * ux, (g_eye[0].p[1] + g_eye[1].p[1]) * 0.5f,
                                   (g_eye[0].p[2] + g_eye[1].p[2]) * 0.5f + 1.6f * uz};
            g_loadPlaced = true;
        }
    }
    Quad qd{};
    if (g_loadPlaced) {
        qd.q[0] = g_loadPose.orientation.x; qd.q[1] = g_loadPose.orientation.y; qd.q[2] = g_loadPose.orientation.z; qd.q[3] = g_loadPose.orientation.w;
        qd.p[0] = g_loadPose.position.x; qd.p[1] = g_loadPose.position.y; qd.p[2] = g_loadPose.position.z;
    } else { qd.q[3] = 1.0f; qd.p[2] = -1.6f; }
    qd.w = 1.2f;
    qd.h = 0.6f;
    fillQuad(ql, g_load, qd, 0, g_loadPlaced ? XR_NULL_HANDLE : g_viewSpace);
    return true;
}

void endFrame(int renderedEye, void *eyeResource, uint32_t w, uint32_t h, int dxgiFormat, float renderedTanH,
              float renderedTanV, const Overlay &ov) {
    g_lastActive = GetTickCount64();
    for (int i = 0; i < 5; i++) g_efT[i] = 0;
    const double tEf0 = qms();
    std::lock_guard<std::mutex> lk(g_mx);
    struct Touch { double t0; ~Touch() { g_lastActive = GetTickCount64(); g_efT[4] = qms() - t0; } } touch_{tEf0};
    if (!g_frameBegun) return;
    if (g_ovr && ov.loadingOnly && g_loadFn) {  // v1.1.0: loading hold on OpenVR: the loading overlay, no game picture
        const unsigned long long h0 = g_loadHoldT0;
        ovrLoadingShow(h0 ? (GetTickCount64() - h0) / 1000.0 : 0.0);
        g_frameBegun = false;
        return;
    }
    if (g_ovr) { ovrEndFrame(renderedEye, eyeResource, w, h, dxgiFormat, renderedTanH, renderedTanV, ov); return; }
    if (ov.loadingOnly && g_loadFn) {  // v1.1.0: the game is loading: the loading screen alone, the game's own picture held back
        const unsigned long long h0 = g_loadHoldT0;
        XrCompositionLayerQuad ql{XR_TYPE_COMPOSITION_LAYER_QUAD};
        const XrCompositionLayerBaseHeader *one[1] = {(const XrCompositionLayerBaseHeader *)&ql};
        const bool ok = g_shouldRender && loadingLayer(ql, h0 ? (GetTickCount64() - h0) / 1000.0 : 0.0);
        XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
        ei.displayTime = g_displayTime;
        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        ei.layerCount = ok ? 1 : 0;
        ei.layers = ok ? one : nullptr;
        const XrResult r = xrEndFrame(g_sess, &ei);
        if (XR_FAILED(r)) logf("OpenXR: xrEndFrame (loading) failed (%d)", (int)r);
        g_frameBegun = false;
        g_framesSubmitted++;
        return;
    }
    g_loadPlaced = false;  // a game frame: the next loading screen is placed afresh

    auto copyEye = [&](int e, void *res, float tH, float tV) {
        if (!(g_shouldRender && g_viewsValid && (e == 0 || e == 1) && res)) return;
        if (ensureSwapchain(g_swap[e], e ? "eye 1" : "eye 0", w, h, dxgiFormat, false) &&
            copyToSwap(g_swap[e], (ID3D12Resource *)res)) {
            Swap &s = g_swap[e];
            s.pose.orientation = {g_eye[e].q[0], g_eye[e].q[1], g_eye[e].q[2], g_eye[e].q[3]};
            s.pose.position = {g_eye[e].p[0], g_eye[e].p[1], g_eye[e].p[2]};
            s.tanH = tH;
            s.tanV = tV;
            s.exact = ov.exactFov;
            s.tanL = g_eye[e].tanL; s.tanR = g_eye[e].tanR; s.tanU = g_eye[e].tanU; s.tanD = g_eye[e].tanD;
            s.everRendered = true;
        }
    };
    copyEye(renderedEye, eyeResource, renderedTanH, renderedTanV);
    copyEye(ov.eye2, ov.eye2Res, ov.eye2TanH, ov.eye2TanV);

    bool uiOk = false, curOk = false;
    if (g_shouldRender && ov.uiRes && ensureSwapchain(g_ui, "ui", ov.uiW, ov.uiH, ov.uiFmt, false) &&
        copyToSwap(g_ui, (ID3D12Resource *)ov.uiRes))
        uiOk = true;
    if (g_shouldRender && uiOk && ov.cursor && ensureSwapchain(g_cur, "cursor", 64, 64, 28, true) && uploadCursor(g_cur))
        curOk = true;

    bool panelOk = false;
    if (g_shouldRender && ov.panelPix && ov.panelW && ov.panelH &&
        ensureSwapchain(g_panel, "panel", ov.panelW, ov.panelH, 28, true) &&
        uploadImage(g_panel, g_panelUpload, g_panelUploadSize, g_panelFenceVal, ov.panelPix, ov.panelW, ov.panelH))
        panelOk = true;
    bool hudOk = false;
    if (g_shouldRender && ov.hudPix && ov.hudW && ov.hudH && ensureSwapchain(g_hud, "perf hud", ov.hudW, ov.hudH, 28, true) &&
        uploadImage(g_hud, g_hudUpload, g_hudUploadSize, g_hudFenceVal, ov.hudPix, ov.hudW, ov.hudH))
        hudOk = true;
    bool musOk = false;
    if (g_shouldRender && ov.musPix && ov.musW && ov.musH && ensureSwapchain(g_mus, "music", ov.musW, ov.musH, 28, true) &&
        uploadImage(g_mus, g_musUpload, g_musUploadSize, g_musFenceVal, ov.musPix, ov.musW, ov.musH))
        musOk = true;
    bool camOk = false;
    if (g_shouldRender && ov.camPix && ov.camW && ov.camH && ensureSwapchain(g_cam, "rearcam", ov.camW, ov.camH, 28, true) &&
        uploadImage(g_cam, g_camUpload, g_camUploadSize, g_camFenceVal, ov.camPix, ov.camW, ov.camH))
        camOk = true;
    bool aimOk = false;
    if (g_shouldRender && ov.aimPix && ov.aimW && ov.aimH && ensureSwapchain(g_aim, "aim", ov.aimW, ov.aimH, 28, true) &&
        uploadImage(g_aim, g_aimUpload, g_aimUploadSize, g_aimFenceVal, ov.aimPix, ov.aimW, ov.aimH))
        aimOk = true;

    bool dbgOk[2] = {false, false};
    if (g_shouldRender && ov.dbgW && ov.dbgH)
        for (int i = 0; i < 2; i++)
            if (ov.dbgPix[i] && ensureSwapchain(g_dbgSw[i], i ? "fov debug 1" : "fov debug 0", ov.dbgW, ov.dbgH, 28, true) &&
                uploadImage(g_dbgSw[i], g_dbgUp[i], g_dbgUpSize[i], g_dbgFence[i], ov.dbgPix[i], ov.dbgW, ov.dbgH))
                dbgOk[i] = true;

    bool vigOk[2] = {false, false};
    if (g_shouldRender && ov.vigPix && ov.vigW && ov.vigH)
        for (int i = 0; i < 2; i++)
            if (ensureSwapchain(g_vigSw[i], i ? "vignette 1" : "vignette 0", ov.vigW, ov.vigH, 28, true) &&
                uploadImage(g_vigSw[i], g_vigUp[i], g_vigUpSize[i], g_vigFence[i], ov.vigPix, ov.vigW, ov.vigH))
                vigOk[i] = true;

    XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                              {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad uiLayer{XR_TYPE_COMPOSITION_LAYER_QUAD}, curLayer{XR_TYPE_COMPOSITION_LAYER_QUAD},
        panelLayer{XR_TYPE_COMPOSITION_LAYER_QUAD}, hudLayer{XR_TYPE_COMPOSITION_LAYER_QUAD},
        musLayer{XR_TYPE_COMPOSITION_LAYER_QUAD}, aimLayer{XR_TYPE_COMPOSITION_LAYER_QUAD}, camLayer{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const bool both = g_shouldRender && g_swap[0].everRendered && g_swap[1].everRendered &&
                      g_swap[0].sc != XR_NULL_HANDLE && g_swap[1].sc != XR_NULL_HANDLE;
    XrCompositionLayerQuad dbgLayer[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
    const XrCompositionLayerBaseHeader *layers[14];
    XrCompositionLayerQuad vigLayer[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
    uint32_t nl = 0;
    if (both) {
        for (int i = 0; i < 2; i++) {
            Swap &s = g_swap[i];
            pv[i].pose = s.pose;
            if (s.exact) {
                pv[i].fov.angleLeft = std::atan(s.tanL);
                pv[i].fov.angleRight = std::atan(s.tanR);
                pv[i].fov.angleUp = std::atan(s.tanU);
                pv[i].fov.angleDown = std::atan(s.tanD);
            } else {
                pv[i].fov.angleLeft = -std::atan(s.tanH);
                pv[i].fov.angleRight = std::atan(s.tanH);
                pv[i].fov.angleUp = std::atan(s.tanV);
                pv[i].fov.angleDown = -std::atan(s.tanV);
            }
            pv[i].subImage.swapchain = s.sc;
            pv[i].subImage.imageRect.offset = {0, 0};
            pv[i].subImage.imageRect.extent = {(int32_t)s.w, (int32_t)s.h};
            pv[i].subImage.imageArrayIndex = 0;
        }
        layer.space = g_space;
        layer.viewCount = 2;
        layer.views = pv;
        layers[nl++] = (const XrCompositionLayerBaseHeader *)&layer;
    }
    if (both)
        for (int i = 0; i < 2; i++) {
            if (!dbgOk[i]) continue;
            const Swap &s = g_swap[i];
            float tl, tr, tu, td;
            if (s.exact) { tl = s.tanL; tr = s.tanR; tu = s.tanU; td = s.tanD; }
            else { tl = -s.tanH; tr = s.tanH; tu = s.tanV; td = -s.tanV; }
            const float D = 1.0f;
            float R[9];
            quatToMat(g_eye[i].q, R);
            const float lx = D * 0.5f * (tr + tl), ly = D * 0.5f * (tu + td), lz = -D;
            Quad q;
            for (int k = 0; k < 4; k++) q.q[k] = g_eye[i].q[k];
            for (int k = 0; k < 3; k++) q.p[k] = g_eye[i].p[k] + R[3 * k] * lx + R[3 * k + 1] * ly + R[3 * k + 2] * lz;
            q.w = D * (tr - tl);
            q.h = D * (tu - td);
            fillQuad(dbgLayer[i], g_dbgSw[i], q, XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);
            dbgLayer[i].eyeVisibility = i ? XR_EYE_VISIBILITY_RIGHT : XR_EYE_VISIBILITY_LEFT;
            layers[nl++] = (const XrCompositionLayerBaseHeader *)&dbgLayer[i];
        }
    if (both)
        for (int i = 0; i < 2; i++) {
            if (!vigOk[i]) continue;
            const Swap &s = g_swap[i];
            float tl, tr, tu, td;
            if (s.exact) { tl = s.tanL; tr = s.tanR; tu = s.tanU; td = s.tanD; }
            else { tl = -s.tanH; tr = s.tanH; tu = s.tanV; td = -s.tanV; }
            const float D = 0.9f;  // just in front of the debug zones, same view-filling quad
            float R[9];
            quatToMat(g_eye[i].q, R);
            const float lx = D * 0.5f * (tr + tl), ly = D * 0.5f * (tu + td), lz = -D;
            Quad q;
            for (int k = 0; k < 4; k++) q.q[k] = g_eye[i].q[k];
            for (int k = 0; k < 3; k++) q.p[k] = g_eye[i].p[k] + R[3 * k] * lx + R[3 * k + 1] * ly + R[3 * k + 2] * lz;
            q.w = D * (tr - tl);
            q.h = D * (tu - td);
            fillQuad(vigLayer[i], g_vigSw[i], q, XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);
            vigLayer[i].eyeVisibility = i ? XR_EYE_VISIBILITY_RIGHT : XR_EYE_VISIBILITY_LEFT;
            layers[nl++] = (const XrCompositionLayerBaseHeader *)&vigLayer[i];
        }
    if (camOk) {  // below the HUD, menus and the music card
        fillQuad(camLayer, g_cam, ov.cam, XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);  // rounded corners
        layers[nl++] = (const XrCompositionLayerBaseHeader *)&camLayer;
    }
    if (uiOk) {  // premultiplied alpha (ImGui blends SRC_ALPHA / ONE_MINUS_SRC_ALPHA into a cleared target)
        fillQuad(uiLayer, g_ui, ov.ui, XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT);
        layers[nl++] = (const XrCompositionLayerBaseHeader *)&uiLayer;
    }
    if (panelOk) {
        fillQuad(panelLayer, g_panel, ov.panel, 0);
        layers[nl++] = (const XrCompositionLayerBaseHeader *)&panelLayer;
    }
    if (hudOk) {
        fillQuad(hudLayer, g_hud, ov.hud, XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);
        layers[nl++] = (const XrCompositionLayerBaseHeader *)&hudLayer;
    }
    if (musOk) {
        fillQuad(musLayer, g_mus, ov.mus, XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);
        layers[nl++] = (const XrCompositionLayerBaseHeader *)&musLayer;
    }
    if (aimOk) {
        fillQuad(aimLayer, g_aim, ov.aim, XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);
        layers[nl++] = (const XrCompositionLayerBaseHeader *)&aimLayer;
    }
    if (curOk) {
        fillQuad(curLayer, g_cur, ov.cur,
                 XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);
        layers[nl++] = (const XrCompositionLayerBaseHeader *)&curLayer;
    }
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = g_displayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = nl;
    ei.layers = nl ? layers : nullptr;
    const double tE = qms();
    XrResult r = xrEndFrame(g_sess, &ei);
    g_efT[3] = qms() - tE;
    if (XR_FAILED(r)) logf("OpenXR: xrEndFrame failed (%d)", (int)r);
    g_frameBegun = false;
    g_framesSubmitted++;
    if (g_framesSubmitted == 1 || g_framesSubmitted % 1800 == 0)
        logf("OpenXR frames submitted: %u (ui layer %s, cursor %s)", g_framesSubmitted, uiOk ? "on" : "off", curOk ? "on" : "off");
}


// ---------------------------------------------------------------------------------------------------------------------------
// Loading screen watchdog
// ---------------------------------------------------------------------------------------------------------------------------
void setLoadingScreen(LoadingRenderFn fn, bool enabled) { g_loadFn = fn; g_loadEnabled = enabled; }
void setLoadingEnabled(bool enabled) { g_loadEnabled = enabled; }

static void loadingFrame(double t) {
    if (!g_inited || g_dead) return;
    if (g_ovr) { ovrLoadingFrame(t); return; }
    pollEvents();
    if (!g_running) return;
    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(g_sess, &wi, &fs))) throw 1;
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    if (XR_FAILED(xrBeginFrame(g_sess, &bi))) throw 2;  // a frame the game left open is discarded by this call (success code)
    g_frameBegun = true;
    XrCompositionLayerQuad ql{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader *layers[1];
    uint32_t nl = 0;
    if (fs.shouldRender && loadingLayer(ql, t)) layers[nl++] = (const XrCompositionLayerBaseHeader *)&ql;
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = nl;
    ei.layers = nl ? layers : nullptr;
    const XrResult r = xrEndFrame(g_sess, &ei);
    g_frameBegun = false;
    if (XR_FAILED(r)) throw 3;
}

static DWORD WINAPI wdThread(LPVOID) {
    bool shown = false;
    ULONGLONG t0 = 0;
    int fails = 0;
    while (!g_wdStop && !g_dead) {
        Sleep(8);
        if (!g_loadEnabled || !g_loadFn) { shown = false; continue; }
        if (GetTickCount64() - g_lastActive < 250) {
            if (shown) { logf("loading screen: game rendering again after %.1f s", (GetTickCount64() - t0) / 1000.0); shown = false; }
            continue;
        }
        std::unique_lock<std::mutex> lk(g_mx, std::try_to_lock);
        if (!lk.owns_lock()) continue;
        if (GetTickCount64() - g_lastActive < 250) continue;  // the game came back while we waited for the lock
        if (!shown) { shown = true; t0 = GetTickCount64(); logf("loading screen: no game frame for 250 ms, keeping the headset alive"); }
        try {
            const unsigned long long h0 = g_loadHoldT0;
            loadingFrame((GetTickCount64() - (h0 ? h0 : t0)) / 1000.0);
            fails = 0;
        } catch (int code) {
            logf("loading screen: OpenXR call %d failed (%d in a row)", code, ++fails);
            if (fails >= 5) { g_loadEnabled = false; logf("loading screen: disabled after repeated failures"); }
            Sleep(20);
        }
    }
    return 0;
}

static void wdStart() {
    if (g_wdThread) return;
    g_wdThread = CreateThread(nullptr, 0, wdThread, nullptr, 0, nullptr);
}

// ---- GPU frame timing (timestamps on SDL's queue) ----
static const int GT_N = 8;
struct GtSlot {
    ID3D12CommandAllocator *al[2] = {nullptr, nullptr};
    ID3D12GraphicsCommandList *cl[2] = {nullptr, nullptr};
    unsigned long long frame = 0;
    LARGE_INTEGER mark[2] = {};
    bool pending = false;
    UINT64 fv = 0;
};
static GtSlot g_gt[GT_N];
static ID3D12QueryHeap *g_gtHeap = nullptr;
static ID3D12Resource *g_gtRb = nullptr;
static ID3D12Fence *g_gtFence = nullptr;
static UINT64 g_gtFv = 0, g_gtFreq = 0, g_gtCalGpu = 0, g_gtCalCpu = 0;
static ULONGLONG g_gtCalT = 0;
static bool g_gtOk = false, g_gtTried = false;
static int g_gtCur = -1;

static bool gtInit() {
    if (g_gtTried) return g_gtOk;
    g_gtTried = true;
    if (!g_dev || !g_queue) return false;
    if (FAILED(g_queue->GetTimestampFrequency(&g_gtFreq)) || g_gtFreq == 0) { logf("gpu timing: no timestamp frequency"); return false; }
    D3D12_QUERY_HEAP_DESC qd = {};
    qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = 2 * GT_N;
    if (FAILED(g_dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&g_gtHeap)))) { logf("gpu timing: CreateQueryHeap failed"); return false; }
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 16 * GT_N;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_gtRb)))) {
        logf("gpu timing: readback buffer failed");
        return false;
    }
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_gtFence)))) return false;
    for (int i = 0; i < GT_N; i++)
        for (int k = 0; k < 2; k++) {
            if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_gt[i].al[k])))) return false;
            if (FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_gt[i].al[k], nullptr, IID_PPV_ARGS(&g_gt[i].cl[k])))) return false;
            g_gt[i].cl[k]->Close();
        }
    g_gtOk = true;
    logf("gpu timing: on (timestamp frequency %llu Hz)", (unsigned long long)g_gtFreq);
    return true;
}

void gpuMark(int slot, unsigned long long frame) {
    if (!gtInit()) return;
    const int idx = (int)(frame % GT_N);
    GtSlot &s = g_gt[idx];
    if (slot == 0) {
        g_gtCur = -1;
        if (s.pending && g_gtFence->GetCompletedValue() < s.fv) return;  // the GPU is still 8 frames behind: skip timing this frame
        s.pending = false;
        if (FAILED(s.al[0]->Reset()) || FAILED(s.cl[0]->Reset(s.al[0], nullptr))) return;
        s.cl[0]->EndQuery(g_gtHeap, D3D12_QUERY_TYPE_TIMESTAMP, idx * 2);
        s.cl[0]->Close();
        ID3D12CommandList *l[] = {s.cl[0]};
        g_queue->ExecuteCommandLists(1, l);
        QueryPerformanceCounter(&s.mark[0]);
        s.frame = frame;
        g_gtCur = idx;
    } else {
        if (g_gtCur != idx || s.frame != frame) { g_gtCur = -1; return; }
        g_gtCur = -1;
        if (FAILED(s.al[1]->Reset()) || FAILED(s.cl[1]->Reset(s.al[1], nullptr))) return;
        s.cl[1]->EndQuery(g_gtHeap, D3D12_QUERY_TYPE_TIMESTAMP, idx * 2 + 1);
        s.cl[1]->ResolveQueryData(g_gtHeap, D3D12_QUERY_TYPE_TIMESTAMP, idx * 2, 2, g_gtRb, (UINT64)idx * 16);
        s.cl[1]->Close();
        ID3D12CommandList *l[] = {s.cl[1]};
        g_queue->ExecuteCommandLists(1, l);
        g_queue->Signal(g_gtFence, ++g_gtFv);
        QueryPerformanceCounter(&s.mark[1]);
        s.fv = g_gtFv;
        s.pending = true;
    }
}

bool gpuPoll(GpuTime &out) {
    if (!g_gtOk) return false;
    const UINT64 done = g_gtFence->GetCompletedValue();
    int best = -1;
    for (int i = 0; i < GT_N; i++)
        if (g_gt[i].pending && g_gt[i].fv <= done && (best < 0 || g_gt[i].frame < g_gt[best].frame)) best = i;
    if (best < 0) return false;
    GtSlot &s = g_gt[best];
    s.pending = false;
    const ULONGLONG now = GetTickCount64();
    if (now - g_gtCalT > 1000 || g_gtCalT == 0) {
        if (SUCCEEDED(g_queue->GetClockCalibration(&g_gtCalGpu, &g_gtCalCpu))) g_gtCalT = now;
    }
    if (!g_gtCalT) return false;
    UINT64 ts[2] = {0, 0};
    D3D12_RANGE r = {(SIZE_T)best * 16, (SIZE_T)best * 16 + 16};
    void *p = nullptr;
    if (FAILED(g_gtRb->Map(0, &r, &p)) || !p) return false;
    memcpy(ts, (const uint8_t *)p + best * 16, 16);
    D3D12_RANGE w = {0, 0};
    g_gtRb->Unmap(0, &w);
    LARGE_INTEGER qf;
    QueryPerformanceFrequency(&qf);
    auto toQpc = [&](UINT64 t) { return (double)g_gtCalCpu + ((double)(INT64)(t - g_gtCalGpu)) * (double)qf.QuadPart / (double)g_gtFreq; };
    out.frame = s.frame;
    out.startQpc = toQpc(ts[0]);
    out.endQpc = toQpc(ts[1]);
    out.markQpc[0] = (double)s.mark[0].QuadPart;
    out.markQpc[1] = (double)s.mark[1].QuadPart;
    return true;
}
}  // namespace vrxr
