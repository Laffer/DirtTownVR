// vrxr.cpp - backend choice, logging, the state shared by the OpenXR and OpenVR paths, and the small public getters.
// Part of the vrxr module (see vrxr.h); state shared between its files is declared in xr_internal.h.
#include "xr_internal.h"

namespace vrxr {

bool g_ovr = false;  // OpenVR backend selected (vrprobe.ini backend_openvr=1)

void setBackend(int b) {
    g_ovr = (b == 1);
}

int backend() {
    return g_ovr ? 1 : 0;
}

static void (*g_log)(const char *) = nullptr;

void setLogger(void (*fn)(const char *)) {
    g_log = fn;
}

void logf(const char *fmt, ...) {
    char buf[512];
    va_list ap = nullptr;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (g_log) {
        g_log(buf);
    }
}

XrInstance g_inst = XR_NULL_HANDLE;
XrSystemId g_sys = XR_NULL_SYSTEM_ID;
XrSession g_sess = XR_NULL_HANDLE;
XrSpace g_space = XR_NULL_HANDLE;
bool g_inited = false, g_running = false, g_dead = false, g_frameBegun = false, g_shouldRender = false;
bool g_viewsValid = false;
XrTime g_displayTime = 0;
Eye g_eye[2];
Swap g_swap[2];
Swap g_ui, g_cur, g_panel, g_load, g_hud, g_mus;
XrSpace g_viewSpace = XR_NULL_HANDLE;
std::mutex g_mx;  // serialises the game thread's frame calls with the loading-screen watchdog
std::atomic<unsigned long long> g_lastActive{0};

double g_waitMs = 0.0;

double waitMs() {
    return g_waitMs;
}

double g_periodMs = 0.0;

double displayPeriodMs() {
    return g_periodMs;
}

long long displayTimeNs() {
    return static_cast<long long>(g_displayTime);
}

ID3D12Device *g_dev = nullptr;
ID3D12CommandQueue *g_queue = nullptr;
ID3D12Fence *g_fence = nullptr;
UINT64 g_fenceValue = 0;
HANDLE g_fenceEvent = nullptr;
ID3D12CommandAllocator *g_alloc[3] = {};
UINT64 g_allocFence[3] = {};
ID3D12GraphicsCommandList *g_list = nullptr;
int g_allocIdx = 0;
unsigned g_framesSubmitted = 0;
double g_efT[5] = {
    0, 0, 0, 0,
    0};  // this frame's end: swapchain acquire+wait, command allocator wait, release, xrEndFrame, total (ms)

double qms() {
    LARGE_INTEGER q;
    LARGE_INTEGER f;
    QueryPerformanceCounter(&q);
    QueryPerformanceFrequency(&f);
    return static_cast<double>(q.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}

void endFrameTimes(double out[5]) {
    for (int i = 0; i < 5; i++) {
        out[i] = g_efT[i];
    }
}

bool running() {
    return g_inited && g_running && !g_dead;
}

const Eye &eye(int i) {
    return g_eye[i & 1];
}

}  // namespace vrxr
