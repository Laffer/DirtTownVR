// vrprobe.cpp - Dirt Town VR, stage 1: SDL3 dynapi probe shim.
//
// dirttown.exe statically links SDL3 with SDL's "dynapi" enabled. Setting
//   SDL3_DYNAMIC_API=<path>\vrprobe.dll
// makes the game call our SDL_DYNAPI_entry() to fill its SDL function table.
// We let a stock SDL3_real.dll fill the table, then wrap the GPU calls we care
// about. Nothing is injected and the game binary is not modified.
//
// This stage does NOT render VR. It records what the engine does each frame
// (render passes, targets, pipelines, uniform pushes, camera-looking matrices)
// so stage 2 (stereo re-render + OpenXR) can be written against real data.
//
// Output (next to the DLL): vrprobe.log, and vrprobe_frame_N.txt when F9 is hit.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <objidl.h>
#include <gdiplus.h>
#include <pdh.h>
#include <pdhmsg.h>
#pragma comment(lib, "pdh.lib")
#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_vulkan.h>
#include <SDL3/SDL_gpu.h>
// Platform-specific types that SDL_dynapi_procs.h refers to (from the SDL source tree).
#include <intrin.h>
#include <smmintrin.h>
#include "mirror_math.h"
#include "cab_motion.h"
#include "ride_view.h"
#include "vehicles.h"
#include "aim_math.h"
#include "outline_math.h"
#include "rear_cam.h"
#include "transfer_sizes.h"
#include "rear_cam_defaults.h"
#include "aim_depth_dxil.h"
#include "air.h"
#include "box_stack.h"
#include "tree.h"
#include "core/SDL_core_unsupported.h"
#include "video/SDL_video_unsupported.h"
#include "dynapi/SDL_dynapi_unsupported.h"

#include "vrxr.h"
#include "i18n.h"
#include "music.h"
#include "gamecam/gamecam.h"
#include "gamedata/gamedata.h"
#include "gamedata/mirror_list.h"
#include "gamedata/machine_name.h"
#include <shlobj.h>

#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <memory>
#include <mutex>
#include <atomic>
#include <vector>
#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// ---------------------------------------------------------------------------
// Jump table layout, generated from SDL's own X-macro list (same as SDL_dynapi.c)
// ---------------------------------------------------------------------------
extern "C" {
#define SDL_DYNAPI_PROC(rc, fn, params, args, ret) typedef rc (SDLCALL *PFN_##fn) params;
#include "SDL_dynapi_procs.h"
#undef SDL_DYNAPI_PROC

typedef struct {
#define SDL_DYNAPI_PROC(rc, fn, params, args, ret) PFN_##fn fn;
#include "SDL_dynapi_procs.h"
#undef SDL_DYNAPI_PROC
} JumpTable;
}

#define VR_VERSION "v1.1.8"
#define VR_VERSION_W L"" VR_VERSION  // follows VR_VERSION (was a separate string that stopped at v0.9.49)
// Marker the launcher reads from vrprobe.dll to show which version is installed.
extern "C" {
__declspec(dllexport) extern const char vrprobe_version_tag[];
const char vrprobe_version_tag[] = "VRPROBE_VERSION=" VR_VERSION;
}

static JumpTable g_real;  // real SDL implementations (from SDL3_real.dll)

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
static SRWLOCK g_lock = SRWLOCK_INIT;
struct Lock {
    Lock() { AcquireSRWLockExclusive(&g_lock); }
    ~Lock() { ReleaseSRWLockExclusive(&g_lock); }
};

static char g_dir[MAX_PATH];
static FILE *g_log = nullptr;
static FILE *g_trace = nullptr;
static size_t g_traceBytes = 0;

static void logf(const char *fmt, ...) {
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

static void tracef(const char *fmt, ...) {
    if (!g_trace || g_traceBytes > (40u << 20)) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(g_trace, fmt, ap);
    va_end(ap);
    fputc('\n', g_trace);
    if (n > 0) g_traceBytes += (size_t)n + 1;
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
struct TexInfo {
    Uint32 w, h, layers, levels, usage, samples;
    int fmt, type;
};

struct PassRec {
    void *cmd = nullptr;
    int index = 0;
    bool swapTarget = false;
    bool hasDepth = false;
    Uint32 ncolor = 0;
    Uint32 w = 0, h = 0;
    int fmt = 0, depthFmt = 0, loadOp = 0;
    void *depthTex = nullptr;  // v1.0.28: the depth target (aim marker)
    unsigned draws = 0, pipelineBinds = 0, matrices = 0;
    float vp[4] = {0, 0, 0, 0};
    bool vpSet = false;
};

struct CmdState {
    int curPass = -1;  // index into g_passes
    void *pipeline = nullptr;
    bool acquiredSwap = false;
    SDL_GPUTexture *swapTex = nullptr;    // the swapchain texture this command buffer acquired
    int recIdx = -1;                      // index into g_replay while a recorded pass is open on this command buffer
    std::vector<unsigned char> last[2][4];  // last pushed uniform data per stage (0 vertex, 1 fragment) and slot
    std::vector<unsigned char> sent[2][4];  // v1.1.6-test1: what really went to SDL (after our patches), while the reverse camera is on
    bool skyOn = false;                     // the sky is being drawn, without the game's flat clouds (ours replace them)
    bool waterOn = false;                   // a water pipeline is bound and its fragment camera block starts at the eye
};

static std::unordered_map<void *, TexInfo> g_tex;
static std::unordered_map<void *, CmdState> g_cmd;
static std::unordered_map<void *, int> g_passByPtr;  // SDL_GPURenderPass* -> g_passes index
static std::vector<PassRec> g_passes;                // this frame
static std::unordered_map<std::string, unsigned> g_uniformSigs;  // this frame
static std::unordered_set<uint64_t> g_seenMats;

static void *g_swapTex = nullptr;
static Uint32 g_swapW = 0, g_swapH = 0;
static Uint64 g_frame = 0;
static bool g_traceNext = false, g_tracing = false;
static int g_traceCount = 0;
static unsigned g_texLogged = 0, g_candLogged = 0;
static bool g_f9Down = false;

static bool traceOn() { return g_tracing && g_trace; }

// ---------------------------------------------------------------------------
// Matrix heuristics. m[] is the raw memory order of 16 floats.
// ---------------------------------------------------------------------------
static bool nearf(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

static uint64_t hash64(const void *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    const unsigned char *b = (const unsigned char *)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

// Returns a description, or nullptr if m does not look like a camera matrix.
static const char *classify(const float *m, char *extra, size_t extraSize) {
    for (int i = 0; i < 16; i++)
        if (!std::isfinite(m[i]) || std::fabs(m[i]) > 1e7f) return nullptr;

    extra[0] = 0;

    // Perspective: one of the w-row/col entries is +-1 (or +-near-ish), m[15]==0.
    const bool persA = nearf(std::fabs(m[14]), 1.0f) && nearf(m[15], 0) && nearf(m[12], 0) && nearf(m[13], 0);
    const bool persB = nearf(std::fabs(m[11]), 1.0f) && nearf(m[15], 0) && nearf(m[3], 0) && nearf(m[7], 0);
    if ((persA || persB) && std::fabs(m[5]) > 1e-4f && std::fabs(m[0]) > 1e-4f) {
        const float fovY = 2.0f * std::atan(1.0f / std::fabs(m[5])) * 57.2957795f;
        const float aspect = std::fabs(m[5] / m[0]);
        snprintf(extra, extraSize, "fovY=%.1fdeg aspect=%.3f wsign=%+.0f", fovY, aspect,
                 persA ? m[14] : m[11]);
        return persA ? "PERSPECTIVE(w-term at m[14], mem=row-major/col-vector)"
                     : "PERSPECTIVE(w-term at m[11], mem=col-major/row-vector)";
    }

    // Rigid transform (view or model): orthonormal 3x3 rows.
    const float *r0 = m, *r1 = m + 4, *r2 = m + 8;
    auto len = [](const float *v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
    auto dot = [](const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    if (nearf(len(r0), 1, 0.02f) && nearf(len(r1), 1, 0.02f) && nearf(len(r2), 1, 0.02f) &&
        std::fabs(dot(r0, r1)) < 0.02f && std::fabs(dot(r0, r2)) < 0.02f && std::fabs(dot(r1, r2)) < 0.02f) {
        const bool transRow = nearf(m[3], 0) && nearf(m[7], 0) && nearf(m[11], 0) && nearf(m[15], 1);
        const bool transCol = nearf(m[12], 0) && nearf(m[13], 0) && nearf(m[14], 0) && nearf(m[15], 1);
        if (transRow) {
            snprintf(extra, extraSize, "t=(%.3f %.3f %.3f)", m[12], m[13], m[14]);
            return "RIGID(translation at m[12..14])";
        }
        if (transCol) {
            snprintf(extra, extraSize, "t=(%.3f %.3f %.3f)", m[3], m[7], m[11]);
            return "RIGID(translation at m[3,7,11])";
        }
    }
    return nullptr;
}

static void dumpMat(FILE *f, const float *m) {
    for (int r = 0; r < 4; r++)
        fprintf(f, "      %10.4f %10.4f %10.4f %10.4f\n", m[r * 4], m[r * 4 + 1], m[r * 4 + 2], m[r * 4 + 3]);
}

static std::unordered_map<uint64_t, int> g_dumpCount;  // reset per trace

static void dumpRaw(const void *data, Uint32 len) {
    if (!g_trace) return;
    const float *f = (const float *)data;
    const Uint32 *u = (const Uint32 *)data;
    const Uint32 words = len / 4;
    for (Uint32 i = 0; i + 4 <= words; i += 4) {
        fprintf(g_trace, "    [%4u] %12.5g %12.5g %12.5g %12.5g | %08x %08x %08x %08x\n", i * 4, f[i], f[i + 1], f[i + 2],
                f[i + 3], u[i], u[i + 1], u[i + 2], u[i + 3]);
        g_traceBytes += 120;
    }
    if (words % 4) {  // tail
        for (Uint32 i = words & ~3u; i < words; i++) fprintf(g_trace, "    [%4u] %12.5g | %08x\n", i * 4, f[i], u[i]);
    }
}

static void scanUniform(const char *stage, void *cmd, Uint32 slot, const void *data, Uint32 len) {
    char sig[64];
    snprintf(sig, sizeof sig, "%s slot=%u len=%u", stage, slot, len);
    g_uniformSigs[sig]++;

    auto it = g_cmd.find(cmd);
    PassRec *pr = (it != g_cmd.end() && it->second.curPass >= 0) ? &g_passes[it->second.curPass] : nullptr;

    if (traceOn()) {
        tracef("  PUSH %s", sig);
        const uint64_t k = hash64(sig, strlen(sig)) ^ (uint64_t)(pr ? pr->index + 1 : 0) * 0x9E3779B97F4A7C15ull;
        if (g_dumpCount[k]++ < 2) dumpRaw(data, len);  // first 2 pushes of each kind per pass, raw
    }

    if (len < 256) return;  // per-draw / small blocks: no matrix guessing, raw dump above is enough
    const unsigned char *bytes = (const unsigned char *)data;
    for (Uint32 off = 0; off + 64 <= len; off += 16) {
        float m[16];
        memcpy(m, bytes + off, 64);
        char extra[96];
        const char *cls = classify(m, extra, sizeof extra);
        if (!cls) continue;
        if (pr) pr->matrices++;

        if (traceOn()) {
            tracef("    @+%u: %s %s", off, cls, extra);
            if (g_trace) { dumpMat(g_trace, m); g_traceBytes += 200; }
        }

        uint64_t key = hash64(m, 64) ^ ((uint64_t)slot << 56) ^ ((uint64_t)off << 40);
        if (g_seenMats.size() < 200000 && g_seenMats.insert(key).second && g_candLogged < 300) {
            g_candLogged++;
            logf("[frame %llu] CANDIDATE %s slot=%u offset=%u pass=%d : %s %s", (unsigned long long)g_frame, stage,
                 slot, off, pr ? pr->index : -1, cls, extra);
            if (g_log) { dumpMat(g_log, m); fflush(g_log); }
        }
    }
}


// ---------------------------------------------------------------------------
// Stage 2a: alternate-frame stereo preview (side by side in the game window)
//
// Findings from the traces (see README):
//  * The engine pushes a 1744-byte "scene constants" block at the start of each
//    pass (vertex slot 0 and fragment slot 0).
//  * floats [0..15]  = camera-relative view-projection M (column-major, reversed-Z
//                      infinite projection); column 3 is the translation column.
//  * floats [48..63] = camera rotation (view), columns, last column (0,0,0,1).
//  * floats [64..66] = camera world position.
//  * Geometry is camera-relative, so shifting the eye = changing M's column 3
//    (and the camera position), no model matrices involved.
// Each game frame is rendered for one eye (even = left, odd = right). The final
// image is redirected into a per-eye texture, and both eyes are blitted side by
// side into the swapchain at present. This is only to validate the matrix patch
// and pass selection before OpenXR output is added.
// ---------------------------------------------------------------------------
static SDL_GPUDevice *g_device = nullptr;
static SDL_Window *g_window = nullptr;
static bool g_stereo = true;
// v0.9.97 flat mode: the game plays on the monitor as without the mod (own camera and FOV, render scale 100 %, vsync, no headset
// rendering) while the headset shows a "flat mode" panel. F10, the VR menu key or the gamepad menu gesture returns to VR.
static bool g_flat = false, g_flatReq = false;  // current state; wanted state (applied between frames)
// v0.10.3: flat edition ("Dirt Town SimHub FFB" launcher, env DTVR_FLAT=1): no headset at all. The game draws as it is; the mod
// only reads the vehicle from the game's camera and part data for SimHub and force feedback, and reloads those settings live.
static bool g_flatOnly = false;
static bool g_xrOk = false;
static bool observeOnly();  // flat edition, or the VR edition's flat mode: read the game, change nothing
static int g_gamePresent = 0;                    // present mode the game last asked for (0 = SDL_GPU_PRESENTMODE_VSYNC until it calls)
static bool g_swapEyes = false;
static float g_ipd = 0.064f;  // world units (assumed metres)
static int g_eye = 0;         // eye rendered by the current game frame
static SDL_GPUTexture *g_eyeTex[2] = {nullptr, nullptr};
static Uint32 g_eyeW = 0, g_eyeH = 0;
static SDL_GPUTextureFormat g_eyeFmt = SDL_GPU_TEXTUREFORMAT_INVALID;
static unsigned g_patchedThisFrame = 0, g_patchedDrawsThisFrame = 0;
static float g_M[16];  // original camera-relative view-projection of this frame (before the eye shift)
static float g_D[4];   // clip-space translation delta of the eye shift, M * e
static bool g_haveM = false;
static unsigned g_ok240[2] = {0, 0}, g_fail240[2] = {0, 0};  // [0]=vertex, [1]=fragment, this frame
static int g_failDumps = 0;
static unsigned long long g_patchedTotal = 0;
static bool g_keyF10 = false, g_keyF11 = false, g_keyUp = false, g_keyDown = false;


// ---- OpenXR bridge state (stage 2b) ----
typedef void *(SDLCALL *PFN_VR_Ptr)(void *);
static HMODULE g_realMod = nullptr;
static PFN_VR_Ptr g_vrGetDevice = nullptr, g_vrGetQueue = nullptr, g_vrGetTexRes = nullptr;
static bool g_isD3D12 = false;
static bool g_xrTried = false, g_xrFrameValid = false;
static bool observeOnly() { return g_flatOnly || (g_xrOk && g_flat); }
static float g_xrScale = 1.0f;  // world units per metre of head movement
static bool g_recenter = true, g_haveRef = false, g_keyF7 = false;
static float g_qref[4] = {0, 0, 0, 1}, g_pref[3] = {0, 0, 0};
struct XrEyeData {
    float Q[9];   // rotation eye -> recentered head frame (row-major)
    float ev[3];  // eye position in the recentered head frame (scaled)
    float tanH, tanV;  // symmetric frustum used for rendering
    float tL, tR, tU, tD;  // the headset's own (asymmetric) view frustum tangents, used when "match headset projection" is on
};
static XrEyeData g_xe[2];
static float g_Mnew[16];
static float g_obsF5 = 0.0f, g_obsF0 = 0.0f;  // the game's own projection scale (1/tan(fovY/2)) as last seen
static Uint64 g_obsStamp = ~0ull;
static SDL_GPUTexture *g_uiTex = nullptr;  // the game's UI pass is drawn here (transparent background) in headset mode
static unsigned g_uiPassesThisFrame = 0;
static float g_uiDist = 1.5f, g_uiWidth = 1.8f;  // UI panel: distance and width in metres (F5/F6 = smaller/larger)
static bool g_keyF5 = false, g_keyF6 = false;
static HWND g_hwnd = nullptr;
static bool g_diag = true;  // vrprobe.ini diagnostics=0 (launcher option): no CSV traces, no periodic frame reports
static volatile bool g_collect = true;  // lean mode: per-draw / uniform bookkeeping only on diagnostic frames
static const double kPi = 3.14159265358979323846;

// ---------------------------------------------------------------------------
// Settings (vrprobe.ini next to vrprobe.dll; edited by hand or through the in-VR panel)
// ---------------------------------------------------------------------------
static int g_keyRecenter = VK_F7, g_keyPanel = VK_F4;
static int g_cabSway = 0;        // v1.1.3: body movement in the cab (braking, turns, bumps), percent, ini cab_sway_pct
static int g_cabHorizon = 0;     // v1.1.3: how much of the cab's tilt the view does not follow, percent, ini cab_horizon_pct
static bool g_cabLevel = true;   // v0.9.86: cockpit view base keeps only the heading of the game camera in the cab (no tilt)
static float g_pitchOff = 0.0f;    // extra pitch in degrees (+ = look up)
static unsigned g_cabRefGen = 0;  // v0.9.93: counts new cab reference parts (each has its own axes, so its own up axis)
static bool g_gameClock = true;    // v0.9.88: steady game clock (game time moves in headset frame steps), ini game_clock_steady
static bool g_vehRecenter = false; // v0.9.88: when getting into a vehicle, face the cab's forward from the seat (v0.9.89), ini recenter_on_vehicle
static bool g_seatSnapReq = false; // v0.9.89: snap the cockpit view to the cab's forward at the next camera block
static bool g_qoffHold = false;    // v0.9.89: the snapped view base is kept (no passive learning) until the real mouse turns the camera
static bool g_perfHud = false;    // performance overlay (fps, cpu / gpu load, frame time graph), ini perf_overlay
static float g_rollOff = 0.0f;     // horizon roll in degrees (+ = the view turns clockwise), -15..15
static float g_heightOff = 0.0f;   // cockpit eye height, all vehicles (metres); until v1.0.22 it applied to every view
static float g_cabFwd = 0.0f;      // v1.0.20: cockpit view: eye further forward (+) or back (-) in the cab, metres, ini cockpit_forward_m
static int g_cursorMode = 0;       // 0 = auto-hide, 1 = always, 2 = never
static float g_cursorHide = 2.5f;  // auto mode: seconds of mouse inactivity before the cursor hides
static int g_mirror = 1;           // desktop window in headset mode: 0 = nothing, 1 = current eye, 2 = side by side
static bool g_forceImmediate = true;
static bool g_dualSetting = true;  // render both eyes every game frame (record the scene passes and replay them for the right eye)
static bool g_panelOpen = false;
// First person while on foot: eye moves from the chase camera to the character's head, the character mesh is hidden
// v0.8.14/15 settings
static float g_holdS = 2.0f;                              // hold time for the gamepad gestures (menu / recenter)
// ---- fixed foveated rendering (variable rate shading) ----
static bool g_seatStill = true;    // v1.0.18: driver seats do not bounce the cockpit view (src/gamedata), ini seat_still, read at the start
static bool g_camHook = true;      // v1.0.14: the game's renderer gets the headset's camera (src/gamecam), ini camera_hook
static bool g_matchFov = false;   // render each eye with the headset's own asymmetric frustum and submit exactly that FOV
static bool g_dumpReq = false, g_dumpKeyState = false;   // Shift + the key left of 1: save the eye images and the eye / frustum numbers
static int g_fovMode = 0;                                  // 0 off, 1 fixed, 2 tracked (follows your eyes, fixed when there is no gaze data)
static int g_fovInner = 40, g_fovOuter = 75;               // sharp zone / blend zone radius, % of half the image
static int g_fovStrength = 1;                              // 0 mild, 1 balanced, 2 aggressive
static int g_fovX = 0, g_fovY = 0;                         // sharp zone centre offset, % of half the image
typedef int(SDLCALL *PFN_VrsSet)(SDL_GPUCommandBuffer *, void *);
static PFN_VrsSet g_vrsSet = nullptr;                      // SDLVR_D3D12_SetShadingRateImage in the patched SDL3_real.dll
static bool g_vrsBuilt = false;                            // per-eye shading-rate images exist (owned by vrxr)
static long long g_vrsKeyE[2] = {0, 0};
static bool g_diagJoy = false;                              // diagnostics: log joystick axes / what the game does with force feedback (ini diag_joy)
static unsigned g_diagGameAxisCalls = 0;                    // times the game itself asked for a raw joystick axis
static int g_fovDebug = 0;                                  // tint the foveated zones in the headset
static float g_vrsCx[2] = {0.5f, 0.5f}, g_vrsCy[2] = {0.5f, 0.5f};  // sharp-zone centre per eye (image 0..1) as last used
static int g_vrsMidRate = 4, g_vrsOutRate = 5;
static std::vector<uint8_t> g_dbgPix[2];
static long long g_dbgKey[2] = {0, 0};
static bool g_vrsTracking = false;                         // the images currently follow the gaze
static bool g_gazeHave = false, g_gazeFlipped = false;
static ULONGLONG g_gazeT = 0;
static float g_gazeImg[2][2];                              // smoothed gaze position in each eye image (0..1, y down)
static float g_gazeHeadYaw = 0.0f, g_gazeHeadPitch = 0.0f; // gaze relative to the head, degrees
static int g_vrsTier = -1, g_vrsTileW = 0, g_vrsTileH = 0, g_vrsAdd = 0;
static std::unordered_map<void *, SDL_GPUCommandBuffer *> g_vrsPass;  // render passes that have the shading-rate image set
static bool vrsActive() { return g_vrsBuilt && g_vrsSet; }
// x_clip = a * x + sx * w, y_clip = c * y + sy * w for this eye (symmetric unless "match headset projection" is on)
static void frustumParams(int eye, float &a, float &c, float &sx, float &sy) {
    const XrEyeData &xe = g_xe[eye];
    a = 1.0f / xe.tanH;
    c = 1.0f / xe.tanV;
    sx = sy = 0.0f;
    if (g_matchFov) {
        a = 2.0f / (xe.tR - xe.tL);
        c = 2.0f / (xe.tU - xe.tD);
        sx = -(xe.tR + xe.tL) / (xe.tR - xe.tL);
        sy = -(xe.tU + xe.tD) / (xe.tU - xe.tD);
    }
}
// v1.0.19: what the render scale is a percentage of. Headset: the size per eye the runtime asks for (SteamVR's resolution setting), so
// the pixels are about square in the headset. Monitor (the only way before): the game window's size, which on a wide monitor gave far
// too many pixels sideways and too few up and down, with the game's outlines and FXAA (both counted in pixels) stretched along.
// Each has its own saved percentage.
static bool g_hmdRes = true;                              // ini headset_resolution
static int g_rsPct[2] = {100, 100};                       // saved render scale (percent): [0] of the monitor, [1] of the headset
#define g_renderScale (g_rsPct[g_hmdRes && !g_flatOnly ? 1 : 0])
static Uint32 g_fixW = 0, g_fixH = 0;                     // headset resolution in effect: the window size reported to the game (0 = monitor size x g_scaleApplied)
static int g_scaleApplied = 100;                          // render scale in effect: the size reported to the game
static Uint32 g_realSwapW = 0, g_realSwapH = 0;           // the real swapchain size
static int g_scaleMiss = 0;
// v1.0.22: the game's HUD (ImGui) asks for the window size itself, apart from the 3D renderer. It gets the real window's size, so
// the HUD keeps the monitor's shape and size whatever the 3D view is rendered at. g_hudW/H: what it was told last.
static bool g_hudOwn = true;                              // ini hud_own_shape
static Uint32 g_hudW = 0, g_hudH = 0;
static SDL_GPURenderPass *g_hudFitPass = nullptr;         // the HUD drawn over the 3D picture (no headset frame): fitted to its size
static bool g_mirHead = true;                             // v1.0.22: vehicle mirrors are reflected from the head position, ini mirrors_follow_head
// Comfort: dynamic resolution and vignette
static int g_vigMode = 0;                                 // comfort vignette: 0 off, 1 dynamic (follows how fast the game camera turns), 2 always
static std::vector<uint8_t> g_vigPix;                      // vignette image (RGBA, black with an alpha ramp)
static int g_vigKey = -1;
static int g_vigPct = 50;                                 // vignette strength (percent, 10..300; 100 = the old maximum)
static int g_vigDeg = 8;                                  // dynamic vignette: camera turning rate (deg/s, 0..360) where it starts; full 52 deg/s above that
static int effScale() { if (g_flat || g_flatOnly) return 100; return g_renderScale; }
// The reported size the current settings ask for; false = monitor size x render scale.
// v1.1.6-test1: the reverse / parking camera (rear_cam.h): the game's mirror pass drawn again from behind the vehicle
static int g_rcMode = 0;  // 0 off, 1 when reversing, 2 always; ini rear_cam
// v1.1.6-test3: every vehicle has its own settings (RcCab below); g_rcDef is what a vehicle starts with (ini rear_cam_back ...).
struct RcSet {
    float back = 7.0f, side = 0.0f, up = 0.5f, pitch = 30.0f, yaw = 0.0f, fov = 130.0f;  // m, m, m, deg, deg, deg
    float bright = 100.0f, gamma = 1.0f, contrast = 100.0f, sat = 100.0f;                // %, 1 = as the game shows it, %, %
    float W = 0.30f, H = 0.30f;                                                          // the screen, m
    int flip = 1;                                                                        // picture turned left-right, like a mirror
    int on = 1;                                                                          // the camera is used in this vehicle
};
static RcSet g_rcDef;
static float g_rcPlaceD = 0.75f;  // how far ahead of your eyes the screen is placed (m); ini rear_cam_place_cm
static rearcam::Tone g_rcTone;    // the game's exposure and colour grade, from the scene's camera block
static int g_rcRes = 512;     // picture size (square), ini rear_cam_resolution (read at start)
static float g_rcPz[4] = {0, 0, 0, 0}, g_rcPw[4] = {0, 0, 0, 0};  // depth rows of the scene's projection
static bool g_rcHaveP = false;
static float g_rcStayS = 3.0f;  // ini rear_cam_stay_s: how long the picture stays after moving forward again
static float g_rcFadeS = 3.0f;  // ini rear_cam_fade_s: then it fades out over this time (0 = off)
static float g_rcShow = 1.0f;   // how strongly it shows now
static bool g_rcFrameOn = true;  // ini rear_cam_frame: frame with rounded corners around the picture
// v1.1.8-test3: volumetric clouds, test4: water reflections (air.h), ini air_... and water_...
static air::Settings g_air;
// The rows of the graphics tab that hold a number: each can be switched off and on again ([5]) and keeps its number meanwhile.
struct GfxSwitch { int id, sw; const char *key; };
static const GfxSwitch kGfx[] = {
    {206, air::Settings::kAmount, "air_cloud_amount"}, {207, air::Settings::kThick, "air_cloud_thickness"}, {226, air::Settings::kContrast, "air_cloud_contrast"},
    {227, air::Settings::kShadow, "air_cloud_shadows"}, {228, air::Settings::kLayers, "air_cloud_layers"}, {209, air::Settings::kMirror, "water_reflectivity"},
    {210, air::Settings::kRipples, "water_ripples"}, {229, air::Settings::kRain, "water_rain"}, {211, air::Settings::kMurk, "water_murkiness"}, {216, air::Settings::kShore, "look_wet_shores"},
    {217, air::Settings::kDetail, "look_ground_detail"}, {218, air::Settings::kShine, "look_shine"}, {220, air::Settings::kLeaf, "look_leaf_light"},
    {221, air::Settings::kPatches, "look_plant_patches"}, {223, air::Settings::kGrassTall, "grass_height"}, {225, air::Settings::kTreeSway, "tree_sway"},
};
static int gfxSwitch(int id) { for (const GfxSwitch &g : kGfx) if (g.id == id) return g.sw; return -1; }
static double qpcNow();
static double qpcToMs(double d);
static air::Rain g_rain;
static float g_flake[20] = {};  // the last 80-byte block for vertex slot 1
static std::unordered_set<void *> g_flakeVs, g_flakePipe;  // the game's rain and snow
static bool g_boxSpread = true;  // ini grade_stick_fix
static bool g_rcWaterOn = true;  // ini rear_cam_water: water in the picture
static int g_outlinePct = 100;  // v1.1.6: the game's black outlines, 100 = as wide against the objects as on a monitor (outline_math.h); ini outline_width_pct
static int g_fovPctH = 100, g_fovPctV = 100;  // v1.0.34: field of view in % of the headset's (View tab); ini fov_horizontal_pct / fov_vertical_pct
static bool wantFix(Uint32 &w, Uint32 &h) {
    w = h = 0;
    uint32_t rw = 0, rh = 0;
    if (!g_hmdRes || g_flat || g_flatOnly) return false;
    vrxr::recommendedSize(rw, rh);
    if (rw < 256 || rh < 256) return false;
    double k = effScale() / 100.0;
    const double top = (double)(rw > rh ? rw : rh) * k;
    if (top > 8192.0) k *= 8192.0 / top;
    w = (Uint32)(rw * k * g_fovPctH / 100.0 + 0.5) & ~1u;  // v1.0.34: a narrower field of view needs fewer pixels for the same sharpness
    h = (Uint32)(rh * k * g_fovPctV / 100.0 + 0.5) & ~1u;
    return true;
}
static bool sizePending() { Uint32 w, h; wantFix(w, h); return effScale() != g_scaleApplied || w != g_fixW || h != g_fixH; }
// Rig integration (SimHub)
static int g_simStrength = 100;                           // percent applied to the tilt and accelerations sent to SimHub
static int g_simTiltMax = 60;                             // degrees: pitch / roll are soft-limited to this
static volatile ULONGLONG g_simTestMs = 0;                // GetTickCount64() when the rig test sweep started, 0 = off
static unsigned long long g_padAxisCalls = 0, g_padBtnCalls = 0;
static int g_keyFp = VK_OEM_5;      // default: 0xDC (the key left of Enter/backslash on many layouts); rebindable in the panel
static bool g_fpOn = false, g_keyFpState = false;
static bool g_fpAct = false;   // first person actually active: g_fpOn and not inside a vehicle
static int g_vehCount = 0;
static bool g_inVeh = false;
static Uint64 g_vehEnterFrame = 0;
static int g_vehFar = 0, g_onFootCnt = 0, g_fpMiss = 0;   // vehicle-detection counters (frames)
static bool g_fpSeen = false;                          // the character has been seen since first person was switched on / resumed
static Uint64 g_vehLastFrame = ~0ull;
static float g_fpSmooth = 0.25f;  // ini fp_smooth_s: first person on foot: steps in the ground become a glide of about this time; 0 = off
static float g_fpUp = 1.8f, g_fpFwd = 0.0f, g_fpPitch = 0.0f, g_fpHideR = 0.5f;
static bool g_fpValid = false, g_fpSkip = false;
// v1.1.6-test10: first person on the dirt bike / snowmobile (src/ride_view.h)
static float g_fpTurn = 0.05f;           // ini fp_turn_smooth_s: turning in first person, evens out the mouse's uneven steps; 0 = off
static bool g_rideOn = true;            // ini ride_first_person
static float g_rideUp = 1.30f, g_rideFwd = 0.0f, g_rideSmooth = 0.0f;  // ini ride_eye_up_m, ride_eye_forward_m, ride_height_smooth_s
static float g_rideK = 0.0f, g_rideAhead[3] = {0, 0, 0};
static bool g_riding = false;           // the character rides something
static float g_rideAxes[12] = {}, g_rideCandAxes[12] = {}, g_ride240[12] = {};  // the character's model matrix (3 columns of 4): now, this frame's best, the last draw's
static float g_rideUpAx[3] = {0, 1, 0}; // the character's own up axis
static float g_rideTilt = 0.0f, g_rideSpeed = 0.0f;
static ride::UpAxis g_rideAxis;
static ride::Anchor g_rideRows, g_rideParts;      // the bike's parts: from the rows drawn, from the game's own list
static unsigned long long g_rideDrawnF = ~0ull;  // frame the rider was drawn in
struct RidePart { int id; float row[12]; };       // the game's parts near the rider this frame (world coordinates)
static std::vector<RidePart> g_ridePartsNow;
static unsigned long long g_ridePartsF = ~0ull, g_ridePredF = ~0ull;
static float g_ridePred[3] = {0, 0, 0}, g_rideOld[3] = {0, 0, 0};  // where the rider was expected: from the bike, from its speed
static int g_rideSrc = 0;                         // 0 none, 1 rows, 2 parts
static bool g_aimHideCross = true;  // v1.0.29: erase the game's own crosshair (HUD centre) while the aim marker is up; ini aim_hide_crosshair
static bool g_hideTabSim = false, g_hideTabFfb = false;  // v1.0.31: set in the launcher: SimHub / FFB + FFB fx tabs left out of the VR menu; ini menu_hide_simhub / menu_hide_ffb
// v1.1.0: one VR loading screen while the game loads a site (the menu backdrop or a save): from the run log's start line until the
// world has been drawn smoothly for 1.5 s after "site '...' loaded"; the game's own loading screen is not shown in the headset.
static std::atomic<bool> g_ldHold{false}, g_ldSiteDone{false};
static std::atomic<unsigned long long> g_ldT0{0}, g_ldDoneT{0};
static int g_aimMode = 1;  // v1.0.28: aim marker: 0 off, 1 while the spray can is in hand, 2 always in play; ini aim_marker_mode
struct AimSlot {
    SDL_GPUTransferBuffer *tb = nullptr;
    SDL_GPUFence *fence = nullptr;
    aim::Samples smp;
};
static AimSlot g_aimSlot[3];
static SDL_GPUComputePipeline *g_aimPipe = nullptr;
static SDL_GPUBuffer *g_aimBuf = nullptr;
static SDL_GPUSampler *g_aimSmp = nullptr;
static int g_aimInit = 0;  // 0 not tried, 1 ready, -1 failed
static float g_aimM[16], g_aimF[3], g_aimCam[3];
static void *g_aimDepth = nullptr;
static Uint32 g_aimTW = 0, g_aimTH = 0;
static unsigned long long g_aimCapFrame = ~0ull, g_aimHitFrame = 0;
static float g_aimHitD = -1.0f;
static bool g_sprayHeld = false;
static unsigned g_aimDispatched = 0, g_aimHits = 0, g_aimMisses = 0;
static std::vector<unsigned char> g_aimPix;

static void aimCapture(void *depth, Uint32 w, Uint32 h);
static bool aimWanted();
static bool g_hideDriver = false;                        // v1.0.23: do not draw your character in vehicles (view, mirrors, shadows), ini hide_driver
static float g_last240Any[3] = {0, 0, 0};                // translation of the last per-draw block in any pass
static void *g_lastPipe = nullptr;                       // pipeline bound last (any pass)
static std::unordered_set<void *> g_skinPipe;            // pipelines first-person hiding skipped a draw with (the character's)
static float g_fpPiv[3] = {0, 0, 0};  // chase-camera pivot (camera-relative world coordinates)
static unsigned g_fpHidden = 0;
static float g_fpDist = 0.0f;
// Character detection: the chase camera keeps the character at a fixed place in camera-relative space,
// so we look for the model origin lying close to the camera's forward axis and then track it.
static float g_fpFw[3] = {0, 0, -1};          // game camera forward (world), from the last eye-0 camera block
static bool g_fpHave = false;                  // g_fpChar is valid
static float g_fpWorld[3] = {0, 0, 0};         // character model origin in world coordinates (camera position + camera-relative translation)
static float g_fpCam[3] = {0, 0, 0};           // original game camera position of the last eye-0 camera block
static float g_fpLast240[3] = {0, 0, 0};       // translation of the last per-draw block (the skinned draw's block precedes its bone palette)
static const float g_cplDead = 0.0f;           // head-coupling dead zone (degrees): fixed at 0, the game camera follows the head from the first degree
static unsigned g_fpCandFrame = ~0u, g_fpLost = 0;
static bool g_fpCandOk = false;
static float g_fpCandScore = 1e9f, g_fpCand[3] = {0, 0, 0}, g_fpCandAlong = 0, g_fpCandLat = 0;
static unsigned g_fpCandN = 0;
// input diagnostics (how does the game read the mouse?)
// Head-coupled camera: synthetic mouse motion makes the game's own camera follow the head, so its culling matches the view.
static bool g_couple = true;
static float g_kY = 0.0f, g_kP = 0.0f;             // game view rotation (rad) per mouse pixel (yaw to the right / pitch up), calibrated
static float g_cplI[2] = {0, 0};                   // rotation (yaw, pitch) the injection has added to the game camera
static float g_cplIa[2] = {0, 0};                  // rotation as the game has actually applied it by the time of this frame's camera block (delayed)
static float g_cplLag = 2.0f;                      // frames between the mouse movement injected in a frame and the game's camera showing it (measured ~2.0)
static const int HN = 10;
static float g_cplHist[2][HN];                     // injected rotation history, [0] = this frame, [1] = previous frame, ...
static float g_pxHist[2][HN];                      // mouse pixels (injected last frame + real) history for the sensitivity regression
static float histAt(const float *h, float d) {     // value d frames ago, linear interpolation
    if (d < 0.0f) d = 0.0f;
    if (d > HN - 1.001f) d = HN - 1.001f;
    const int i = (int)d;
    const float f = d - (float)i;
    return (1.0f - f) * h[i] + f * h[i + 1];
}
static void histPush(float *h, float v) { for (int i = HN - 1; i > 0; i--) h[i] = h[i - 1]; h[0] = v; }
static void histScale(float *h, float k) { for (int i = 0; i < HN; i++) h[i] *= k; }
static void histFill(float *h, float v) { for (int i = 0; i < HN; i++) h[i] = v; }
static int g_cplAxes = 1;                          // head coupling axes: 0 = yaw + pitch, 1 = horizontal only
struct BlkRec { float f5, f27, head, elev; };
static BlkRec g_blkRec[6];                         // camera blocks seen (eye 0) in the last complete game frame, for the trace
static int g_cbN = 0, g_blkNPrev = 0;
static BlkRec g_blkPrev[6];
static Uint64 g_blkFrame = ~0ull;
static float g_lockD[3] = {0, 0, 0};               // offset (game camera axes) that moves the game camera to its slow-average spot in the cab
static float g_lockRrel[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}, g_lockTc[3] = {0, 0, 0};  // cab orientation / position relative to the game camera (camera axes), last measured
struct LabCand { float R[9], t[3], l; int buf = -1, row = -1; };            // a rigid-looking draw near the camera: orientation (world<-part), camera-relative position, scale
struct RefPose { float R[9], t[3], l; };
static float g_lockDbg[5] = {0, 0, 0, 0, 0};       // trace: lock active, correction angle (deg), eye offset (m)
static const int kLabMax = 256;                    // the full game's part rows add up to ~60 pieces near the camera
static LabCand g_labC[kLabMax];
static LabCand g_tpC[320];                          // third person: rigid draws 1.5-25 m from the camera (candidates for the vehicle body)
static int g_tpN = 0, g_tpBodyN = 0;
static float g_tpBodyDist = 0.0f, g_camF27 = 0.0f;
static int g_labN = 0;
static RefPose g_refPrev, g_refPrev2, g_refTrk, g_refPred;
struct CabMember { float o[3], l, Rm[9]; float bad = 0.0f; int seen = 0; bool off = false; bool inGrp = false; float rate = 0.0f; int rateN = 0; float pc[3] = {0, 0, 0}; float rel[9]; unsigned long long relFrame = 0; float yawP = 0.0f, yawR = 0.0f; unsigned long long yawF = 0; int yawN = 0; };              // a part that turns with the cab: its offset in the cab frame and its scale
static CabMember g_mem[48];
static int g_memN = 0, g_cabCnt = 0;
static int g_refCnt = 0, g_refLost = 0;
static bool g_refTrkOk = false, g_lockInit = false, g_lockUse = false;
static float g_lockQoff[4] = {0, 0, 0, 1}, g_lockO[3] = {0, 0, 0};
static float g_lockDbgO = 0.0f, g_lockDbgQ = 0.0f, g_lockDbgW = 0.0f;  // trace: how far the game camera is from the learnt eye spot (m) / rotation (deg)  // slow average of the camera pose in the reference part's frame
static float g_dpW[3] = {0, 0, 0};                  // last frame's orbit swing-back (world offset added to the game camera), so the lock learns the corrected eye spot
static float g_eyeBase[3] = {0, 0, 0};  // v0.9.80 trace: eye 0 in the world without the headset's own position (game camera + swing-back + lock)
static bool g_rotLock = true;                       // cab rotation lock: in the cockpit the view rotation comes from the cab part, not from the game camera
static int g_realRecent = 0;                        // frames since the real mouse moved the game camera (counts down)
static unsigned g_tfDraws = 0, g_tfOps = 0;          // draws patched / right-eye replay ops of the frame (timing log)
static float g_refExt[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // measured cab orientation carried one frame on (backup)
static int g_camJumpN = 0;                          // frames where the game camera jumped against the cab (backup used)
static bool g_camJump = false;
static int g_kRescale = 0;
static float g_cabSpdE = 1.0f, g_cabTurnE = 1.0f;   // cab speed (m/s) and turn rate (rad/s), smoothed
static float g_cabMeasT[3] = {0, 0, 0}, g_cabMeasR[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // v0.9.82: last measured cab pose in the world (position, world <- part)
static float g_lockDbgP = 0.0f;                     // trace: weight of the measured eye spot (0 = carried by the game camera, 1 = measured)
// v0.9.84 game-step aware cab prediction. The game moves its camera position, the vehicle and its parts at 60 Hz (every 6th frame at
// 72 Hz repeats them), while the camera rotation (mouse / head coupling) changes every frame.
static bool g_tickNow = false;                       // this frame's game camera position differs from the last frame's (a game step)
static float g_tkFwdFrame[3] = {0, 0, -1};           // this frame's raw game camera forward (world)
static float g_tkPos[3] = {0, 0, 0};                 // game camera position in the cab part's frame, last measured frame
static float g_tkFwdP[3] = {0, 0, -1};               // game camera forward in the cab part's frame at the last game step (horizontal)
static float g_tkDR[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // cab rotation per game step (world)
static bool g_tkValid = false, g_tkFwdOk = false, g_tkDROk = false;
static float g_lockDbgT = 0.0f;                      // trace: 1 = step prediction used, + 2 on a game-step frame, + 4 this frame's cab parts used
// v0.9.85: the cab group's parts as rows of the part buffers (filled by labFrame), so the camera patch can solve the cab from THIS
// frame's rows (the game uploads them before it draws) instead of predicting it from the last frame.
struct CabRow { int buf, row, m; };
static CabRow g_cfRows[48];
static int g_cfN = 0;
static int g_labBuf = -1, g_labRow = -1;             // part buffer / row of the candidate labSample is given (-1 = not a part row)
static unsigned long long g_cfHit = 0, g_cfMiss = 0; // frames with / without this frame's cab rows while the lock is on
static bool cabNowSolve(float R[9], float g[3], int &nUsed);
static bool rideSolve(const float *f, float at[3], float up[3]);
static float g_cabNowR[9], g_cabNowG[3];             // v0.10.1: the cab of the frame being rendered (world <- part; part origin from the game camera)
static unsigned long long g_cabNowF = ~0ull;        // frame it is for
static int g_cabStillN = 0;                         // frames the vehicle has been standing still
static float g_cabDR = -1.0f;                      // cab rotation between the last two measured frames (rad), -1 = unknown
static bool g_blkVeh = false;                       // the vehicle turned during the current sensitivity block                          // frames left after a head-coupling sensitivity change (its turn estimate jumped)
static float g_viewVg[9];                          // final view rotation of eye 0 (trace)
static bool g_rotLockOn = false;                    // the cab rotation lock acted on this frame's camera (trace / log)
static float g_rotLockIaPrev = 0.0f;              // injected yaw at the previous lock update (skip averaging while it changes fast)
static double g_regSxy[3] = {0, 0, 0}, g_regSxx[3] = {0, 0, 0};  // per camera mode: how far the game camera swings sideways per radian of turn (orbit radius)
static float g_regPos[3] = {0, 0, 0}, g_regFwd[2] = {0, 1}, g_regIaPrev = 0.0f, g_pivR = 0.0f;
static int g_regMode = -1;
static bool g_regHave = false;
static float wrapPi(float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; }
static bool g_loadScr = true;                      // loading-screen watchdog (keeps the headset alive while the game is not rendering)
static int g_msSmoothMs = 0;                      // mouse smoothing time constant (ms, 0 = off): mouse counts arrive in whole steps that do not line up with the frames
static float g_msAcc[2] = {0, 0}, g_msOut[2] = {0, 0};  // counts waiting to be released / released and waiting to go to the game
static float g_cplPend[2] = {0, 0};                // pixels waiting to be injected
static float g_cplVg[9], g_cplVgPrev[9];           // last / previous original game view rotation (rows right, up, back)
static bool g_cplNew = false, g_cplHavePrev = false;
static int g_cplCal = -1;                          // calibration frame counter (-1 = not calibrating)
static double g_cplSumObs[2], g_cplSumPx[2];
static float g_cplRealPx[2] = {0, 0};              // real mouse pixels seen since the last controller step
static unsigned g_cplWin = 0;
static bool g_autoRecenter = true;                 // countdown + recenter when the headset first tracks
static float g_arSecs = 5.0f;
static unsigned long long g_arStartMs = 0;
static bool g_arDone = false;
static int g_arShown = -1;
static bool g_cplRecal = false;                    // panel: redo the mouse sensitivity calibration
static float g_fpOverS = 0.0f;                     // g_fpOver as shown: eased every frame (g_fpOver itself only changes every 3rd frame, which made the view step)
static float g_fpOver = 0.0f;                      // first person: extra pitch (rad, up positive) beyond the game's own pitch limit
static int g_cplMode = 0;                          // 0 = on foot / close chase camera, 1 = mid, 2 = far chase
static float g_modeK[3][2];                        // adaptive sensitivity per camera mode (0 = unset: use the calibrated value)
static double g_modeSxy[3][2], g_modeSxx[3][2];
static int g_modeBlk[3];
static float g_blkPx[2], g_blkObs[2];
static int g_blkN = 0;
static float g_cplInjPrev[2] = {0, 0};
static float curK(int a) { const float k = g_modeK[g_cplMode][a]; return k != 0.0f ? k : (a ? g_kP : g_kY); }
static double g_cplObsSum[2] = {0, 0};            // diagnostic: observed game camera rotation minus the user's real mouse part
static Uint64 g_cplNextCal = 0;
static double g_cplSumReal[2] = {0, 0};            // real mouse pixels during the calibration (must stay ~0)                    // do not (re)start the mouse calibration before this frame
// Direct force feedback (SDL haptics) for wheels and FFB joysticks, driven by the same vehicle motion as the SimHub output
static bool g_ffbOn = false;
static int g_ffbGain = 70;                         // wheel strength %
static int g_ffbSpring = 100;                      // centring spring / damper %
static int g_ffbFx = 100;                          // effects (slope pull, jolts, vibration) %
static int g_ffbStickPct = 70;                    // joystick strength % (v0.9.68: separate from the wheel)
static bool g_ffbInvert = false;                   // flip the direction of the pushing forces (slope, jolts, test)
static char g_ffbWheel[96] = "";                   // device used as the wheel: "" auto, "none", or the device name
static char g_ffbStick[96] = "";                   // device used as the joystick (2 axes): "" auto, "none", or the device name
static volatile ULONGLONG g_ffbTestMs = 0;         // test pulse running since (tick ms)
static volatile bool g_ffbHapReady = false;        // haptic subsystem started (game thread)
static char g_ffbStatus[96] = "Off";
static int g_ffbToolPct = 100;                     // joystick: tool contact (bucket / blade in the soil) strength % (old setting, default for the tool effects)
// per-effect strength % (v0.9.69), VR menu tab "FFB fx"
enum { FX_SPRING, FX_DAMPER, FX_SLOPE, FX_LOAD, FX_JOLT, FX_RUMBLE, FX_TSTIFF, FX_TGRIND, FX_TTHUD, FX_DUMP, FX_N };
static int g_fx[2][FX_N] = {{100, 100, 100, 100, 100, 100, 100, 100, 100, 100}, {100, 100, 100, 100, 100, 100, 100, 100, 100, 100}};  // [0] wheel, [1] joystick
static int g_fxDev = 1;                            // VR menu: which device the FFB fx tab adjusts
static bool g_ffbTp = true;                        // force feedback in third person (v0.9.71): tool effects live, held driving effects fade out
static int g_ffbDbgMode = 0;                       // force feedback debug overlay: 0 off, 1 wheel, 2 joystick, 3 both
struct FfbDbg { bool on, live, test, tp; char name[48]; float spring, damper, x, y, rumble, hz, slope, load, jolt, tool, grind, thud, dump, entries; };
static FfbDbg g_ffbDbg[2];                         // written by the FFB thread, drawn by the overlay
static bool g_cockpitMouseLock = true;             // ini cockpit_mouse_lock: mouse look blocked in the cockpit from the start (the mouse block, kept on)
static const char *kFxKey[FX_N] = {"ffb_fx_centring_pct", "ffb_fx_damper_pct", "ffb_fx_slope_pct", "ffb_fx_load_pct", "ffb_fx_jolts_pct", "ffb_fx_rumble_pct",
                                   "ffb_fx_tool_stiffness_pct", "ffb_fx_tool_grind_pct", "ffb_fx_tool_thud_pct", "ffb_fx_bucket_empty_pct"};
static const char *kFxName[FX_N] = {"Centring spring", "Damper", "Slope pull", "Sideways / braking load", "Jolts (bumps, hits)", "Rumble (engine, road, tracks)",
                                    "Tool: stiffness in the soil", "Tool: grinding", "Tool: thud on contact", "Bucket emptying"};
static const char *kFxI18n[FX_N] = {"fx.spring", "fx.damper", "fx.slope", "fx.load", "fx.jolt", "fx.rumble", "fx.tstiff", "fx.tgrind", "fx.tthud", "fx.dump"};
static const char *trFxName(int i) { return i18n::tr(kFxI18n[i], kFxName[i]); }
static volatile float g_toolSlots = 0.0f;          // tool contact: non-zero force entries in the game's tool force readback (0 = tool free)
static volatile double g_toolT = 0.0;              // when it was last read
static std::mutex g_ffbNameMx;
static std::vector<std::string> g_ffbNames;        // force feedback devices seen in the last scan
// SimHub external-sim telemetry
static bool g_simOn = false;
static int g_simPort = 30777;
static float g_simSmoothMs = 100.0f;
static float g_simRampS = 0.8f;                    // SimHub: how long the output eases after switching between cockpit / third person
static float g_refWorld[3] = {0, 0, 0};            // world position of the tracked cab part
// vehicle identity for SimHub (VehicleId / VehicleName): detected from the game's cockpit FOV (each vehicle has its own cab_fov) or chosen by hand
static const int kVehN = vehicles::kAll;  // the known ones, then those of the game's mods as they are met (src/vehicles.h)
static const int kVehBike = vehicles::kDirtBike;  // the character rides it (g_riding): never g_inVeh, so nothing meant for cabs runs
static vehicles::List g_vehicles;
static const char *vehId(int i) { return g_vehicles.id(i); }
static const char *vehName(int i) { return g_vehicles.name(i); }
static const char *trVehName(int i) { return i >= 0 && i < vehicles::kKnown ? i18n::tr(vehicles::kKinds[i].text, vehName(i)) : vehName(i); }
static int g_vehSel = 0;                                     // 0 = auto (HUD panel), 1..4 = the vehicle chosen by hand
static bool g_tpTrack = false;                               // SimHub motion in third person from the camera orbit pivot (experimental)
static float g_liveSpeed = 0.0f, g_livePitch = 0.0f, g_liveRoll = 0.0f;   // what is being sent to SimHub (for the panel)
static int vehEffective();
// v1.1.8-test16: what the game itself says the player drives. -2: it cannot be read (a game update?), -1: on foot, in a menu or no name.
static int gameVehicle(std::string *said = nullptr) {
    static std::mutex mx;
    std::lock_guard<std::mutex> held(mx);
    static unsigned known = 0;
    static int now = -2;
    static std::string name;
    if (gamedata::seatChanged(known)) {
        const gamedata::SeatInfo s = gamedata::seatInfo();
        known = s.change;
        for (const std::string &m : s.all) if (!m.empty()) { if (now == -2) now = -1; break; }
        name = s.name;
        if (now != -2) {
            const int had = g_vehicles.count();
            now = g_vehicles.find(name);
            if (g_vehicles.count() != had) logf("vehicle: '%s' is new to the mod, it gets settings of its own", vehId(now));
        }
    }
    if (said) *said = name;
    return now;
}
static int g_vehDet = -1;                                    // vehicle detected from the HUD panel (0..3), -1 = not decided yet
static bool g_vehSure = false;                               // v1.0.21: recognised (cab parts or HUD panel), not the fallback "Truck"
// v1.0.21: seat forward / back per vehicle, added to g_cabFwd (all vehicles). ini cockpit_forward_truck_m ...
static float g_cabFwdVeh[kVehN] = {};
static float g_cabUpVeh[kVehN] = {};            // v1.0.23: the same for the eye height, added to g_heightOff. ini cockpit_height_truck_m ...
static int seatVehicle() { return g_vehSel > 0 ? g_vehSel - 1 : (g_inVeh && g_vehSure ? g_vehDet : -1); }
static void seatOffset(float &fwd, float &up) {  // eased over a moment: the vehicle is recognised a second or two after the cockpit view starts
    static float cur[2] = {0.0f, 0.0f};
    static unsigned long long fr = 0;
    if (fr != g_frame) {
        const int v = seatVehicle();
        const float want[2] = {g_cabFwd + (v >= 0 ? g_cabFwdVeh[v] : 0.0f), g_heightOff + (v >= 0 ? g_cabUpVeh[v] : 0.0f)};
        for (int i = 0; i < 2; i++) cur[i] = g_frame > fr + 30 || std::fabs(want[i] - cur[i]) < 0.0005f ? want[i] : cur[i] + 0.12f * (want[i] - cur[i]);
        fr = g_frame;
    }
    fwd = cur[0];
    up = cur[1];
}
static int g_vehCand = -2;                                   // candidate seen in the recent frames (-1 = no panel)
static ULONGLONG g_vehCandT = 0, g_vehEnterT = 0, g_vehGoneT = 0;
static int g_panelW = 0, g_panelH = 0;
// button bindings (joysticks, gamepads, wheels, button boxes) and the mouse-motion block
struct PadBind { char dev[64]; int nb; int btn[3]; float hold; int ax, axDir, axRest; };  // ax = axis index + 1 (0 = buttons only)
static const int kBindN = 12;
static PadBind g_bind[kBindN];                               // 0 VR menu, 1 recenter, 2 first person, 3 mouse block, 4 motion output, 5 bucket dump (held, for the FFB), 6 VR / flat switch
static const char *kBindName[kBindN] = {"VR menu", "Recenter", "First person", "Mouse block while driving", "Motion output on/off", "Bucket dump control", "VR / flat switch",
                                          "Music play / pause", "Music next", "Music previous", "Music source switch", "Music player show / hide"};  // v0.9.99: 7-11 music
static const char *kBindI18n[kBindN] = {"bind.menu", "bind.recenter", "bind.fp", "bind.mouse_block", "bind.motion", "bind.dump", "bind.flat",
                                        "bind.mus_play", "bind.mus_next", "bind.mus_prev", "bind.mus_source", "bind.mus_show"};
static const char *trBindName(int a) { return (a >= 0 && a < kBindN) ? i18n::tr(kBindI18n[a], kBindName[a]) : ""; }
static volatile bool g_dumpCtl = false;  // the bucket dump control is held / deflected (bind 5)
static int g_keyMouseBlk = VK_F1;
static int g_keyFlat = VK_F10;                                    // v0.9.98: VR / flat switch key (rebindable; was fixed F10)
static bool g_keyFlatState = false;
static int g_keyShot = VK_SNAPSHOT;                               // screenshot key (rebindable in the VR menu, Bindings tab)
// v0.9.99: music player (local files + internet radio, music.cpp). Keys: play/pause, next, previous, source switch, show player.
static int g_keyMus[5] = {VK_MEDIA_PLAY_PAUSE, VK_MEDIA_NEXT_TRACK, VK_MEDIA_PREV_TRACK, 0, 0};
static bool g_keyMusState[5];
static const char *kMusKeyIni[5] = {"music_play_key", "music_next_key", "music_prev_key", "music_source_key", "music_show_key"};
static const char *kMusKeyName[5] = {"Music play / pause", "Music next", "Music previous", "Music source switch", "Music player show / hide"};
static const char *kMusKeyI18n[5] = {"bind.mus_play", "bind.mus_next", "bind.mus_prev", "bind.mus_source", "bind.mus_show"};
static const char *trMusKeyName(int m) { return (m >= 0 && m < 5) ? i18n::tr(kMusKeyI18n[m], kMusKeyName[m]) : ""; }
static int g_musSource = 0, g_musVol = 60, g_musPopupS = 5, g_musLastFile = -1, g_musLastStation = 0;
static bool g_musShuffle = false, g_musPopup = true, g_musAutoplay = false;
static std::wstring g_musFolder;           // vrprobe.ini music_folder (the launcher sets it); empty = the Windows Music folder
static bool g_musStarted = false, g_musPinned = false;
static ULONGLONG g_musShowUntil = 0;
static unsigned long long g_musSeen = 0;
// v0.10.0: the player in the cab. Per vehicle (truck, loaders, hauler, dozer, excavator, other) a spot you choose by looking at it:
// position relative to the game camera and card rotation, both in the cab's axes (the game camera sits still in the cab).
static int g_musCab = 2;                       // 0 off (popup as before), 1 on changes, 2 always while the player is on
static float g_musCabW = 0.20f;                // card width in the cab (m)
static float g_musAsp = 196.0f / 640.0f;       // v1.0.6: card height / width for new spots and the popup, ini music_height_pct
// v0.10.5: the menu can be dragged by its title with the mouse; offset from straight ahead, in units of its distance (so it keeps
// its direction when the distance changes). Right click on the title puts it back.
static float g_menuX = 0.0f, g_menuY = 0.0f;
static bool g_menuDrag = false;
static int g_menuReset = 0;
static int g_musAlpha = 100;                    // v0.10.5: music card opacity, %
static float g_musPlaceD = 0.60f;              // how far ahead of your eyes the card is placed (m)
// v0.10.2: a spot per cab, recognised by the layout of the cab's own parts (the HUD vehicle detection called every vehicle a
// truck, and the swing check called some an excavator half way through, so spots were saved under the wrong vehicle)
struct MusSpot { float A[3], Q[4], W = 0.2f, H = 0.06125f; std::vector<float> pts; };  // v1.0.6: H = card height (m)  // v0.10.4: W = card width in this cab (m)  // spot and card rotation (cab axes, from the game camera); cab part positions (same frame)
static std::vector<MusSpot> g_musSpots;
// v1.1.6-test3: the parking camera per cab, recognised like the music player's spots: settings, and the screen's place in the cab
struct RcCab { RcSet s; MusSpot spot; bool placed = false; };
static std::vector<RcCab> g_rcCabs;
static int g_rcCabCur = -1;          // the saved cab you sit in (-1 = none: g_rcDef counts)
static bool g_rcCabNeed = true;      // recognise the cab again
static ULONGLONG g_rcPlaceUntil = 0;  // placing: the screen follows your view until then
static bool g_rcPlacing = false;
static std::vector<rearcam::CabAnchor> g_rcAnchors;  // ini rear_cam_anchor_N: the part each vehicle's camera place is kept against
static std::vector<rearcam::RearFrame> g_rcFrames;  // ini rear_frame_N: the rear frame part of each articulated vehicle
static RcSet &rcS() { return g_rcCabCur >= 0 && g_rcCabCur < (int)g_rcCabs.size() ? g_rcCabs[g_rcCabCur].s : g_rcDef; }
static float clampf(float v, float lo, float hi);
static void rcClamp(RcSet &r) {
    r.back = clampf(r.back, -10.0f, 20.0f); r.side = clampf(r.side, -5.0f, 5.0f); r.up = clampf(r.up, -3.0f, 10.0f);
    r.pitch = clampf(r.pitch, -45.0f, 90.0f); r.yaw = clampf(r.yaw, -180.0f, 180.0f); r.fov = clampf(r.fov, 20.0f, 150.0f);
    r.bright = clampf(r.bright, 10.0f, 1000.0f); r.gamma = clampf(r.gamma, 0.3f, 3.0f); r.contrast = clampf(r.contrast, 20.0f, 300.0f);
    r.sat = clampf(r.sat, 0.0f, 300.0f); r.W = clampf(r.W, 0.04f, 1.50f); r.H = clampf(r.H, 0.04f, 1.50f);
    r.flip = r.flip ? 1 : 0;
}
static bool g_musMatchNeed = true;            // recognise the cab (again) on the next frame
static int g_musSpotCur = -1;                  // the spot of the cab you sit in (-1 = none recognised)
static ULONGLONG g_musPlaceUntil = 0;          // placing: the card follows your view until then
static int g_musPlaceSlot = -1;
static std::atomic<int> g_musPlaceSec{0};      // seconds left, shown on the card while placing
static const char *kMusCabOldIni[] = {"music_cab_truck", "music_cab_loaders", "music_cab_hauler", "music_cab_dozer", "music_cab_excavator", "music_cab_other"};
static void musicLog(const char *s) { logf("%s", s); }
static std::wstring musicFolder() {
    if (!g_musFolder.empty()) return g_musFolder;
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Music, 0, nullptr, &p)) && p) r = p;
    if (p) CoTaskMemFree(p);
    return r;
}
static std::wstring musicStations() {
    wchar_t w[MAX_PATH];
    MultiByteToWideChar(CP_ACP, 0, g_dir, -1, w, MAX_PATH);
    return std::wstring(w) + L"radio.txt";
}
static void musicEnsure() {  // the player starts on first use (or at start with autoplay), so an unused player costs nothing
    if (g_musStarted) return;
    g_musStarted = true;
    music::setLogger(musicLog);
    music::start(musicFolder(), musicStations(), g_musSource, g_musVol, g_musShuffle, g_musLastFile, g_musLastStation, g_musAutoplay);
}
static void musicShow() { if (g_musPopup) g_musShowUntil = GetTickCount64() + (ULONGLONG)g_musPopupS * 1000; }
static void musicCmd(int c) {  // 0 play/pause, 1 next, 2 previous, 3 source switch, 4 show / hide the player
    if (c == 4) {
        const bool shown = g_musPinned || GetTickCount64() < g_musShowUntil;
        if (shown) { g_musPinned = false; g_musShowUntil = 0; }
        else { musicEnsure(); g_musPinned = true; }
        logf("music: player %s", shown ? "hidden" : "shown");
        return;
    }
    const bool wasStarted = g_musStarted;
    musicEnsure();
    switch (c) {
        case 0: if (wasStarted || !g_musAutoplay) music::playPause(); break;
        case 1: music::next(); break;
        case 2: music::prev(); break;
        case 3: g_musSource = 1 - g_musSource; music::setSource(g_musSource); break;
        default: break;
    }
    musicShow();
}
static bool g_keyShotState = false, g_shotReq = false;
static int g_shotDiv = 2;                                   // screenshots are saved at 1/g_shotDiv size (ini screenshot_size_pct: 100 / 50 / 25)
static bool g_keyMouseBlkState = false;
static bool g_mouseBlock = false;  // real mouse motion / wheel blocked (starts off on every launch)
static int g_padCap = -1;                                    // binding being captured (-1 none)
static ULONGLONG g_padCapT0 = 0;
static bool g_padCapArmed = false;
static void bindReset(int a) { memset(&g_bind[a], 0, sizeof g_bind[a]); g_bind[a].hold = (a < 2) ? 2.0f : 0.0f; }
struct HudDraw { SDL_Rect r; Uint32 n, first; };    // a draw of the game UI pass: clip rectangle and index count
static void *g_uiPassPtr = nullptr;
static SDL_Rect g_uiScis = {0, 0, 0, 0};
static HudDraw g_hud[512];
static int g_hudN = 0;
static float g_camF5 = 0.0f;                                 // projection scale of the last eye-0 camera block
static float g_simVg[9];                           // game view rotation without injected head rotation (rows right, up, back)
static bool g_simNew = false;
static float g_simVeh[9], g_simC[9];                // vehicle orientation from the cab part (rows right, up, back); calibration: part <- vehicle frame
static bool g_simVehOk = false;
static int g_simStatus = 0;                        // 0 = off, 1 = idle (not in a vehicle), 2 = sending motion
static unsigned g_simDisc = 0;                     // physics discontinuity counter
static unsigned g_inPoll = 0, g_inMotion = 0, g_inRelCalls = 0, g_inRelNonzero = 0, g_inMouseState = 0;

static std::string iniPath() { return std::string(g_dir) + "vrprobe.ini"; }

static std::string vkToText(int vk) {
    char b[32];
    if (vk == 0) return "none";
    if (vk >= VK_F1 && vk <= VK_F24) snprintf(b, sizeof b, "F%d", vk - VK_F1 + 1);
    else if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) snprintf(b, sizeof b, "%c", vk);
    else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) snprintf(b, sizeof b, "Num%d", vk - VK_NUMPAD0);
    else snprintf(b, sizeof b, "0x%02X", vk);
    return b;
}
static std::string vkDisplay(int vk) {
    switch (vk) {
        case 0: return i18n::tr("vk.not_set", "Not set");
        case VK_MEDIA_PLAY_PAUSE: return i18n::tr("vk.media_play", "Media Play/Pause");
        case VK_MEDIA_NEXT_TRACK: return i18n::tr("vk.media_next", "Media Next");
        case VK_MEDIA_PREV_TRACK: return i18n::tr("vk.media_prev", "Media Previous");
        case VK_MEDIA_STOP: return i18n::tr("vk.media_stop", "Media Stop");
        default: break;
    }
    std::string t = vkToText(vk);
    if (t.rfind("0x", 0) == 0) {
        char n[64] = {0};
        const UINT sc = MapVirtualKeyA((UINT)vk, MAPVK_VK_TO_VSC);
        if (GetKeyNameTextA((LONG)(sc << 16), n, sizeof n) > 0) return std::string(n) + " (" + t + ")";
    }
    return t;
}
static int textToVk(const char *s, int def) {
    while (*s == ' ') s++;
    if (!*s) return def;
    if (!_strnicmp(s, "none", 4)) return 0;
    if ((s[0] == 'F' || s[0] == 'f') && isdigit((unsigned char)s[1])) {
        const int n = atoi(s + 1);
        if (n >= 1 && n <= 24) return VK_F1 + n - 1;
    }
    if (!_strnicmp(s, "Num", 3) && isdigit((unsigned char)s[3])) return VK_NUMPAD0 + (s[3] - '0');
    if (s[1] == 0 && isalnum((unsigned char)s[0])) return toupper((unsigned char)s[0]);
    char *e = nullptr;
    const long v = strtol(s, &e, 0);
    if (e != s && v > 0 && v < 255) return (int)v;
    return def;
}
static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static float iniF(const char *k, float d) {
    char b[64];
    GetPrivateProfileStringA("vr", k, "", b, sizeof b, iniPath().c_str());
    return b[0] ? (float)atof(b) : d;
}
static int iniKey(const char *k, int d) {
    char b[64];
    GetPrivateProfileStringA("vr", k, "", b, sizeof b, iniPath().c_str());
    return b[0] ? textToVk(b, d) : d;
}
// Every write rewrites the whole file (~0.6 ms), and a save goes through ~190 keys: closing the menu stalled the game for 115 ms.
// Only values that differ from the last ones written go to the file. v = nullptr removes the key.
static void iniPut(const char *k, const char *v) {
    static std::mutex mx;
    static std::unordered_map<std::string, std::string> last;
    const std::string now = v ? std::string("=") + v : std::string();
    std::lock_guard<std::mutex> g(mx);
    auto it = last.find(k);
    if (it != last.end() && it->second == now) return;
    if (WritePrivateProfileStringA("vr", k, v, iniPath().c_str())) last[k] = now;
}
static void iniPutF(const char *k, float v) { char b[32]; snprintf(b, sizeof b, "%.3f", v); iniPut(k, b); }
static void iniVehicles() {  // vehicles of the game's mods met before, in their order
    char b[1024];
    GetPrivateProfileStringA("vr", "mod_vehicles", "", b, sizeof b, iniPath().c_str());
    g_vehicles.readModded(b);
}
static void iniPutI(const char *k, int v) { char b[32]; snprintf(b, sizeof b, "%d", v); iniPut(k, b); }

static void saveSimFfb() {  // the SimHub and force feedback settings (the flat edition writes only these)
    iniPutI("simhub_on", g_simOn ? 1 : 0);
    iniPutI("ffb_on", g_ffbOn ? 1 : 0);
    iniPutI("ffb_strength_pct", g_ffbGain);
    iniPutI("ffb_spring_pct", g_ffbSpring);
    iniPutI("ffb_effects_pct", g_ffbFx);
    iniPutI("ffb_invert", g_ffbInvert ? 1 : 0);
    iniPutI("ffb_stick_strength_pct", g_ffbStickPct);
    iniPutI("ffb_tool_pct", g_ffbToolPct);
    for (int i = 0; i < FX_N; i++) {
        iniPutI(kFxKey[i], g_fx[0][i]);
        std::string k = std::string("ffb_stick_") + (kFxKey[i] + 4);
        iniPutI(k.c_str(), g_fx[1][i]);
    }
    iniPutI("ffb_debug_overlay", g_ffbDbgMode);
    iniPutI("ffb_third_person", g_ffbTp ? 1 : 0);
    iniPut("ffb_wheel", g_ffbWheel);
    iniPut("ffb_stick", g_ffbStick);
    iniPutI("simhub_port", g_simPort);
    iniPutF("simhub_smooth_ms", g_simSmoothMs);
    iniPutF("simhub_ramp_s", g_simRampS);
    iniPutI("simhub_vehicle", g_vehSel);
    iniPutI("simhub_strength_pct", g_simStrength);
    iniPutI("simhub_tilt_max_deg", g_simTiltMax);
}
static void saveRest();
static void saveSettings() {
    if (g_flatOnly) { saveSimFfb(); return; }  // v1.0.24: its menu must not write the VR settings it changed for itself
    iniPut("recenter_key", vkToText(g_keyRecenter).c_str());
    iniPut("panel_key", vkToText(g_keyPanel).c_str());
    iniPut("fp_key", vkToText(g_keyFp).c_str());
    iniPut("mouse_block_key", vkToText(g_keyMouseBlk).c_str());
    iniPut("screenshot_key", vkToText(g_keyShot).c_str());
    iniPut("flat_key", vkToText(g_keyFlat).c_str());
    iniPutI("screenshot_size_pct", 100 / g_shotDiv);
    for (int m = 0; m < 5; m++) iniPut(kMusKeyIni[m], vkToText(g_keyMus[m]).c_str());
    if (g_musStarted) {
        const music::Info mi = music::info();
        if (music::lastFileIndex() >= 0) g_musLastFile = music::lastFileIndex();
        if (mi.source == music::SRC_RADIO && mi.index >= 0) g_musLastStation = mi.index;
    }
    iniPutI("music_source", g_musSource);
    iniPutI("music_volume", g_musVol);
    iniPutI("music_shuffle", g_musShuffle ? 1 : 0);
    iniPutI("music_popup", g_musPopup ? 1 : 0);
    iniPutI("music_popup_s", g_musPopupS);
    iniPutI("music_autoplay", g_musAutoplay ? 1 : 0);
    iniPutI("music_last_file", g_musLastFile);
    iniPutI("music_last_station", g_musLastStation);
    iniPutI("music_cab_mode", g_musCab);
    iniPutI("music_cab_width_cm", (int)std::lround(g_musCabW * 100.0f));
    iniPutI("music_height_pct", (int)std::lround(g_musAsp * 100.0f));
    iniPutI("music_cab_place_cm", (int)std::lround(g_musPlaceD * 100.0f));
    for (const char *k : kMusCabOldIni) iniPut(k, nullptr);  // v0.10.0 per-vehicle spots
    {
        char k[32];
        for (int i = 0; i < 32; i++) {
            snprintf(k, sizeof k, "music_cab_%d", i + 1);
            if (i >= (int)g_musSpots.size()) { iniPut(k, nullptr); continue; }
            const MusSpot &sp = g_musSpots[i];
            std::string v;
            char b[96];
            snprintf(b, sizeof b, "%.4f,%.4f,%.4f,%.5f,%.5f,%.5f,%.5f,%.4f,%.4f", sp.A[0], sp.A[1], sp.A[2], sp.Q[0], sp.Q[1], sp.Q[2], sp.Q[3], sp.W, sp.H);
            v = b;
            for (size_t j = 0; j < sp.pts.size(); j++) { snprintf(b, sizeof b, "%s%.3f", j % 3 ? "," : ";", sp.pts[j]); v += b; }
            iniPut(k, v.c_str());
        }
    }
    for (int a = 0; a < kBindN; a++) {
        char k[40], v[96];
        snprintf(k, sizeof k, "bind%d_dev", a);
        iniPut(k, g_bind[a].dev);
        snprintf(k, sizeof k, "bind%d_btn", a);
        snprintf(v, sizeof v, "%d,%d,%d", g_bind[a].nb > 0 ? g_bind[a].btn[0] : -1, g_bind[a].nb > 1 ? g_bind[a].btn[1] : -1, g_bind[a].nb > 2 ? g_bind[a].btn[2] : -1);
        iniPut(k, v);
        snprintf(k, sizeof k, "bind%d_hold_s", a);
        iniPutF(k, g_bind[a].hold);
        snprintf(k, sizeof k, "bind%d_axis", a);
        snprintf(v, sizeof v, "%d,%d,%d", g_bind[a].ax - 1, g_bind[a].axDir, g_bind[a].axRest);
        iniPut(k, v);
    }
    iniPutF("fp_head_m", g_fpUp);
    saveSimFfb();
    saveRest();
}
static void saveRest() {
    iniPutI("cockpit_mouse_lock", g_cockpitMouseLock ? 1 : 0);
    iniPut("dyn_res", nullptr);  // v1.0.23: dynamic resolution removed (every change stalls the picture)
    iniPut("dyn_res_min_pct", nullptr);
    iniPutI("diag_joy", g_diagJoy ? 1 : 0);
    iniPutI("vignette_mode", g_vigMode);
    iniPutI("vignette_pct", g_vigPct);
    iniPutI("vignette_turn_deg", g_vigDeg);
    iniPutI("mouse_smooth_ms", g_msSmoothMs);
    iniPutI("couple_head", g_couple ? 1 : 0);
    iniPutI("auto_recenter", g_autoRecenter ? 1 : 0);
    iniPutF("auto_recenter_s", g_arSecs);
    {
        auto putK = [](const char *k, float v) { char b[32]; snprintf(b, sizeof b, "%.7f", v); iniPut(k, b); };
        putK("couple_k_yaw", g_kY);
        putK("couple_k_pitch", g_kP);
        for (int m = 0; m < 3; m++) {
            char n[48];
            snprintf(n, sizeof n, "couple_k%d_yaw", m);
            putK(n, g_modeK[m][0]);
            snprintf(n, sizeof n, "couple_k%d_pitch", m);
            putK(n, g_modeK[m][1]);
        }
        iniPutF("couple_delay_frames", g_cplLag);
        iniPutI("loading_screen", g_loadScr ? 1 : 0);
        iniPutI("couple_axes", g_cplAxes);
        iniPutI("cab_rot_lock", g_rotLock ? 1 : 0);
        iniPutI("settings_rev", 95);
        iniPutF("gesture_hold_s", g_holdS);
        iniPutI("render_scale_pct", g_rsPct[0]);
        iniPutI("headset_scale_pct", g_rsPct[1]);
        iniPutI("headset_resolution", g_hmdRes ? 1 : 0);
        iniPutI("seat_still", g_seatStill ? 1 : 0);
        iniPutI("hud_own_shape", g_hudOwn ? 1 : 0);
        iniPutI("mirrors_follow_head", g_mirHead ? 1 : 0);
        iniPutI("camera_hook", g_camHook ? 1 : 0);
    }
    iniPutI("match_headset_fov", g_matchFov ? 1 : 0);
    iniPutI("fov_horizontal_pct", g_fovPctH);
    iniPutI("fov_vertical_pct", g_fovPctV);
    iniPutI("outline_width_pct", g_outlinePct);
    iniPutI("rear_cam", g_rcMode);
    iniPutF("rear_cam_back", g_rcDef.back);
    iniPutF("rear_cam_side", g_rcDef.side);
    iniPutF("rear_cam_up", g_rcDef.up);
    iniPutF("rear_cam_pitch", g_rcDef.pitch);
    iniPutF("rear_cam_yaw", g_rcDef.yaw);
    iniPutF("rear_cam_fov", g_rcDef.fov);
    iniPutF("rear_cam_brightness", g_rcDef.bright);
    iniPutF("rear_cam_gamma", g_rcDef.gamma);
    iniPutF("rear_cam_contrast", g_rcDef.contrast);
    iniPutF("rear_cam_saturation", g_rcDef.sat);
    iniPutF("rear_cam_width_m", g_rcDef.W);
    iniPutF("rear_cam_height_m", g_rcDef.H);
    iniPutI("rear_cam_flip", g_rcDef.flip);
    iniPutI("rear_cam_in_vehicle", g_rcDef.on);
    iniPutI("rear_cam_flip_v2", 1);  // saved since the picture is mirrored by default
    iniPutI("rear_cam_place_cm", (int)std::lround(g_rcPlaceD * 100.0f));
    for (int i = 0; i < 32; i++) {  // rear_cam_cab_N = settings, screen placed, spot, rotation ; cab parts (see loadSettings)
        char k[32], b[320];
        snprintf(k, sizeof k, "rear_cam_cab_%d", i + 1);
        if (i >= (int)g_rcCabs.size()) { iniPut(k, nullptr); continue; }
        const RcCab &q = g_rcCabs[i];
        const RcSet &r = q.s;
        snprintf(b, sizeof b, "%.3f,%.3f,%.3f,%.2f,%.2f,%.2f,%.1f,%.3f,%.1f,%.1f,%.4f,%.4f,%d,%d,%.4f,%.4f,%.4f,%.5f,%.5f,%.5f,%.5f,%d", r.back, r.side, r.up, r.pitch, r.yaw, r.fov,
                 r.bright, r.gamma, r.contrast, r.sat, r.W, r.H, r.flip, q.placed ? 1 : 0, q.spot.A[0], q.spot.A[1], q.spot.A[2], q.spot.Q[0], q.spot.Q[1], q.spot.Q[2], q.spot.Q[3], r.on);
        std::string v = b;
        for (size_t j = 0; j < q.spot.pts.size(); j++) { snprintf(b, sizeof b, "%s%.3f", j % 3 ? "," : ";", q.spot.pts[j]); v += b; }
        iniPut(k, v.c_str());
    }
    for (int i = 0; i < 16; i++) {  // the cab part each vehicle's camera place is kept against
        char k[32], b[128];
        snprintf(k, sizeof k, "rear_cam_anchor_%d", i + 1);
        if (i >= (int)g_rcAnchors.size()) { iniPut(k, nullptr); continue; }
        const rearcam::CabAnchor &a = g_rcAnchors[i];
        snprintf(b, sizeof b, "%d,%d,%d,%.4f,%.4f,%.4f", a.model, a.count, a.index, a.ref[0], a.ref[1], a.ref[2]);
        iniPut(k, b);
    }
    for (int i = 0; i < 16; i++) {  // the articulated vehicles' rear frames, found by the mod
        char k[32], b[160];
        snprintf(k, sizeof k, "rear_frame_%d", i + 1);
        const auto &fr = g_rcFrames;
        if (i >= (int)fr.size()) { iniPut(k, nullptr); continue; }
        const rearcam::RearFrame &f = fr[i];
        snprintf(b, sizeof b, "%d,%d,%d,%d,%d,%d,%d,%.4f,%.4f,%.4f", f.model, f.count, f.index, f.run, f.map[0], f.map[1], f.map[2], f.ref[0], f.ref[1], f.ref[2]);
        iniPut(k, b);
    }
    iniPutI("rear_cam_resolution", g_rcRes);
    iniPutI("rear_cam_water", g_rcWaterOn ? 1 : 0);
    iniPutI("rear_cam_frame", g_rcFrameOn ? 1 : 0);
    iniPutF("rear_cam_stay_s", g_rcStayS);
    iniPutF("rear_cam_fade_s", g_rcFadeS);
    iniPutI("graphics_improvements", g_air.graphics ? 1 : 0);
    iniPutI("air_clouds", g_air.clouds ? 1 : 0);
    iniPutF("air_cloud_amount", g_air.cloudAmount);
    iniPutF("air_cloud_thickness_m", g_air.cloudThick);
    iniPutF("air_cloud_contrast", g_air.cloudContrast);
    iniPutI("water_reflections", g_air.water ? 1 : 0);
    iniPutF("water_reflectivity", g_air.mirror);
    iniPutF("water_ripples", g_air.ripples);
    iniPutF("water_rain", g_air.rain);
    iniPutF("rain_most_drops", g_rain.most);
    iniPutF("water_murkiness", g_air.murk);
    iniPutI("air_quality", g_air.quality);
    iniPut("look_contact", nullptr);  // gone in v1.1.8
    iniPut("look_soft_shadows", nullptr);
    iniPutF("look_wet_shores", g_air.shore);
    iniPutF("look_ground_detail", g_air.detail);
    iniPutF("look_shine", g_air.shine);
    iniPutF("look_leaf_light", g_air.leaf);
    iniPutF("look_plant_patches", g_air.patches);
    iniPut("look_plant_shade", nullptr);
    iniPutF("air_cloud_shadows", g_air.cloudShadow);
    iniPutI("air_cloud_layers", g_air.cloudLayers);
    for (const GfxSwitch &g : kGfx) iniPutI((std::string(g.key) + "_on").c_str(), g_air.isOn(g.sw) ? 1 : 0);
    iniPutF("grass_height", g_air.grassTall);
    iniPutF("grass_sway", g_air.grassSway);
    iniPutF("tree_sway", g_air.treeSway);
    iniPutI("fov_mode", g_fovMode);
    iniPutI("fov_inner_pct", g_fovInner);
    iniPutI("fov_outer_pct", g_fovOuter);
    iniPutI("fov_strength", g_fovStrength);
    iniPutI("fov_debug", g_fovDebug);
    iniPutI("fov_x_pct", g_fovX);
    iniPutI("fov_y_pct", g_fovY);
    iniPutF("fp_forward_m", g_fpFwd);
    iniPutF("fp_smooth_s", g_fpSmooth);
    iniPutF("fp_turn_smooth_s", g_fpTurn);
    iniPutI("ride_first_person", g_rideOn ? 1 : 0);
    iniPutF("ride_eye_up_m", g_rideUp);
    iniPutF("ride_eye_forward_m", g_rideFwd);
    iniPutF("ride_height_smooth_s", g_rideSmooth);
    iniPutF("fp_pitch_deg", g_fpPitch);
    iniPutF("fp_hide_radius_m", g_fpHideR);
    iniPutF("pitch_offset_deg", g_pitchOff);
    iniPutI("cab_level_view", g_cabLevel ? 1 : 0);
    iniPutI("cab_sway_pct", g_cabSway);
    iniPutI("cab_horizon_pct", g_cabHorizon);
    iniPutF("roll_offset_deg", g_rollOff);
    iniPutI("perf_overlay", g_perfHud ? 1 : 0);
    iniPutI("game_clock_steady", g_gameClock ? 1 : 0);
    iniPutI("recenter_on_vehicle", g_vehRecenter ? 1 : 0);
    iniPutF("height_offset_m", g_heightOff);
    iniPut("mod_vehicles", g_vehicles.count() > vehicles::kKnown ? g_vehicles.modded().c_str() : nullptr);
    for (int i = 0; i < g_vehicles.count(); i++) iniPutF((std::string("cockpit_height_") + vehId(i) + "_m").c_str(), g_cabUpVeh[i]);
    iniPutI("hide_driver", g_hideDriver ? 1 : 0);
    iniPut("spray_offset_x_pct", nullptr);  // v1.0.28: the HUD offset is gone (the aim marker replaces it)
    iniPut("spray_offset_y_pct", nullptr);
    iniPutI("aim_marker_mode", g_aimMode);
    iniPutI("aim_hide_crosshair", g_aimHideCross ? 1 : 0);
    iniPutF("cockpit_forward_m", g_cabFwd);
    for (int i = 0; i < g_vehicles.count(); i++) iniPutF((std::string("cockpit_forward_") + vehId(i) + "_m").c_str(), g_cabFwdVeh[i]);
    iniPutI("dual_eye", g_dualSetting ? 1 : 0);
    iniPutI("cursor_mode", g_cursorMode);
    iniPutF("cursor_hide_s", g_cursorHide);
    iniPutI("mirror", g_mirror);
    iniPutF("ui_width_m", g_uiWidth);
    iniPutF("ui_distance_m", g_uiDist);
    iniPutF("menu_offset_x", g_menuX);
    iniPutF("menu_offset_y", g_menuY);
    iniPutI("music_opacity_pct", g_musAlpha);
    iniPutF("world_scale", g_xrScale);
    iniPutI("force_immediate", g_forceImmediate ? 1 : 0);
}
static void loadSimFfb() {  // v0.10.3: also on a change of vrprobe.ini while the game runs (flat edition: the launcher is the menu)
    g_simOn = iniF("simhub_on", 0.0f) != 0.0f;
    g_ffbOn = iniF("ffb_on", 0.0f) != 0.0f;
    g_ffbGain = (int)clampf(iniF("ffb_strength_pct", 70.0f), 0.0f, 200.0f);
    g_ffbSpring = (int)clampf(iniF("ffb_spring_pct", 100.0f), 0.0f, 200.0f);
    g_ffbFx = (int)clampf(iniF("ffb_effects_pct", 100.0f), 0.0f, 200.0f);
    g_ffbInvert = iniF("ffb_invert", 0.0f) != 0.0f;
    g_ffbStickPct = (int)clampf(iniF("ffb_stick_strength_pct", g_ffbGain * clampf(iniF("ffb_stick_pct", 100.0f), 0.0f, 300.0f) * 0.01f), 0.0f, 200.0f);  // first time: same feel as before
    g_ffbToolPct = (int)clampf(iniF("ffb_tool_pct", 100.0f), 0.0f, 300.0f);
    g_ffbDbgMode = (int)clampf(iniF("ffb_debug_overlay", 0.0f), 0.0f, 3.0f);
    g_ffbTp = iniF("ffb_third_person", 1.0f) != 0.0f;
    for (int i = 0; i < FX_N; i++) {  // first time: from the older group settings
        const float d = i <= FX_DAMPER ? (float)g_ffbSpring : (i <= FX_RUMBLE ? (float)g_ffbFx : (float)g_ffbToolPct);
        g_fx[0][i] = (int)clampf(iniF(kFxKey[i], d), 0.0f, 300.0f);
        const std::string k = std::string("ffb_stick_") + (kFxKey[i] + 4);  // ffb_stick_fx_..._pct; first time: same as the shared value before v0.9.70
        g_fx[1][i] = (int)clampf(iniF(k.c_str(), (float)g_fx[0][i]), 0.0f, 300.0f);
    }
    GetPrivateProfileStringA("vr", "ffb_wheel", "", g_ffbWheel, sizeof g_ffbWheel, iniPath().c_str());
    GetPrivateProfileStringA("vr", "ffb_stick", "", g_ffbStick, sizeof g_ffbStick, iniPath().c_str());
    g_simPort = (int)clampf(iniF("simhub_port", 30777.0f), 1024.0f, 65535.0f);
    g_simSmoothMs = clampf(iniF("simhub_smooth_ms", 100.0f), 20.0f, 500.0f);
    g_simRampS = clampf(iniF("simhub_ramp_s", 0.8f), 0.1f, 3.0f);
    iniVehicles();
    g_vehSel = (int)clampf(iniF("simhub_vehicle", 0.0f), 0.0f, (float)g_vehicles.count());
    g_simStrength = (int)clampf(iniF("simhub_strength_pct", 100.0f), 0.0f, 200.0f);
    g_simTiltMax = (int)clampf(iniF("simhub_tilt_max_deg", 60.0f), 10.0f, 90.0f);
}
static int musAlign(const std::vector<float> &sv, const std::vector<float> &cu, float T[3]);
// One vehicle's parking camera from its ini text. False: not usable.
static bool rcParseCab(const char *b, bool oldFlip, RcCab &q) {
    RcSet &r = q.s;
    int placed = 0;
    if (sscanf(b, "%f,%f,%f,%f,%f,%f,%f,%f,%f,%f,%f,%f,%d,%d,%f,%f,%f,%f,%f,%f,%f,%d", &r.back, &r.side, &r.up, &r.pitch, &r.yaw, &r.fov, &r.bright, &r.gamma, &r.contrast, &r.sat, &r.W, &r.H,
               &r.flip, &placed, &q.spot.A[0], &q.spot.A[1], &q.spot.A[2], &q.spot.Q[0], &q.spot.Q[1], &q.spot.Q[2], &q.spot.Q[3], &r.on) < 21) return false;  // the last value came with v1.1.6-test8; without it: on
    q.placed = placed != 0;
    if (oldFlip) r.flip = 1;
    rcClamp(r);
    for (const char *c = strchr(b, ';'); c; c = strchr(c + 1, ';')) {
        float x, y, z;
        if (sscanf(c + 1, "%f,%f,%f", &x, &y, &z) == 3) { q.spot.pts.push_back(x); q.spot.pts.push_back(y); q.spot.pts.push_back(z); }
    }
    return q.spot.pts.size() >= 18;
}
static int rcSameCab(const RcCab &q, const std::vector<RcCab> &in) {  // which of them is the same cab (by its parts), -1: none
    for (size_t i = 0; i < in.size(); i++) {
        float T[3];
        const std::vector<float> &p = in[i].spot.pts;
        if (musAlign(p, q.spot.pts, T) >= (std::max)(6, (int)(0.4f * (float)(std::min)(p.size(), q.spot.pts.size()) / 3.0f))) return (int)i;
    }
    return -1;
}
static void loadSettings() {
    {
        char lang[32] = "";
        GetPrivateProfileStringA("vr", "language", "en", lang, sizeof lang, iniPath().c_str());
        wchar_t wd[MAX_PATH] = L"";
        MultiByteToWideChar(CP_ACP, 0, g_dir, -1, wd, MAX_PATH);
        i18n::load(lang, {wd});
        logf("settings: language=%s (%s)", i18n::curCode().c_str(), i18n::wToU8(i18n::curName()).c_str());
    }
    g_keyRecenter = iniKey("recenter_key", VK_F7);
    g_keyPanel = iniKey("panel_key", VK_F4);
    g_keyFp = iniKey("fp_key", VK_OEM_5);
    g_keyMouseBlk = iniKey("mouse_block_key", VK_F1);
    g_keyShot = iniKey("screenshot_key", VK_SNAPSHOT);
    g_keyFlat = iniKey("flat_key", VK_F10);
    for (int m = 0; m < 5; m++) g_keyMus[m] = iniKey(kMusKeyIni[m], g_keyMus[m]);
    g_musSource = iniF("music_source", 0.0f) != 0.0f ? 1 : 0;
    g_musVol = (int)clampf(iniF("music_volume", 60.0f), 0.0f, 100.0f);
    g_musShuffle = iniF("music_shuffle", 0.0f) != 0.0f;
    g_musPopup = iniF("music_popup", 1.0f) != 0.0f;
    g_musPopupS = (int)clampf(iniF("music_popup_s", 5.0f), 1.0f, 30.0f);
    g_musAutoplay = iniF("music_autoplay", 0.0f) != 0.0f;
    g_musLastFile = (int)iniF("music_last_file", -1.0f);
    g_musLastStation = (int)clampf(iniF("music_last_station", 0.0f), 0.0f, 9999.0f);
    g_musCab = (int)clampf(iniF("music_cab_mode", 2.0f), 0.0f, 2.0f);
    g_musCabW = clampf(iniF("music_cab_width_cm", 20.0f), 8.0f, 60.0f) / 100.0f;
    g_musAsp = clampf(iniF("music_height_pct", 31.0f), 12.0f, 120.0f) / 100.0f;
    g_musPlaceD = clampf(iniF("music_cab_place_cm", 60.0f), 25.0f, 150.0f) / 100.0f;
    g_musSpots.clear();
    for (int i = 0; i < 32; i++) {  // music_cab_N = spot x,y,z, rotation x,y,z,w[, width m] ; part x,y,z ; part x,y,z ...
        char k[32];
        static char b[8192];
        snprintf(k, sizeof k, "music_cab_%d", i + 1);
        GetPrivateProfileStringA("vr", k, "", b, sizeof b, iniPath().c_str());
        MusSpot sp;
        const int nv = sscanf(b, "%f,%f,%f,%f,%f,%f,%f,%f,%f", &sp.A[0], &sp.A[1], &sp.A[2], &sp.Q[0], &sp.Q[1], &sp.Q[2], &sp.Q[3], &sp.W, &sp.H);
        if (nv < 7) continue;
        if (nv < 8 || !(sp.W >= 0.03f && sp.W <= 0.8f)) sp.W = g_musCabW;
        if (nv < 9 || !(sp.H >= 0.005f && sp.H <= 0.8f)) sp.H = sp.W * 196.0f / 640.0f;  // older spots: the card's original shape
        for (char *c = strchr(b, ';'); c; c = strchr(c + 1, ';')) {
            float x, y, z;
            if (sscanf(c + 1, "%f,%f,%f", &x, &y, &z) == 3) { sp.pts.push_back(x); sp.pts.push_back(y); sp.pts.push_back(z); }
        }
        if (sp.pts.size() >= 18) g_musSpots.push_back(sp);
    }
    {   // the folder may have letters outside ASCII: read it with the wide API
        wchar_t ip[MAX_PATH], b[1024];
        MultiByteToWideChar(CP_ACP, 0, iniPath().c_str(), -1, ip, MAX_PATH);
        GetPrivateProfileStringW(L"vr", L"music_folder", L"", b, 1024, ip);
        g_musFolder = b;
    }
    { const int pct = (int)iniF("screenshot_size_pct", 50.0f); g_shotDiv = pct >= 100 ? 1 : (pct >= 50 ? 2 : 4); }
    for (int a = 0; a < kBindN; a++) {
        bindReset(a);
        char k[40], b[96];
        snprintf(k, sizeof k, "bind%d_dev", a);
        GetPrivateProfileStringA("vr", k, "", b, sizeof b, iniPath().c_str());
        snprintf(g_bind[a].dev, sizeof g_bind[a].dev, "%s", b);
        snprintf(k, sizeof k, "bind%d_btn", a);
        GetPrivateProfileStringA("vr", k, "", b, sizeof b, iniPath().c_str());
        int v[3] = {-1, -1, -1};
        if (sscanf(b, "%d,%d,%d", &v[0], &v[1], &v[2]) >= 1 && g_bind[a].dev[0]) {
            for (int j = 0; j < 3; j++) if (v[j] >= 0 && v[j] < 256) g_bind[a].btn[g_bind[a].nb++] = v[j];
        }
        snprintf(k, sizeof k, "bind%d_axis", a);
        GetPrivateProfileStringA("vr", k, "", b, sizeof b, iniPath().c_str());
        int ax = -1, dir = 0, rest = 0;
        if (sscanf(b, "%d,%d,%d", &ax, &dir, &rest) == 3 && ax >= 0 && ax < 16 && (dir == 1 || dir == -1) && g_bind[a].dev[0]) { g_bind[a].ax = ax + 1; g_bind[a].axDir = dir; g_bind[a].axRest = rest; }
        if (g_bind[a].nb == 0 && g_bind[a].ax == 0) g_bind[a].dev[0] = 0;
        snprintf(k, sizeof k, "bind%d_hold_s", a);
        g_bind[a].hold = clampf(iniF(k, g_bind[a].nb ? 0.0f : (a < 2 ? 2.0f : 0.0f)), 0.0f, 10.0f);
    }
    g_couple = iniF("couple_head", 1.0f) != 0.0f;
    g_autoRecenter = iniF("auto_recenter", 1.0f) != 0.0f;
    g_arSecs = clampf(iniF("auto_recenter_s", 8.0f), 1.0f, 30.0f);
    {   // sensitivities: older versions saved them rounded to 3 decimals (0.0024 -> 0.002), which made the view jump; those are discarded
        auto okK = [](float k) {
            if (k == 0.0f || std::fabs(k) < 0.0003f || std::fabs(k) > 0.02f) return 0.0f;
            const float m = k * 1000.0f;
            return std::fabs(m - std::round(m)) < 2e-3f ? 0.0f : k;
        };
        auto ratioOk = [](float ky, float kp) { return ky != 0.0f && kp != 0.0f && std::fabs(kp) / std::fabs(ky) > 0.7f && std::fabs(kp) / std::fabs(ky) < 1.4f; };
        g_kY = okK(iniF("couple_k_yaw", 0.0f));
        g_kP = okK(iniF("couple_k_pitch", 0.0f));
        if (!ratioOk(g_kY, g_kP)) g_kY = g_kP = 0.0f;
        memset(g_modeK, 0, sizeof g_modeK);
        if (g_kY == 0.0f || g_kP == 0.0f) {
            if (iniF("couple_k_yaw", 0.0f) != 0.0f) logf("settings: saved mouse sensitivity was rounded (old version) -> will recalibrate");
            g_kY = g_kP = 0.0f;
        } else {
            for (int m = 0; m < 3; m++) {
                char n[48];
                snprintf(n, sizeof n, "couple_k%d_yaw", m);
                const float ky = okK(iniF(n, 0.0f));
                snprintf(n, sizeof n, "couple_k%d_pitch", m);
                const float kp = okK(iniF(n, 0.0f));
                if (ratioOk(ky, kp)) { g_modeK[m][0] = ky; g_modeK[m][1] = kp; }
            }
        }
        g_cplLag = clampf(iniF("couple_delay_frames", 2.0f), 0.0f, 8.0f);
        g_loadScr = iniF("loading_screen", 1.0f) != 0.0f;
        g_cplAxes = iniF("couple_axes", 1.0f) >= 0.5f ? 1 : 0;
        g_rotLock = iniF("cab_rot_lock", 1.0f) != 0.0f;
    }
    g_fpUp = clampf(iniF("fp_head_m", 1.8f), -2.0f, 3.0f);
    loadSimFfb();
    g_cockpitMouseLock = iniF("cockpit_mouse_lock", 1.0f) != 0.0f;
    if (iniF("settings_rev", 0.0f) < 95.0f) g_cockpitMouseLock = true;  // v1.0.18: cockpit mouse lock on by default (one-time)
    if (g_cockpitMouseLock) g_mouseBlock = true;
    g_diagJoy = iniF("diag_joy", 0.0f) != 0.0f;  // v1.0.32: off by default (was on)
    g_vigMode = (int)clampf(iniF("vignette_mode", 0.0f), 0.0f, 2.0f);
    g_vigPct = (int)clampf(iniF("vignette_pct", 50.0f), 10.0f, 300.0f);
    g_vigDeg = (int)clampf(iniF("vignette_turn_deg", 8.0f), 0.0f, 360.0f);
    g_msSmoothMs = (int)clampf(iniF("mouse_smooth_ms", 0.0f), 0.0f, 100.0f);
    g_tpTrack = false;  // third person motion tracking is switched off for good (values are held in third person)
    g_fpFwd = clampf(iniF("fp_forward_m", 0.0f), -2.0f, 2.0f);
    g_fpSmooth = clampf(iniF("fp_smooth_s", 0.25f), 0.0f, cabmotion::kWalkMost);
    g_fpTurn = clampf(iniF("fp_turn_smooth_s", 0.05f), 0.0f, cabmotion::kTurnMost);
    g_rideOn = iniF("ride_first_person", 1.0f) != 0.0f;
    g_rideUp = clampf(iniF("ride_eye_up_m", 1.30f), -1.0f, 3.0f);
    g_rideFwd = clampf(iniF("ride_eye_forward_m", 0.0f), -2.0f, 2.0f);
    g_rideSmooth = clampf(iniF("ride_height_smooth_s", 0.0f), 0.0f, 0.5f);
    g_fpPitch = clampf(iniF("fp_pitch_deg", 0.0f), -45.0f, 45.0f);
    g_diag = iniF("diagnostics", 1.0f) != 0.0f;
    g_fpHideR = clampf(iniF("fp_hide_radius_m", 0.5f), 0.1f, 3.0f);
    g_pitchOff = clampf(iniF("pitch_offset_deg", 0.0f), -60.0f, 60.0f);
    g_cabLevel = iniF("cab_level_view", 1.0f) != 0.0f;
    g_cabSway = (int)clampf(iniF("cab_sway_pct", 0.0f), 0.0f, 200.0f);
    g_cabHorizon = (int)clampf(iniF("cab_horizon_pct", 0.0f), 0.0f, 100.0f);
    g_rollOff = clampf(iniF("roll_offset_deg", 0.0f), -15.0f, 15.0f);
    g_perfHud = iniF("perf_overlay", 0.0f) != 0.0f;
    g_gameClock = iniF("game_clock_steady", 1.0f) != 0.0f;
    g_vehRecenter = iniF("recenter_on_vehicle", 0.0f) != 0.0f;
    g_heightOff = clampf(iniF("height_offset_m", 0.0f), -0.5f, 0.5f);
    iniVehicles();
    for (int i = 0; i < g_vehicles.count(); i++) g_cabUpVeh[i] = clampf(iniF((std::string("cockpit_height_") + vehId(i) + "_m").c_str(), 0.0f), -0.5f, 0.5f);
    g_hideDriver = iniF("hide_driver", 0.0f) > 0.5f;
    g_aimMode = (int)clampf(iniF("aim_marker_mode", 1.0f), 0.0f, 2.0f);
    g_hideTabSim = iniF("menu_hide_simhub", 0.0f) > 0.5f;
    g_hideTabFfb = iniF("menu_hide_ffb", 0.0f) > 0.5f;
    g_aimHideCross = iniF("aim_hide_crosshair", 1.0f) > 0.5f;
    g_cabFwd = clampf(iniF("cockpit_forward_m", 0.0f), -0.5f, 0.5f);
    for (int i = 0; i < g_vehicles.count(); i++) g_cabFwdVeh[i] = clampf(iniF((std::string("cockpit_forward_") + vehId(i) + "_m").c_str(), 0.0f), -0.5f, 0.5f);
    g_dualSetting = iniF("dual_eye", 1.0f) != 0.0f;
    g_cursorMode = (int)clampf(iniF("cursor_mode", 0.0f), 0.0f, 2.0f);
    g_cursorHide = clampf(iniF("cursor_hide_s", 2.5f), 0.3f, 30.0f);
    g_mirror = (int)clampf(iniF("mirror", 1.0f), 0.0f, 2.0f);
    g_uiWidth = clampf(iniF("ui_width_m", 1.8f), 0.5f, 6.0f);
    g_uiDist = clampf(iniF("ui_distance_m", 1.5f), 0.4f, 6.0f);
    g_menuX = clampf(iniF("menu_offset_x", 0.0f), -1.2f, 1.2f);
    g_menuY = clampf(iniF("menu_offset_y", 0.0f), -0.9f, 0.9f);
    g_musAlpha = (int)clampf(iniF("music_opacity_pct", 100.0f), 10.0f, 100.0f);
    g_xrScale = clampf(iniF("world_scale", 1.0f), 0.1f, 10.0f);
    g_holdS = clampf(iniF("gesture_hold_s", 2.0f), 0.5f, 10.0f);
    g_rsPct[0] = (int)clampf(iniF("render_scale_pct", 100.0f), 50.0f, 150.0f) / 5 * 5;
    g_rsPct[1] = (int)clampf(iniF("headset_scale_pct", 100.0f), 50.0f, 150.0f) / 5 * 5;
    g_hmdRes = iniF("headset_resolution", 1.0f) > 0.5f;
    g_scaleApplied = g_hmdRes && !g_flatOnly ? 100 : g_renderScale;  // the headset's size is only known once VR runs (maybeInitXr)
    g_matchFov = iniF("match_headset_fov", 0.0f) > 0.5f;
    g_fovPctH = (int)clampf(iniF("fov_horizontal_pct", 100.0f), 50.0f, 100.0f);
    g_fovPctV = (int)clampf(iniF("fov_vertical_pct", 100.0f), 50.0f, 100.0f);
    vrxr::setFovScale(g_fovPctH / 100.0f, g_fovPctV / 100.0f);
    g_outlinePct = (int)clampf(iniF("outline_width_pct", 100.0f), 50.0f, 300.0f);
    g_rcMode = (int)clampf(iniF("rear_cam", 0.0f), 0.0f, 2.0f);
    {
        const RcSet d;
        g_rcDef.back = iniF("rear_cam_back", d.back); g_rcDef.side = iniF("rear_cam_side", d.side); g_rcDef.up = iniF("rear_cam_up", d.up);
        g_rcDef.pitch = iniF("rear_cam_pitch", d.pitch); g_rcDef.yaw = iniF("rear_cam_yaw", d.yaw); g_rcDef.fov = iniF("rear_cam_fov", d.fov);
        g_rcDef.bright = iniF("rear_cam_brightness", d.bright); g_rcDef.gamma = iniF("rear_cam_gamma", d.gamma);
        g_rcDef.contrast = iniF("rear_cam_contrast", d.contrast); g_rcDef.sat = iniF("rear_cam_saturation", d.sat);
        g_rcDef.W = iniF("rear_cam_width_m", d.W); g_rcDef.H = iniF("rear_cam_height_m", d.H); g_rcDef.flip = (int)iniF("rear_cam_flip", (float)d.flip);
        g_rcDef.on = iniF("rear_cam_in_vehicle", 1.0f) != 0.0f;
        const bool oldFlip = iniF("rear_cam_flip_v2", 0.0f) < 0.5f;  // from a build where not mirrored was the default: mirror them all once
        if (oldFlip) g_rcDef.flip = 1;
        rcClamp(g_rcDef);
        g_rcPlaceD = clampf(iniF("rear_cam_place_cm", 75.0f), 25.0f, 150.0f) / 100.0f;
        g_rcAnchors.clear();
        for (int i = 0; i < 16; i++) {
            char ak[32], ab[128];
            snprintf(ak, sizeof ak, "rear_cam_anchor_%d", i + 1);
            rearcam::CabAnchor a;
            GetPrivateProfileStringA("vr", ak, "", ab, sizeof ab, iniPath().c_str());
            if (sscanf(ab, "%d,%d,%d,%f,%f,%f", &a.model, &a.count, &a.index, &a.ref[0], &a.ref[1], &a.ref[2]) == 6 && a.index >= 0) g_rcAnchors.push_back(a);
        }
        {   // the hooklift truck: its camera place was set with the lock on a part 1.6 m above the one it usually takes
            bool have = false;
            for (const auto &a : g_rcAnchors) have = have || a.count == 78;
            if (!have) { rearcam::CabAnchor a; a.model = 7; a.count = 78; a.index = 36; a.ref[0] = 0.43f; a.ref[1] = -1.20f; a.ref[2] = -1.55f; g_rcAnchors.push_back(a); }
            have = false;
            for (const auto &a : g_rcAnchors) have = have || a.count == 103;
            if (!have) { rearcam::CabAnchor a; a.model = 7; a.count = 103; a.index = 61; g_rcAnchors.push_back(a); }  // the loader
        }
        g_rcFrames.clear();
        for (int i = 0; i < 16; i++) {
            char k[32], b[160];
            snprintf(k, sizeof k, "rear_frame_%d", i + 1);
            GetPrivateProfileStringA("vr", k, "", b, sizeof b, iniPath().c_str());
            rearcam::RearFrame f;
            if (sscanf(b, "%d,%d,%d,%d,%d,%d,%d,%f,%f,%f", &f.model, &f.count, &f.index, &f.run, &f.map[0], &f.map[1], &f.map[2], &f.ref[0], &f.ref[1], &f.ref[2]) == 10 && f.usable()) g_rcFrames.push_back(f);
        }
        {   // the hauler's rear frame
            bool have = false;
            for (const auto &f : g_rcFrames) have = have || f.count == 122;
            if (!have) { rearcam::RearFrame f; f.model = 6; f.count = 122; f.index = 36; f.run = 6; f.map[0] = -1; f.map[1] = 2; f.map[2] = -3; f.ref[0] = 0.0226f; f.ref[1] = -1.5491f; f.ref[2] = 1.1319f; g_rcFrames.push_back(f); }
        }
        g_rcCabs.clear();
        g_rcCabCur = -1;
        g_rcCabNeed = true;
        for (int i = 0; i < 32; i++) {
            char k[32];
            static char b[8192];
            snprintf(k, sizeof k, "rear_cam_cab_%d", i + 1);
            GetPrivateProfileStringA("vr", k, "", b, sizeof b, iniPath().c_str());
            RcCab q;
            if (rcParseCab(b, oldFlip, q)) g_rcCabs.push_back(q);
        }
        for (const char *d : rearcam::kDefaultCabs) {  // the vehicles that come set up, unless you have your own settings for them
            RcCab q;
            if (g_rcCabs.size() < 32 && rcParseCab(d, false, q) && rcSameCab(q, g_rcCabs) < 0) g_rcCabs.push_back(q);
        }
    }
    g_rcWaterOn = iniF("rear_cam_water", 1.0f) != 0.0f;
    g_rcFrameOn = iniF("rear_cam_frame", 1.0f) != 0.0f;
    g_rcStayS = clampf(iniF("rear_cam_stay_s", 3.0f), 0.0f, 60.0f);
    g_rcFadeS = clampf(iniF("rear_cam_fade_s", 3.0f), 0.0f, 10.0f);
    {
        const air::Settings d;
        g_boxSpread = iniF("grade_stick_fix", 1.0f) > 0.5f;
        g_air.graphics = iniF("graphics_improvements", 0.0f) > 0.5f;
        g_air.clouds = iniF("air_clouds", 1.0f) > 0.5f;
        g_air.cloudAmount = clampf(iniF("air_cloud_amount", d.cloudAmount), -50.0f, 50.0f);
        g_air.cloudThick = clampf(iniF("air_cloud_thickness_m", d.cloudThick), 50.0f, 400.0f);
        g_air.cloudContrast = clampf(iniF("air_cloud_contrast", d.cloudContrast), 0.0f, 2.0f);
        g_air.water = iniF("water_reflections", 1.0f) > 0.5f;
        g_air.mirror = clampf(iniF("water_reflectivity", d.mirror), 0.0f, 1.0f);
        g_air.ripples = clampf(iniF("water_ripples", d.ripples), 0.0f, 1.0f);
        g_air.murk = clampf(iniF("water_murkiness", d.murk), 0.0f, 1.0f);
        g_air.rain = clampf(iniF("water_rain", d.rain), 0.0f, 1.0f);
        g_rain.most = clampf(iniF("rain_most_drops", 1500.0f), 1500.0f, 2000000.0f);
        g_air.quality = (int)clampf(iniF("air_quality", (float)d.quality), 0.0f, 2.0f);
        g_air.shore = clampf(iniF("look_wet_shores", d.shore), 0.0f, 1.0f);
        g_air.detail = clampf(iniF("look_ground_detail", d.detail), 0.0f, 1.0f);
        g_air.shine = clampf(iniF("look_shine", d.shine), 0.0f, 1.0f);
        g_air.leaf = clampf(iniF("look_leaf_light", d.leaf), 0.0f, 1.0f);
        g_air.patches = clampf(iniF("look_plant_patches", d.patches), 0.0f, 1.0f);
        g_air.cloudShadow = clampf(iniF("air_cloud_shadows", d.cloudShadow), 0.0f, 1.0f);
        g_air.cloudLayers = (int)clampf(iniF("air_cloud_layers", (float)d.cloudLayers), 1.0f, 3.0f);
        for (const GfxSwitch &g : kGfx) g_air.turn(g.sw, iniF((std::string(g.key) + "_on").c_str(), g.sw == air::Settings::kLeaf ? 0.0f : 1.0f) > 0.5f);
        g_air.grassTall = clampf(iniF("grass_height", d.grassTall), 0.5f, 2.0f);
        g_air.grassSway = clampf(iniF("grass_sway", d.grassSway), 0.0f, 3.0f);
        g_air.treeSway = clampf(iniF("tree_sway", d.treeSway), 0.0f, 3.0f);
    }
    if (!g_rcRes || g_frame == 0) g_rcRes = ((int)clampf(iniF("rear_cam_resolution", 512.0f), 128.0f, 1024.0f) + 15) / 16 * 16;
    g_camHook = iniF("camera_hook", 1.0f) > 0.5f;
    g_seatStill = iniF("seat_still", 1.0f) > 0.5f;
    g_hudOwn = iniF("hud_own_shape", 1.0f) > 0.5f;
    g_mirHead = iniF("mirrors_follow_head", 1.0f) > 0.5f;
    g_fovMode = (int)clampf(iniF("fov_mode", 0.0f), 0.0f, 2.0f);
    g_fovInner = (int)clampf(iniF("fov_inner_pct", 40.0f), 10.0f, 95.0f);
    g_fovOuter = (int)clampf(iniF("fov_outer_pct", 75.0f), (float)g_fovInner + 5.0f, 150.0f);
    g_fovStrength = (int)clampf(iniF("fov_strength", 1.0f), 0.0f, 2.0f);
    g_fovDebug = (int)clampf(iniF("fov_debug", 0.0f), 0.0f, 1.0f);
    g_fovX = (int)clampf(iniF("fov_x_pct", 0.0f), -40.0f, 40.0f);
    g_fovY = (int)clampf(iniF("fov_y_pct", 0.0f), -40.0f, 40.0f);

    if (iniF("settings_rev", 0.0f) < 93.0f) g_simOn = false;  // v0.8.8: SimHub output is experimental and off by default (one-time)
    if (iniF("settings_rev", 0.0f) < 91.0f && g_keyRecenter == VK_F8) g_keyRecenter = VK_F7;  // v0.8.15: recenter default is F7 again (one-time)
    if (iniF("settings_rev", 0.0f) < 90.0f) {  // v0.8.14: recenter key F7 -> F8, countdown 5 s -> 8 s (only if still at the old defaults)
        if (g_keyRecenter == VK_F7) g_keyRecenter = VK_F8;
        if (g_arSecs == 5.0f) g_arSecs = 8.0f;
    }
    if (iniF("settings_rev", 0.0f) < 89.0f) g_couple = true;  // v0.8.11: head coupling on by default (one-time)
    if (iniF("settings_rev", 0.0f) < 88.0f) {  // v8.8 defaults: world scale 1.0, head coupling horizontal only
        g_xrScale = 1.0f;
        g_cplAxes = 1;
    }
    g_forceImmediate = iniF("force_immediate", 1.0f) != 0.0f;
    saveSettings();  // writes defaults for anything missing, so every key is visible in the file
}

static void quatToMat(const float q[4], float m[9]) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y - z * w);     m[2] = 2 * (x * z + y * w);
    m[3] = 2 * (x * y + z * w);     m[4] = 1 - 2 * (x * x + z * z); m[5] = 2 * (y * z - x * w);
    m[6] = 2 * (x * z - y * w);     m[7] = 2 * (y * z + x * w);     m[8] = 1 - 2 * (x * x + y * y);
}
static void quatMul(const float a[4], const float b[4], float o[4]) {
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
static void quatNormalize(float q[4]) {
    const float l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (l > 1e-6f) for (int i = 0; i < 4; i++) q[i] /= l; else { q[0] = q[1] = q[2] = 0; q[3] = 1; }
}

// ---- cockpit camera lock helpers (3x3 row-major matrices)
static void m3mul(const float *a, const float *b, float *o) {
    float t[9];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) t[i * 3 + j] = a[i * 3 + 0] * b[0 * 3 + j] + a[i * 3 + 1] * b[1 * 3 + j] + a[i * 3 + 2] * b[2 * 3 + j];
    memcpy(o, t, sizeof t);
}
static void m3tr(const float *a, float *o) {
    float t[9];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) t[i * 3 + j] = a[j * 3 + i];
    memcpy(o, t, sizeof t);
}
static void matToQuat(const float m[9], float q[4]) {
    const float tr = m[0] + m[4] + m[8];
    if (tr > 0.0f) {
        const float s = std::sqrt(tr + 1.0f) * 2.0f;
        q[3] = 0.25f * s; q[0] = (m[7] - m[5]) / s; q[1] = (m[2] - m[6]) / s; q[2] = (m[3] - m[1]) / s;
    } else if (m[0] > m[4] && m[0] > m[8]) {
        const float s = std::sqrt(1.0f + m[0] - m[4] - m[8]) * 2.0f;
        q[3] = (m[7] - m[5]) / s; q[0] = 0.25f * s; q[1] = (m[1] + m[3]) / s; q[2] = (m[2] + m[6]) / s;
    } else if (m[4] > m[8]) {
        const float s = std::sqrt(1.0f + m[4] - m[0] - m[8]) * 2.0f;
        q[3] = (m[2] - m[6]) / s; q[0] = (m[1] + m[3]) / s; q[1] = 0.25f * s; q[2] = (m[5] + m[7]) / s;
    } else {
        const float s = std::sqrt(1.0f + m[8] - m[0] - m[4]) * 2.0f;
        q[3] = (m[3] - m[1]) / s; q[0] = (m[2] + m[6]) / s; q[1] = (m[5] + m[7]) / s; q[2] = 0.25f * s;
    }
    quatNormalize(q);
}
static float matAngle(const float *a, const float *b) {  // angle of the rotation between two orientations
    float tr = 0.0f;
    for (int i = 0; i < 9; i++) tr += a[i] * b[i];
    return std::acos(clampf((tr - 1.0f) * 0.5f, -1.0f, 1.0f));
}
// Eye-0 scene draw (240-byte block): keep it as a lock reference candidate when its Model looks like a rigid, uniformly scaled part near the camera.
static unsigned g_labAniso = 0;  // candidates with per-axis scale (this frame)
static void labSample(const float *f) {
    const bool tp = g_inVeh && g_cplMode == 0;  // vehicle, third person
    if (!tp && (g_labN >= kLabMax || !g_inVeh)) return;
    if (tp && g_tpN >= 320 && g_labN >= kLabMax) return;
    const float c0[3] = {f[16], f[17], f[18]}, c1[3] = {f[20], f[21], f[22]}, c2[3] = {f[24], f[25], f[26]}, t[3] = {f[28], f[29], f[30]};
    const float l0 = std::sqrt(c0[0] * c0[0] + c0[1] * c0[1] + c0[2] * c0[2]), l1 = std::sqrt(c1[0] * c1[0] + c1[1] * c1[1] + c1[2] * c1[2]),
                l2 = std::sqrt(c2[0] * c2[0] + c2[1] * c2[1] + c2[2] * c2[2]);
    // Parts may be scaled differently per axis (the full game builds machines from stretched boxes: an excavator's cab parts
    // never passed the old "same scale on all axes" test, so the lock only ever saw the undercarriage). Rigid = orthogonal axes.
    if (l0 < 0.01f || l0 > 20.0f || l1 < 0.01f || l1 > 20.0f || l2 < 0.01f || l2 > 20.0f) return;
    const float d01 = (c0[0] * c1[0] + c0[1] * c1[1] + c0[2] * c1[2]) / (l0 * l1), d02 = (c0[0] * c2[0] + c0[1] * c2[1] + c0[2] * c2[2]) / (l0 * l2),
                d12 = (c1[0] * c2[0] + c1[1] * c2[1] + c1[2] * c2[2]) / (l1 * l2);
    if (std::fabs(d01) > 0.03f || std::fabs(d02) > 0.03f || std::fabs(d12) > 0.03f) return;
    if (std::fabs(l1 - l0) > 0.03f * l0 || std::fabs(l2 - l0) > 0.03f * l0) g_labAniso++;
    const float cx = c0[1] * c1[2] - c0[2] * c1[1], cy = c0[2] * c1[0] - c0[0] * c1[2], cz = c0[0] * c1[1] - c0[1] * c1[0];
    if (cx * c2[0] + cy * c2[1] + cz * c2[2] <= 0.0f) return;  // mirrored
    const float dist = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
    if (tp) {
        if (dist >= 1.5f && dist <= 25.0f && g_tpN < 320) {
            LabCand &q = g_tpC[g_tpN++];
            for (int j = 0; j < 3; j++) { q.R[0 + j * 3] = c0[j] / l0; q.R[1 + j * 3] = c1[j] / l1; q.R[2 + j * 3] = c2[j] / l2; q.t[j] = t[j]; }
            q.l = l0;
        }
        if (g_labN >= kLabMax) return;
    }
    if (dist < 0.15f || dist > 3.0f) return;
    LabCand &c = g_labC[g_labN++];
    for (int j = 0; j < 3; j++) { c.R[0 + j * 3] = c0[j] / l0; c.R[1 + j * 3] = c1[j] / l1; c.R[2 + j * 3] = c2[j] / l2; c.t[j] = t[j]; }  // columns = part axes in world
    c.l = l0;
    c.buf = g_labBuf; c.row = g_labRow;
}
// Once per frame, before the new camera: pick / track the reference part from last frame's candidates, update the slow camera-in-part-frame
// average, and predict the part's pose for the frame about to be rendered.
static void lockWhy(int w) {  // log why the cockpit lock is (not) acting whenever that changes
    static int last = -1;
    if (w == last) return;
    last = w;
    static const char *txt[] = {"off (lock set to 0 %)", "off (not in a vehicle)", "searching for the cab reference part", "reference part found, locking in", "ACTIVE"};
    logf("cab lock: %s (frame %llu)", txt[w], (unsigned long long)g_frame);
}
// Third person vehicle motion: match the rigid draws of this frame with the previous frame's (same size and orientation, nearby in world
// coordinates = camera position + camera-relative offset). Scenery does not move in world space, the vehicle's parts all move by the same
// displacement; the camera orbit cannot influence that. The displacement of the moving cluster is integrated into g_tpPos.
struct TpPrev { float R[9], w[3], l; };
static TpPrev g_tpPrev[320];
static int g_tpPrevN = 0, g_tpRun = 0;
static bool g_tpPrevOk = false;
static float g_tpPos[3] = {0, 0, 0};
static float g_tpUp[3] = {0, 1, 0};   // the vehicle's up axis in world coordinates (level at the start of the tracking, then turned by the parts' rotation)
static void tpTrack(int n) {
    if (!(g_inVeh && g_cplMode == 0)) { g_tpPrevOk = false; g_tpRun = 0; return; }
    static TpPrev cur[320];
    for (int i = 0; i < n; i++) {
        memcpy(cur[i].R, g_tpC[i].R, sizeof cur[i].R);
        for (int k = 0; k < 3; k++) cur[i].w[k] = g_fpCam[k] + g_tpC[i].t[k];
        cur[i].l = g_tpC[i].l;
    }
    float D[3] = {0, 0, 0};
    int nm = 0, ni = 0;
    if (g_tpPrevOk) {
        static float dv[320][3], dvR[320][9];
        for (int i = 0; i < n; i++) {
            int best = -1;
            float bd = 0.6f;
            for (int j = 0; j < g_tpPrevN; j++) {
                if (std::fabs(cur[i].l - g_tpPrev[j].l) > 0.005f * cur[i].l) continue;
                const float dx = cur[i].w[0] - g_tpPrev[j].w[0], dy = cur[i].w[1] - g_tpPrev[j].w[1], dz = cur[i].w[2] - g_tpPrev[j].w[2];
                const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (d < bd && matAngle(cur[i].R, g_tpPrev[j].R) < 0.1f) { bd = d; best = j; }
            }
            if (best < 0) continue;
            const float v0 = cur[i].w[0] - g_tpPrev[best].w[0], v1 = cur[i].w[1] - g_tpPrev[best].w[1], v2 = cur[i].w[2] - g_tpPrev[best].w[2];
            if (std::sqrt(v0 * v0 + v1 * v1 + v2 * v2) < 0.004f) continue;  // static: scenery
            dv[nm][0] = v0; dv[nm][1] = v1; dv[nm][2] = v2;
            { float Rt[9]; m3tr(g_tpPrev[best].R, Rt); m3mul(cur[i].R, Rt, dvR[nm]); }  // rotation of the part since the last frame (world)
            nm++;
        }
        if (nm >= 3) {
            float med[3];
            for (int k = 0; k < 3; k++) {
                std::vector<float> c(nm);
                for (int i = 0; i < nm; i++) c[i] = dv[i][k];
                std::nth_element(c.begin(), c.begin() + nm / 2, c.end());
                med[k] = c[nm / 2];
            }
            const float tol = std::fmax(0.02f, 0.35f * std::sqrt(med[0] * med[0] + med[1] * med[1] + med[2] * med[2]));
            float sum[3] = {0, 0, 0}, rs[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};
            for (int i = 0; i < nm; i++) {
                const float a = dv[i][0] - med[0], b = dv[i][1] - med[1], c = dv[i][2] - med[2];
                if (std::sqrt(a * a + b * b + c * c) < tol) { ni++; sum[0] += dv[i][0]; sum[1] += dv[i][1]; sum[2] += dv[i][2]; for (int k = 0; k < 9; k++) rs[k] += dvR[i][k]; }
            }
            if (ni >= 3) {
                for (int k = 0; k < 3; k++) D[k] = sum[k] / (float)ni;
                // mean rotation (orthonormalised) turns the vehicle's up axis
                float c0[3] = {rs[0], rs[3], rs[6]}, c1[3] = {rs[1], rs[4], rs[7]};
                float l0 = std::sqrt(c0[0] * c0[0] + c0[1] * c0[1] + c0[2] * c0[2]);
                if (l0 > 1e-3f) {
                    for (int k = 0; k < 3; k++) c0[k] /= l0;
                    const float d = c1[0] * c0[0] + c1[1] * c0[1] + c1[2] * c0[2];
                    for (int k = 0; k < 3; k++) c1[k] -= d * c0[k];
                    const float l1 = std::sqrt(c1[0] * c1[0] + c1[1] * c1[1] + c1[2] * c1[2]);
                    if (l1 > 1e-3f) {
                        for (int k = 0; k < 3; k++) c1[k] /= l1;
                        const float c2[3] = {c0[1] * c1[2] - c0[2] * c1[1], c0[2] * c1[0] - c0[0] * c1[2], c0[0] * c1[1] - c0[1] * c1[0]};
                        const float u[3] = {g_tpUp[0], g_tpUp[1], g_tpUp[2]};
                        float nu[3];
                        nu[0] = c0[0] * u[0] + c1[0] * u[1] + c2[0] * u[2];
                        nu[1] = c0[1] * u[0] + c1[1] * u[1] + c2[1] * u[2];
                        nu[2] = c0[2] * u[0] + c1[2] * u[1] + c2[2] * u[2];
                        for (int k = 0; k < 3; k++) g_tpUp[k] = nu[k];
                    }
                }
            }
        }
    }
    if (g_tpRun == 0) { for (int k = 0; k < 3; k++) g_tpPos[k] = g_fpCam[k]; g_tpUp[0] = 0.0f; g_tpUp[1] = 1.0f; g_tpUp[2] = 0.0f; }
    {   // slow pull back toward level (rotation drift, and a start on a slope): about 40 s
        g_tpUp[1] += 0.00028f * (1.0f - g_tpUp[1]); g_tpUp[0] -= 0.00028f * g_tpUp[0]; g_tpUp[2] -= 0.00028f * g_tpUp[2];
        const float ul = std::sqrt(g_tpUp[0] * g_tpUp[0] + g_tpUp[1] * g_tpUp[1] + g_tpUp[2] * g_tpUp[2]);
        if (ul > 1e-3f) for (int k = 0; k < 3; k++) g_tpUp[k] /= ul;
    }
    for (int k = 0; k < 3; k++) g_tpPos[k] += D[k];
    g_tpRun++;
    memcpy(g_tpPrev, cur, sizeof(TpPrev) * (size_t)n);
    g_tpPrevN = n;
    g_tpPrevOk = n >= 3;
    if ((g_frame % 240) == 0)
        logf("third person tracking: %d rigid draws, %d moving, %d agree, displacement %.3f m/frame", n, nm, ni, std::sqrt(D[0] * D[0] + D[1] * D[1] + D[2] * D[2]));
}
// Third person logging (experiment): group the rigid draws by orientation and report which group could be the vehicle body.
static void tpAnalyse() {
    const int n = g_tpN;
    g_tpN = 0;
    g_tpBodyN = 0;
    g_tpBodyDist = 0.0f;
    tpTrack(n);
    if (!(g_inVeh && g_cplMode == 0) || n < 3) return;
    int cnt[320], used[320];
    float dist[320];
    for (int i = 0; i < n; i++) {
        cnt[i] = 0;
        used[i] = 0;
        dist[i] = std::sqrt(g_tpC[i].t[0] * g_tpC[i].t[0] + g_tpC[i].t[1] * g_tpC[i].t[1] + g_tpC[i].t[2] * g_tpC[i].t[2]);
        for (int j = 0; j < n; j++) {
            float tr = 0.0f;
            for (int k = 0; k < 9; k++) tr += g_tpC[i].R[k] * g_tpC[j].R[k];
            if (tr > 2.9985f) cnt[i]++;  // within ~1.5 degrees
        }
    }
    struct Grp { int n, rep; float dmin, dmax, dsum; bool axis; };
    Grp gr[4];
    int ng = 0;
    for (int pass = 0; pass < 4; pass++) {
        int best = -1;
        for (int i = 0; i < n; i++) if (!used[i] && (best < 0 || cnt[i] > cnt[best])) best = i;
        if (best < 0 || cnt[best] < 3) break;
        Grp &g = gr[ng++];
        g.n = 0; g.rep = best; g.dmin = 1e9f; g.dmax = 0.0f; g.dsum = 0.0f;
        for (int j = 0; j < n; j++) {
            float tr = 0.0f;
            for (int k = 0; k < 9; k++) tr += g_tpC[best].R[k] * g_tpC[j].R[k];
            if (tr > 2.9985f) { used[j] = 1; g.n++; g.dsum += dist[j]; if (dist[j] < g.dmin) g.dmin = dist[j]; if (dist[j] > g.dmax) g.dmax = dist[j]; }
        }
        const float *R = g_tpC[best].R;
        g.axis = true;
        for (int c = 0; c < 3; c++) {  // every part axis lies along a world axis
            const float a0 = std::fabs(R[0 * 3 + c]), a1 = std::fabs(R[1 * 3 + c]), a2 = std::fabs(R[2 * 3 + c]);
            if (std::fmax(a0, std::fmax(a1, a2)) < 0.995f) g.axis = false;
        }
    }
    const float expect = g_pivR > 2.0f ? g_pivR : g_camF27;  // expected camera-to-vehicle distance: the learned orbit radius when known
    int body = -1;
    for (int k = 0; k < ng; k++) {  // vehicle body candidate: a sizeable group, not axis aligned, whose mean distance is closest to the chase distance
        if (gr[k].n < 4 || gr[k].axis) continue;
        if (body < 0 || std::fabs(gr[k].dsum / gr[k].n - expect) < std::fabs(gr[body].dsum / gr[body].n - expect)) body = k;
    }
    if (body >= 0) { g_tpBodyN = gr[body].n; g_tpBodyDist = gr[body].dsum / gr[body].n; }
    if ((g_frame % 240) == 0) {
        logf("third person parts: %d rigid draws 1.5-25 m, expected distance %.2f m (orbit radius %.2f, chase parameter %.2f), %d groups", n, expect, g_pivR, g_camF27, ng);
        for (int k = 0; k < ng; k++)
            logf("  group %d: %d draws, distance %.2f..%.2f m (mean %.2f), %s%s", k, gr[k].n, gr[k].dmin, gr[k].dmax, gr[k].dsum / gr[k].n,
                 gr[k].axis ? "axis aligned (scenery-like)" : "tilted", k == body ? "  <- vehicle body candidate" : "");
        if (body < 0) logf("  no vehicle body candidate");
    }
}
static void labFrame() {
    tpAnalyse();
    g_cfN = 0;  // set again below from this frame's cab group
    const int n = g_labN;
    g_labN = 0;
    const unsigned nAniso = g_labAniso;
    g_labAniso = 0;
    lockWhy(!g_inVeh ? 1 : (g_lockUse ? 4 : (g_refTrkOk ? 3 : 2)));
    if (!g_inVeh) { g_lockD[0] = g_lockD[1] = g_lockD[2] = 0.0f; g_refTrkOk = false; g_refCnt = 0; g_lockInit = false; g_lockUse = false; return; }
    int pick = -1;
    bool haveCab = false;  // tracking: cab frame found from the member parts (not from a single draw)
    RefPose cab;
    if (g_refTrkOk) {
        // The cab frame is the first reference part's frame. Every part that turns with it is remembered with its fixed offset in that
        // frame, so the cab pose survives when the game stops drawing some parts (it culls what is behind its camera, e.g. when you
        // look 90 degrees to the side). Each visible member gives a guess of the cab origin; the guesses are averaged.
        // Each member also keeps its own orientation in the cab frame (parts can be tilted against each other by a degree or so), so every
        // visible member gives a full cab pose; all of them are averaged. Taking the rotation from one part changed which part that was
        // as the vehicle turned, and the view jumped by the parts' tilt.
        // Not every part that once lined up with the cab is rigid with it (steering wheel, levers, mirrors, suspension), and a plain
        // average jumped by a few tenths of a degree whenever such a part came into or left the set: a hitch in the view. So each visible
        // member gives a cab pose estimate, the largest group of estimates that agree (0.2 deg, 1.2 cm) is taken, and only that group is
        // averaged. Members that keep disagreeing are switched off (kept in the table so they are not learned again).
        struct Est { float q[4], g[3], R[9]; int m, i; };
        static Est est[kLabMax];
        int ne = 0;
        float qref[4];
        matToQuat(g_refTrk.R, qref);
        static bool used[kLabMax];
        for (int i = 0; i < n; i++) {
            used[i] = false;
            const LabCand &c = g_labC[i];
            if (matAngle(c.R, g_refTrk.R) >= 0.1f) continue;
            float be = 1e9f, bg[3] = {0, 0, 0}, bR[9];
            int bm = -1;
            for (int m = 0; m < g_memN; m++) {
                const CabMember &mb = g_mem[m];
                if (std::fabs(c.l - mb.l) >= 0.005f * mb.l) continue;
                float Rmt[9], Rc[9], g[3];
                m3tr(mb.Rm, Rmt);
                m3mul(c.R, Rmt, Rc);  // cab orientation according to this part
                const float ang = matAngle(Rc, g_refTrk.R);
                if (ang >= 0.07f) continue;
                for (int k = 0; k < 3; k++) g[k] = c.t[k] - (Rc[k * 3 + 0] * mb.o[0] + Rc[k * 3 + 1] * mb.o[1] + Rc[k * 3 + 2] * mb.o[2]);
                const float e = std::sqrt((g[0] - g_refTrk.t[0]) * (g[0] - g_refTrk.t[0]) + (g[1] - g_refTrk.t[1]) * (g[1] - g_refTrk.t[1]) + (g[2] - g_refTrk.t[2]) * (g[2] - g_refTrk.t[2])) + 0.2f * ang;
                if (e < be) { be = e; memcpy(bg, g, sizeof bg); memcpy(bR, Rc, sizeof bR); bm = m; }
            }
            if (be < 0.06f && bm >= 0) {
                used[i] = true;  // known part (also when switched off): not learned again
                if (g_mem[bm].off) continue;
                Est &e = est[ne++];
                matToQuat(bR, e.q);
                if (e.q[0] * qref[0] + e.q[1] * qref[1] + e.q[2] * qref[2] + e.q[3] * qref[3] < 0.0f) for (int k = 0; k < 4; k++) e.q[k] = -e.q[k];
                memcpy(e.g, bg, sizeof bg);
                memcpy(e.R, bR, sizeof bR);
                e.m = bm; e.i = i;
            }
        }
        auto agree = [](const Est &x, const Est &y, float ka, float kd) {
            const float d = std::fabs(x.q[0] * y.q[0] + x.q[1] * y.q[1] + x.q[2] * y.q[2] + x.q[3] * y.q[3]);
            const float ang = 2.0f * std::acos(d > 1.0f ? 1.0f : d);
            const float dx = x.g[0] - y.g[0], dy = x.g[1] - y.g[1], dz = x.g[2] - y.g[2];
            return ang < ka && dx * dx + dy * dy + dz * dz < kd * kd;
        };
        // The game camera sits in the cab, so the real cab hardly turns against it from one frame to the next. Wheels spin (several
        // degrees per frame when driving) and agree with each other, so "the largest group" could end up being the wheels. Instead
        // the group is seeded by the estimate that best continues last frame's cab-to-camera relation, and a part that keeps turning
        // against the camera while the head is still is switched off.
        float Rcam[9], Rct[9];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) Rcam[i * 3 + j] = g_simVg[j * 3 + i];  // last frame's game camera, world <- camera (head coupling removed)
        m3tr(Rcam, Rct);
        const bool headStill = std::fabs(g_cplIa[0] - g_rotLockIaPrev) < 0.002f && g_realRecent == 0 && !g_camJump;
        (void)headStill;
        int best = -1, bestN = 0;
        float bestScore = 1e9f;
        static float relE[kLabMax][9];
        for (int i = 0; i < ne; i++) {
            m3mul(Rct, est[i].R, relE[i]);
            const float sc = matAngle(relE[i], g_lockRrel);
            if (sc < bestScore) { bestScore = sc; best = i; }
        }
        if (best >= 0 && bestScore > 0.05f) {  // nothing continues the cab (3 deg): fall back to the largest agreeing group
            best = -1;
            for (int i = 0; i < ne; i++) {
                int c = 0;
                for (int j = 0; j < ne; j++) if (agree(est[i], est[j], 0.0035f, 0.012f)) c++;
                if (c > bestN) { bestN = c; best = i; }
            }
        }
        // Articulated vehicles (the wheel loader) bend in the middle when steering: parts that lined up at lock-in split into a front
        // and a rear group that turn against each other, and the larger one (front frame, boom, bucket) is not the one the driver sits
        // in. The cab surrounds the eye, so each group is weighted by how close its parts are to the camera; another group takes over
        // only when it clearly outweighs the current one.
        // How fast the game camera's POSITION moves in the cab frame each part gives (smoothed over ~10 frames). The game smooths its
        // cockpit camera's rotation (in the wheel loader it turned at a third to a half of the cab's rate, between the two frame
        // halves), but the eye point stays put in the real cab (within 3 cm while the loader bent at 33 deg/s), while in the other
        // half of an articulated vehicle it swings sideways (60 cm in 1.5 s).
        for (int j = 0; j < ne; j++) {
            CabMember &mb = g_mem[est[j].m];
            const float *R = est[j].R, *g = est[j].g;
            const float pc[3] = {-(R[0] * g[0] + R[3] * g[1] + R[6] * g[2]), -(R[1] * g[0] + R[4] * g[1] + R[7] * g[2]), -(R[2] * g[0] + R[5] * g[1] + R[8] * g[2])};
            if (mb.relFrame + 1 == g_frame) {
                const float dx = pc[0] - mb.pc[0], dy = pc[1] - mb.pc[1], dz = pc[2] - mb.pc[2];
                float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (d > 0.05f) d = 0.05f;
                mb.rate = mb.rateN ? 0.9f * mb.rate + 0.1f * d : d;
                if (mb.rateN < 100000) mb.rateN++;
            }
            memcpy(mb.pc, pc, sizeof pc);
            // heading rate of the cab orientation this part gives (rad per frame, smoothed over ~8 frames)
            const float yw = std::atan2(R[6], R[0]);
            if (mb.yawF + 1 == g_frame) {
                float dy = yw - mb.yawP;
                while (dy > 3.14159265f) dy -= 6.2831853f;
                while (dy < -3.14159265f) dy += 6.2831853f;
                mb.yawR = mb.yawN ? 0.88f * mb.yawR + 0.12f * dy : dy;
                if (mb.yawN < 100000) mb.yawN++;
            } else mb.yawN = 0;
            mb.yawP = yw; mb.yawF = g_frame;
        }
        // The same for the game camera (head coupling removed). An excavator's upper body swings on its tracks: the eye point moves
        // ~0.8 m/s against the track parts (1.1 m from the swing axis at 40 deg/s) and about as much against the cab parts (the
        // game smooths the cockpit camera), so eye steadiness cannot tell them apart and the lock stayed on the tracks. During a
        // sustained swing the camera turns with the cab, and the tracks do not turn at all.
        static float camYawP = 0.0f, camYawR = 0.0f;
        static unsigned long long camYawF = 0;
        {
            const float yw = std::atan2(Rcam[6], Rcam[0]);
            if (camYawF + 1 == g_frame) {
                float dy = yw - camYawP;
                while (dy > 3.14159265f) dy -= 6.2831853f;
                while (dy < -3.14159265f) dy += 6.2831853f;
                camYawR = 0.88f * camYawR + 0.12f * dy;
            } else camYawR = 0.0f;
            camYawP = yw; camYawF = g_frame;
        }
        const bool excav = vehEffective() == 4;
        const bool swingCheck = excav && std::fabs(camYawR) > 0.0035f;  // excavator turning > 18 deg/s
        const bool swinging = excav && std::fabs(camYawR) > 0.0015f;    // no part is switched off then (the lock may still be on the tracks)
        // Group choice: the group the game camera's eye point stays put in; among similar ones the heavier (parts close to the eye
        // count more). The last frame's group stays unless the eye point clearly moves less in another one (half, and 0.18 m/s less).
        if (ne > 0) {
            static float wgt[kLabMax], rt[kLabMax];
            static bool prevMost[kLabMax];
            int iPrev = -1, iBest = -1;
            for (int i = 0; i < ne; i++) {
                wgt[i] = 0.0f;
                int na = 0, np = 0, nr = 0;
                float rs = 0.0f;
                for (int j = 0; j < ne; j++) {
                    if (!agree(est[i], est[j], 0.0035f, 0.012f)) continue;
                    const float *t = g_labC[est[j].i].t;
                    wgt[i] += 1.0f / (0.3f + std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]));
                    na++;
                    const CabMember &mb = g_mem[est[j].m];
                    if (mb.inGrp) np++;
                    if (mb.rateN >= 5) { rs += mb.rate; nr++; }
                }
                rt[i] = nr ? rs / nr : 0.05f;  // no rate known yet: never preferred over a group that has one
                prevMost[i] = np * 2 > na;
                if (prevMost[i] && (iPrev < 0 || wgt[i] > wgt[iPrev])) iPrev = i;
                if (iBest < 0 || rt[i] < rt[iBest] - 0.0005f || (std::fabs(rt[i] - rt[iBest]) <= 0.0005f && wgt[i] > wgt[iBest])) iBest = i;
            }
            int pickG = iPrev >= 0 ? iPrev : iBest;
            if (iPrev >= 0 && iBest != iPrev && rt[iBest] < 0.5f * rt[iPrev] && rt[iPrev] - rt[iBest] > 0.002f) pickG = iBest;
            if (swingCheck) {  // excavator swinging: the group that turns with the camera is the cab
                int iTurn = -1;
                float bestMis = 1e9f, curMis = 1e9f;
                for (int i = 0; i < ne; i++) {
                    float ys = 0.0f; int ny = 0;
                    for (int j = 0; j < ne; j++) {
                        if (!agree(est[i], est[j], 0.0035f, 0.012f)) continue;
                        const CabMember &mb = g_mem[est[j].m];
                        if (mb.yawN >= 5) { ys += mb.yawR; ny++; }
                    }
                    if (!ny) continue;
                    const float mis = std::fabs(ys / ny - camYawR);
                    if (i == pickG) curMis = mis;
                    if (mis < bestMis) { bestMis = mis; iTurn = i; }
                }
                if (iTurn >= 0 && iTurn != pickG && bestMis < 0.5f * std::fabs(camYawR) && curMis > 0.7f * std::fabs(camYawR)) {
                    static int nSw = 0;
                    if (nSw++ < 20) logf("cab lock: excavator swinging (%.0f deg/s): now following the parts that turn with the camera", camYawR * 90.0f * 57.2958f);
                    pickG = iTurn;
                }
            }
            if (pickG >= 0) {
                static int nLog = 0;
                if (iPrev >= 0 && pickG != iPrev && nLog++ < 20) {
                    int nm = 0;
                    for (int j = 0; j < ne; j++) if (agree(est[pickG], est[j], 0.0035f, 0.012f)) nm++;
                    logf("cab lock: parts split (articulated vehicle?); now following the %d parts the eye point stays in (it moves %.2f m/s in them, %.2f m/s in the other group)",
                         nm, rt[pickG] * 90.0f, rt[iPrev] * 90.0f);
                }
                best = pickG;
            }
        }
        float sum[3] = {0, 0, 0}, qs[4] = {0, 0, 0, 0};
        int cnt = 0, cntIn = 0;
        g_cfN = 0;
        for (int j = 0; j < ne && best >= 0; j++) if (agree(est[best], est[j], 0.0035f, 0.012f)) cntIn++;
        for (int j = 0; j < ne && best >= 0; j++) {
            const bool in = agree(est[best], est[j], 0.0035f, 0.012f);
            CabMember &mb = g_mem[est[j].m];
            {   // A part that keeps disagreeing with the chosen cab group (steering wheel, lever, the other half of an articulated
                // vehicle) is switched off. Judged against the cab group, not the game camera: the game camera lags the cab while
                // driving, and judged against it the real cab parts were switched off until the lock fell apart.
                if (!swinging) mb.bad = 0.95f * mb.bad + (in ? 0.0f : 0.05f);
                if (mb.seen < 100000) mb.seen++;
                if (mb.seen >= 30 && mb.bad > 0.3f && cntIn >= 4) {
                    mb.off = true;
                    logf("cab lock: a part (scale %.3f, %.2f m from the cab origin) moves against the cab (wheel, lever, other frame half?); no longer used", mb.l,
                         std::sqrt(mb.o[0] * mb.o[0] + mb.o[1] * mb.o[1] + mb.o[2] * mb.o[2]));
                }
            }
            mb.inGrp = in;
            memcpy(mb.rel, relE[j], sizeof mb.rel);
            mb.relFrame = g_frame;
            if (!in) continue;
            {
                const LabCand &lc = g_labC[est[j].i];
                if (lc.buf >= 0 && lc.row >= 0 && g_cfN < 48) g_cfRows[g_cfN++] = {lc.buf, lc.row, est[j].m};
            }
            for (int k = 0; k < 4; k++) qs[k] += est[j].q[k];
            for (int k = 0; k < 3; k++) sum[k] += est[j].g[k];
            cnt++;
        }
        g_cabCnt = cnt;
        if (cnt > 0) {
            haveCab = true;
            pick = est[best].i;
            quatNormalize(qs);
            quatToMat(qs, cab.R);
            for (int k = 0; k < 3; k++) cab.t[k] = sum[k] / (float)cnt;
            cab.l = g_refTrk.l;
            // learn parts that turn with the cab but are not known yet (seen from this frame's cab pose)
            static int ordL[kLabMax];
            for (int i = 0; i < n; i++) ordL[i] = i;
            std::sort(ordL, ordL + n, [](int x, int y) {
                const float *a = g_labC[x].t, *b = g_labC[y].t;
                return a[0] * a[0] + a[1] * a[1] + a[2] * a[2] < b[0] * b[0] + b[1] * b[1] + b[2] * b[2];
            });
            for (int oi = 0; oi < n && g_memN < 48; oi++) {  // nearest first (see lock-in)
                const int i = ordL[oi];
                if (used[i] || matAngle(g_labC[i].R, cab.R) >= 0.026f) continue;
                const LabCand &c = g_labC[i];
                const float d[3] = {c.t[0] - cab.t[0], c.t[1] - cab.t[1], c.t[2] - cab.t[2]};
                CabMember mb;
                for (int k = 0; k < 3; k++) mb.o[k] = cab.R[0 * 3 + k] * d[0] + cab.R[1 * 3 + k] * d[1] + cab.R[2 * 3 + k] * d[2];
                mb.l = c.l;
                { float Rt[9]; m3tr(cab.R, Rt); m3mul(Rt, c.R, mb.Rm); }
                bool dup = false;
                for (int m = 0; m < g_memN && !dup; m++)
                    dup = std::fabs(g_mem[m].l - mb.l) < 0.005f * mb.l && std::fabs(g_mem[m].o[0] - mb.o[0]) + std::fabs(g_mem[m].o[1] - mb.o[1]) + std::fabs(g_mem[m].o[2] - mb.o[2]) < 0.03f;
                if (!dup) g_mem[g_memN++] = mb;
            }
            static int lastLogged = 0;
            if (g_memN != lastLogged && (g_memN % 8) == 0) { lastLogged = g_memN; logf("cab lock: %d cab parts known", g_memN); }
        }
        if (pick < 0 && ++g_refLost > 8) { g_refTrkOk = false; g_refCnt = 0; g_lockInit = false; logf("cab lock: all cab parts lost"); }
    } else {
        // The orientation group that surrounds the eye is the cab: each part counts 1 / (0.3 m + its distance)^2, not 1. Counting
        // parts picked the largest group, which in an excavator is the undercarriage (track frame, rollers, links): unless the
        // upper body happened to face along the tracks at lock-in, no cab part was ever a member and the view followed the tracks.
        int bestCnt = 0, bi = -1;
        float bestW = 0.0f;
        for (int i = 0; i < n; i++) {
            int cnt = 0;
            float w = 0.0f;
            for (int j = 0; j < n; j++)
                if (matAngle(g_labC[i].R, g_labC[j].R) < 0.026f) {
                    cnt++;
                    const float *t = g_labC[j].t;
                    const float q = 0.3f + std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
                    w += 1.0f / (q * q);
                }
            if (cnt >= 5 && w > bestW) { bestW = w; bestCnt = cnt; bi = i; }
        }
        {   // diagnostics: the orientation groups among the near parts (heading, count, nearness, nearest / mean distance)
            static int nDump = 0;
            if (nDump < 6 && n > 0) {
                nDump++;
                static bool done[kLabMax];
                for (int i = 0; i < n; i++) done[i] = false;
                char b[900]; int o = 0, k = 0;
                for (int i = 0; i < n && k < 8; i++) {
                    if (done[i]) continue;
                    int cnt = 0; float w = 0.0f, dmin = 1e9f, dsum = 0.0f;
                    for (int j = 0; j < n; j++)
                        if (!done[j] && matAngle(g_labC[i].R, g_labC[j].R) < 0.026f) {
                            done[j] = true; cnt++;
                            const float *t = g_labC[j].t, d = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
                            w += 1.0f / ((0.3f + d) * (0.3f + d)); dmin = std::fmin(dmin, d); dsum += d;
                        }
                    if (cnt < 2) continue;
                    o += snprintf(b + o, sizeof b - o, " [heading %.0f, %d parts, weight %.1f, %.2f..%.2f m]", std::atan2(g_labC[i].R[6], g_labC[i].R[0]) * 57.2958f, cnt, w,
                                  dmin, dsum / cnt);
                    k++;
                }
                b[o] = 0;
                logf("cab lock: %d near parts (%u scaled per axis), orientation groups:%s", n, nAniso, b);
            }
        }
        if (bi >= 0 && bestCnt >= 5) {  // the dominant orientation among the near rigid parts is the vehicle's; take the member closest to 1 m
            float bd = 1e9f;
            for (int j = 0; j < n; j++) {
                if (matAngle(g_labC[bi].R, g_labC[j].R) >= 0.026f) continue;
                const float d = std::fabs(std::sqrt(g_labC[j].t[0] * g_labC[j].t[0] + g_labC[j].t[1] * g_labC[j].t[1] + g_labC[j].t[2] * g_labC[j].t[2]) - 1.0f);
                if (d < bd) { bd = d; pick = j; }
            }
            if (pick >= 0) logf("cab lock: reference part found (%d near rigid draws share its orientation, nearness weight %.1f, distance %.2f m, heading %.0f deg)", bestCnt, bestW,
                                std::sqrt(g_labC[pick].t[0] * g_labC[pick].t[0] + g_labC[pick].t[1] * g_labC[pick].t[1] + g_labC[pick].t[2] * g_labC[pick].t[2]),
                                std::atan2(g_labC[pick].R[6], g_labC[pick].R[0]) * 57.2958f);
        }
    }
    if (pick >= 0) {
        g_refLost = 0;
        RefPose cur;
        if (haveCab) cur = cab;
        else {  // newly found: its frame becomes the cab frame; every part sharing its orientation is a member
            g_cabRefGen++;
            memcpy(cur.R, g_labC[pick].R, sizeof cur.R);
            memcpy(cur.t, g_labC[pick].t, sizeof cur.t);
            cur.l = g_labC[pick].l;
            g_memN = 0;
            // Nearest parts first: the cab surrounds the eye. In the game's own order the undercarriage comes first, and an
            // excavator's 48 members were all track-frame parts, so the lock could only ever follow the tracks.
            static int ord[kLabMax];
            for (int i = 0; i < n; i++) ord[i] = i;
            auto dist2 = [](const LabCand &c) { return c.t[0] * c.t[0] + c.t[1] * c.t[1] + c.t[2] * c.t[2]; };
            std::sort(ord, ord + n, [&](int x, int y) { return dist2(g_labC[x]) < dist2(g_labC[y]); });
            for (int oi = 0; oi < n && g_memN < 48; oi++) {
                const int i = ord[oi];
                const LabCand &c = g_labC[i];
                if (matAngle(c.R, cur.R) >= 0.026f) continue;
                const float d[3] = {c.t[0] - cur.t[0], c.t[1] - cur.t[1], c.t[2] - cur.t[2]};
                CabMember &mb = g_mem[g_memN++];
                mb.bad = 0.0f; mb.seen = 0; mb.off = false; mb.relFrame = 0;
                for (int k = 0; k < 3; k++) mb.o[k] = cur.R[0 * 3 + k] * d[0] + cur.R[1 * 3 + k] * d[1] + cur.R[2 * 3 + k] * d[2];
                mb.l = c.l;
                { float Rt[9]; m3tr(cur.R, Rt); m3mul(Rt, c.R, mb.Rm); }
            }
        }
        g_refTrk = cur;
        g_refTrkOk = true;
        g_refPrev2 = g_refPrev;
        g_refPrev = cur;
        static float prevW[3] = {0, 0, 0};
        static bool havePrevW = false;
        for (int k = 0; k < 3; k++) g_refWorld[k] = g_fpCam[k] + cur.t[k];  // world position of the part (camera position of that frame + camera-relative offset)
        memcpy(g_cabMeasT, g_refWorld, sizeof g_cabMeasT);
        memcpy(g_cabMeasR, cur.R, sizeof g_cabMeasR);
        {   // v0.9.84: the measured frame's camera in the cab part's frame, and the cab's turn per game step
            static float Rprev[9];
            static unsigned long long prevF = 0;
            static bool havePrev = false;
            const float *R = cur.R;
            for (int k = 0; k < 3; k++) g_tkPos[k] = -(R[0 * 3 + k] * cur.t[0] + R[1 * 3 + k] * cur.t[1] + R[2 * 3 + k] * cur.t[2]);
            if (g_tickNow) {  // the measured frame was a game step (g_tickNow still describes it here)
                float fP[3], uP[3];
                for (int k = 0; k < 3; k++) {
                    fP[k] = R[0 * 3 + k] * g_tkFwdFrame[0] + R[1 * 3 + k] * g_tkFwdFrame[1] + R[2 * 3 + k] * g_tkFwdFrame[2];
                    uP[k] = R[1 * 3 + k];  // world up in the part frame
                }
                const float du = fP[0] * uP[0] + fP[1] * uP[1] + fP[2] * uP[2];
                for (int k = 0; k < 3; k++) fP[k] -= du * uP[k];
                const float l = std::sqrt(fP[0] * fP[0] + fP[1] * fP[1] + fP[2] * fP[2]);
                if (l > 0.2f) { for (int k = 0; k < 3; k++) g_tkFwdP[k] = fP[k] / l; g_tkFwdOk = true; }
                if (havePrev && prevF + 1 == g_frame) {
                    float Rt[9], dR[9];
                    m3tr(Rprev, Rt);
                    m3mul(R, Rt, dR);
                    if (matAngle(R, Rprev) < 0.05f) { memcpy(g_tkDR, dR, sizeof dR); g_tkDROk = true; }  // one game step of a sane size (under ~3 deg)
                }
            }
            memcpy(Rprev, R, sizeof Rprev);
            prevF = g_frame;
            havePrev = true;
            g_tkValid = true;
        }
        {   // is the vehicle standing still? (speed and turn rate of the cab, smoothed)
            const float dx = g_refWorld[0] - prevW[0], dy = g_refWorld[1] - prevW[1], dz = g_refWorld[2] - prevW[2];
            const float v = havePrevW && haveCab ? std::sqrt(dx * dx + dy * dy + dz * dz) * 90.0f : 1.0f;
            const float w = (havePrevW && haveCab ? matAngle(g_refPrev.R, g_refPrev2.R) : 1.0f) * 90.0f;  // rad/s
            g_cabSpdE = 0.9f * g_cabSpdE + 0.1f * (v > 20.0f ? 20.0f : v);
            g_cabTurnE = 0.9f * g_cabTurnE + 0.1f * (w > 5.0f ? 5.0f : w);
            g_cabStillN = (g_cabSpdE < 0.15f && g_cabTurnE < 0.03f) ? g_cabStillN + 1 : 0;
            memcpy(prevW, g_refWorld, sizeof prevW);
            havePrevW = true;
        }
        {   // vehicle orientation from the cab part (world <- part) * calibration; mouse look cannot move it
            float Rv[9];
            m3mul(cur.R, g_simC, Rv);
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 3; j++) g_simVeh[i * 3 + j] = Rv[j * 3 + i];
        }
        if (g_refCnt < 2) g_refCnt++;
        float Rcam[9], Rrt[9], Roff[9], q[4];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) Rcam[i * 3 + j] = g_simVg[j * 3 + i];  // camera orientation (world <- camera) = transpose of the view rotation
        m3tr(cur.R, Rrt);
        m3mul(Rrt, Rcam, Roff);
        {   // cab pose relative to the game camera of the same frame (used to carry it into the next frame)
            float Rct[9];
            m3tr(Rcam, Rct);
            m3mul(Rct, cur.R, g_lockRrel);
            for (int i = 0; i < 3; i++) g_lockTc[i] = Rct[i * 3 + 0] * cur.t[0] + Rct[i * 3 + 1] * cur.t[1] + Rct[i * 3 + 2] * cur.t[2];
        }
        matToQuat(Roff, q);
        // eye spot in the part frame: the game camera plus the swing-back the view applied (the game camera itself swings ~10 cm when the
        // head coupling turns it; learning that would make the lock fight the swing-back and the view slide after every head turn)
        const float te[3] = {cur.t[0] - g_dpW[0], cur.t[1] - g_dpW[1], cur.t[2] - g_dpW[2]};
        const float o[3] = {-(Rrt[0] * te[0] + Rrt[1] * te[1] + Rrt[2] * te[2]), -(Rrt[3] * te[0] + Rrt[4] * te[1] + Rrt[5] * te[2]),
                            -(Rrt[6] * te[0] + Rrt[7] * te[1] + Rrt[8] * te[2])};
        if (!g_lockInit) {
            // calibration for the SimHub output: forward is where the camera looks at lock-in, up is the cab's own up axis. v1.1.5: the
            // whole camera frame was taken before, and the game's cockpit camera looks down (9 deg in the hauler): a constant pitch
            const float down = cabmotion::uprightFrame(Roff, g_simC);
            logf("simhub: vehicle frame from the cab (game camera looks %.1f deg down in it, left out of the pitch)", down * 57.2958f);
            memcpy(g_lockQoff, q, sizeof q);
            memcpy(g_lockO, o, sizeof o);
            g_lockInit = true;
        } else {
            // ~1.5 s average: keeps the slow relation between camera and vehicle, drops the fast shake. Only while the vehicle stands
            // still: when driving, the game's cockpit camera is not rigid in the cab (it lags and smooths over bumps and turns, up to
            // 15 degrees of pitch in the full game), and learning from it made the view follow that wobble.
            const bool still = g_cabStillN >= 45;
            {
                static int lastStill = -1, nLog = 0;
                if ((int)still != lastStill) {
                    lastStill = still;
                    if (nLog++ < 20) logf("cab lock: eye-in-cab learning %s (vehicle %s)", still ? "on" : "paused", still ? "standing still" : "moving");
                }
            }
            const float al = still ? 0.0093f : 0.0f;
            // Rotation: the camera rotation here has the head coupling taken out by an estimate that is off by a degree or two while the
            // head turns fast. Do not learn from those frames; follow quickly when the real mouse turned the camera.
            const float dIa = std::fabs(g_cplIa[0] - g_rotLockIaPrev);
            g_rotLockIaPrev = g_cplIa[0];
            float alR = g_realRecent > 0 ? 0.15f : ((dIa > 0.0015f || std::fabs(g_cplIa[0]) > 0.09f || std::fabs(g_cplIa[1]) > 0.09f || g_camJump) ? 0.0f : al);  // learn only with the head near straight ahead
            if (g_qoffHold) {  // v0.9.89: snapped to the cab's forward: keep it until the real mouse turns the camera
                if (g_realRecent > 0) { g_qoffHold = false; logf("cab lock: mouse turned the camera; view follows the game camera again"); }
                else alR = 0.0f;
            }
            if (q[0] * g_lockQoff[0] + q[1] * g_lockQoff[1] + q[2] * g_lockQoff[2] + q[3] * g_lockQoff[3] < 0.0f) for (int k = 0; k < 4; k++) q[k] = -q[k];
            if (g_realRecent == 0 && alR > 0.0f) {
                // v0.9.75: the slow learning only absorbs small drift. In the articulated wheel loader the game's cockpit camera does not
                // turn with the cab when steering, so after every turn the camera-in-cab relation was off by the turn and the learning
                // slowly turned the view back (1-2 s after stopping, over ~3 s). Loaders: no passive rotation learning at all; others:
                // only while the difference is under 3 degrees. A real mouse turn is still followed quickly (above).
                const float dq = q[0] * g_lockQoff[0] + q[1] * g_lockQoff[1] + q[2] * g_lockQoff[2] + q[3] * g_lockQoff[3];
                const float dAng = 2.0f * std::acos(dq > 1.0f ? 1.0f : dq);
                const bool loader = vehEffective() == 1;
                g_lockDbgQ = dAng * 57.2958f;
                if (loader || dAng > 0.052f) {
                    static int nSkip = 0;
                    static unsigned long long lastLog = 0;
                    if (dAng > 0.035f && nSkip < 20 && g_frame - lastLog > 900) {
                        nSkip++; lastLog = g_frame;
                        logf("cab lock: view rotation kept with the cab (game camera is %.1f deg off it%s; not learnt)", dAng * 57.2958f, loader ? ", loader" : "");
                    }
                    alR = 0.0f;
                }
            }
            for (int k = 0; k < 4; k++) g_lockQoff[k] = (1.0f - alR) * g_lockQoff[k] + alR * q[k];
            quatNormalize(g_lockQoff);
            {   // v0.9.76: the eye-spot learning also only absorbs small differences (the loader's game camera shifts in the cab when it bends)
                const float ddx = o[0] - g_lockO[0], ddy = o[1] - g_lockO[1], ddz = o[2] - g_lockO[2];
                const float dd = std::sqrt(ddx * ddx + ddy * ddy + ddz * ddz);
                float alO = al;
                const bool loaderO = vehEffective() == 1;  // v0.9.77: loaders learn no eye spot passively (even a 3 cm ease was felt)
                if (al > 0.0f && (dd > 0.04f || loaderO)) {
                    static int nSk = 0;
                    static unsigned long long lastL = 0;
                    if (dd > 0.01f && nSk < 20 && g_frame - lastL > 900) { nSk++; lastL = g_frame; logf("cab lock: eye spot kept in the cab (game camera is %.2f m off it%s; not learnt)", dd, loaderO ? ", loader" : ""); }
                    alO = 0.0f;
                }
                g_lockDbgO = dd;
                for (int k = 0; k < 3; k++) g_lockO[k] = (1.0f - alO) * g_lockO[k] + alO * o[k];
            }
        }
    }
    g_lockUse = g_lockInit && g_refTrkOk && g_refCnt >= 2 && g_refLost <= 8;
    g_cabDR = g_lockUse ? matAngle(g_refPrev.R, g_refPrev2.R) : -1.0f;
    g_simVehOk = g_lockUse;
    if (g_lockUse) {  // backup: the measured cab pose carried one frame on (used only when the game camera jumps against the cab)
        float Rt[9], dR[9];
        m3tr(g_refPrev2.R, Rt);
        m3mul(g_refPrev.R, Rt, dR);
        m3mul(dR, g_refPrev.R, g_refExt);
        if (matAngle(g_refExt, g_refPrev.R) > 0.1f) memcpy(g_refExt, g_refPrev.R, sizeof g_refExt);
    }
    if (g_lockUse) {
        // No prediction. The game moves the vehicle in uneven steps (a 3-frame pattern at 90 Hz), so extrapolating the cab pose from the
        // last two frames shook the cab against the view. The cab pose is kept relative to the game camera (measured last frame) and
        // carried into this frame by the game camera itself, which moves exactly with the cab in this frame's data.
        float dc[3];  // where the eye sits in the cab on average, as an offset from the game camera, in camera axes
        for (int i = 0; i < 3; i++)
            dc[i] = g_lockRrel[i * 3 + 0] * g_lockO[0] + g_lockRrel[i * 3 + 1] * g_lockO[1] + g_lockRrel[i * 3 + 2] * g_lockO[2] + g_lockTc[i];
        const float dl = std::sqrt(dc[0] * dc[0] + dc[1] * dc[1] + dc[2] * dc[2]);
        if (dl < 0.5f) for (int i = 0; i < 3; i++) g_lockD[i] = 0.5f * g_lockD[i] + 0.5f * dc[i];  // light smoothing against the part-position noise
    } else {
        for (int i = 0; i < 3; i++) g_lockD[i] *= 0.8f;
    }
}static int dxgiFromSdl(SDL_GPUTextureFormat f) {
    switch (f) {
        case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM: return 87;
        case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB: return 91;
        case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM: return 28;
        case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB: return 29;
        default: return 0;
    }
}
static void xrLogSink(const char *msg) { logf("%s", msg); }

static Uint32 hudW() { return g_hudW ? g_hudW : g_swapW; }
static Uint32 hudH() { return g_hudH ? g_hudH : g_swapH; }
static Uint32 g_uiTexW = 0, g_uiTexH = 0;
static SDL_GPUTextureFormat g_uiTexFmt = SDL_GPU_TEXTUREFORMAT_INVALID;
static void ensureUiTexture(SDL_GPUTextureFormat fmt) {  // the HUD's picture, at the size the HUD is laid out for
    const Uint32 w = hudW(), h = hudH();
    if (!w || !h || (g_uiTex && g_uiTexW == w && g_uiTexH == h && g_uiTexFmt == fmt)) return;
    if (g_uiTex) g_real.SDL_ReleaseGPUTexture(g_device, g_uiTex);
    SDL_GPUTextureCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.type = SDL_GPU_TEXTURETYPE_2D;
    ci.format = fmt;
    ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ci.width = w;
    ci.height = h;
    ci.layer_count_or_depth = 1;
    ci.num_levels = 1;
    ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
    g_uiTex = g_real.SDL_CreateGPUTexture(g_device, &ci);
    g_uiTexW = w; g_uiTexH = h; g_uiTexFmt = fmt;
    logf("hud: picture %ux%u (3D view %ux%u)", w, h, g_swapW, g_swapH);
}
static void ensureEyeTextures() {
    if (!g_device || !g_window || g_swapW == 0 || g_swapH == 0) return;
    const SDL_GPUTextureFormat fmt = g_real.SDL_GetGPUSwapchainTextureFormat(g_device, g_window);
    ensureUiTexture(fmt);
    if (g_eyeTex[0] && g_eyeW == g_swapW && g_eyeH == g_swapH && g_eyeFmt == fmt) return;
    for (int i = 0; i < 2; i++) {
        if (g_eyeTex[i]) g_real.SDL_ReleaseGPUTexture(g_device, g_eyeTex[i]);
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
    g_eyeW = g_swapW; g_eyeH = g_swapH; g_eyeFmt = fmt;
    logf("stereo: eye textures %ux%u fmt=%d -> %p %p", g_eyeW, g_eyeH, (int)fmt, (void *)g_eyeTex[0], (void *)g_eyeTex[1]);
}

static bool passIsSceneSized(const PassRec &p) {
    if (p.ncolor == 0 || p.w == 0 || p.h == 0 || g_swapW == 0 || g_swapH == 0) return false;
    if (g_fixW) {  // v1.0.19: a headset image is nearly square, like the shadow maps: the size itself decides (full, 1/2, 1/4 ... for the bloom)
        for (int k = 0; k < 6; k++)
            if (std::abs((int)p.w - (int)(g_swapW >> k)) <= 1 && std::abs((int)p.h - (int)(g_swapH >> k)) <= 1) return true;
        return false;
    }
    const double a = (double)p.w / (double)p.h, s = (double)g_swapW / (double)g_swapH;
    return std::fabs(a - s) < 0.02 * s;  // main scene, post chain; skips shadow (no colour) and square probes
}

// The scene-constants block: 1744 bytes in the demo, 2128 in the full game (v0.1.0). The fields the mod uses sit at the same
// place in both (the full game appended data); isCameraBlock checks that before anything is patched.
static const Uint32 kCamMax = 2128;
static bool isCamLen(Uint32 n) { return n == 1744 || n == 2128; }
static bool isCameraBlock(const float *f);
static bool g_camFull = false;  // the full game's block (532 floats)
static void camLenSeen(const float *f, Uint32 n) {  // log once per size whether the block has the expected layout
    g_camFull = n == 2128;
    static Uint32 seen[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; i++) { if (seen[i] == n) return; if (!seen[i]) { seen[i] = n; break; } }
    const bool ok = isCameraBlock(f);
    logf("camera block: %u bytes, layout %s (fovY %.1f deg, camera pos %.2f %.2f %.2f)", n, ok ? "as expected" : "NOT recognised",
         2.0 * std::atan(1.0 / (std::fabs(f[5]) > 1e-6f ? std::fabs(f[5]) : 1e-6f)) * 57.29578, f[64], f[65], f[66]);
    if (!ok)
        for (Uint32 i = 0; i < n / 4; i += 8)
            logf("  [%3u] %10.4f %10.4f %10.4f %10.4f %10.4f %10.4f %10.4f %10.4f", i, f[i], f[i + 1], f[i + 2], f[i + 3], f[i + 4], f[i + 5], f[i + 6], f[i + 7]);
}
static bool isCameraBlock(const float *f) {
    if (!nearf(f[63], 1.0f, 1e-3f) || std::fabs(f[51]) > 1e-3f || std::fabs(f[55]) > 1e-3f || std::fabs(f[59]) > 1e-3f)
        return false;
    for (int c = 0; c < 3; c++) {
        const float *v = f + 48 + 4 * c;
        if (std::fabs(std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) - 1.0f) > 0.02f) return false;
    }
    // M's w row must equal the camera forward direction (= -row 2 of the view rotation)
    return nearf(f[3], -f[50], 2e-3f) && nearf(f[7], -f[54], 2e-3f) && nearf(f[11], -f[58], 2e-3f);
}

// Preview mode: fixed IPD, no head tracking. f = the scene-constants block (436 or 532 floats), patched in place.
static bool patchCameraBlock(float *f, int eye, bool patchCamPos) {
    if (!isCameraBlock(f)) return false;
    g_obsF5 = f[5]; g_obsF0 = f[0]; g_obsStamp = g_frame;
    const float h = (eye == 0 ? -0.5f : 0.5f) * g_ipd;  // left eye = -right
    const float ex = f[48] * h, ey = f[52] * h, ez = f[56] * h;  // world-space eye offset (row 0 of view = right)

    memcpy(g_M, f, sizeof g_M);  // remember the original M for validating / patching per-draw MVPs
    for (int k = 0; k < 4; k++) g_D[k] = f[k] * ex + f[4 + k] * ey + f[8 + k] * ez;
    g_haveM = true;

    for (int k = 0; k < 4; k++) f[12 + k] -= g_D[k];  // M * (v - e)
    // Geometry passes keep the original camera position (their model matrices are relative to it);
    // full-screen passes reconstruct world positions from depth and need the real eye position.
    if (patchCamPos) { f[64] += ex; f[65] += ey; f[66] += ez; }
    return true;
}

// OpenXR mode: rebuild the whole camera from the headset pose.
//   V_eye = Q^T * V_game, eye offset in view space e (recentered head frame), M' = P_sym * [V_eye | -Q^T e].
// P_sym is the same reversed-Z infinite projection the game uses (near kept), with the headset's symmetric frustum.
// Water: water_fs (and its patch / flow / culvert variants) casts a ray from camWorld through the ray basis, intersects the water
// plane and writes its own depth through viewProj. camWorld is the game camera, which in first person is the chase camera metres
// from the eye, so the surface landed at the wrong depth and vanished behind the ground. Only for those pipelines the fragment
// camera block is rebased onto the eye: camWorld += eye offset and viewProj takes positions relative to the eye. Everything
// else keeps the game camera as its origin (the game draws much of the world relative to it).
static float g_vwOff[2][3], g_vwVe[2][9], g_vwEyeP[2][3], g_vwEyeQ[2][4];  // v0.10.0: per eye: game camera -> eye (world axes), view rotation, headset pose
static unsigned long long g_vwFrame[2] = {~0ull, ~0ull};
static float g_eyeOffW[2][3];                        // world offset of each eye from the game camera (0 where camWorld is already moved)
static std::vector<float> g_fragCam[2];              // the patched camera block last pushed to fragment slot 0, per eye
static std::unordered_set<SDL_GPUShader *> g_waterFs;
static std::unordered_set<SDL_GPUGraphicsPipeline *> g_waterPipe;
struct WaterPipeInfo { int kind = 0; bool cull = false; Uint32 ncol = 0; SDL_GPUTextureFormat col[4]{}, depth = SDL_GPU_TEXTUREFORMAT_INVALID; };  // kind: index in kWater
static std::unordered_map<SDL_GPUShader *, int> g_waterFsKind;
// v1.1.8-test3: volumetric clouds and water reflections: the game's sky and outline shaders, recognised like the water ones
static SDL_GPUShader *g_skyFs = nullptr, *g_outlineFs = nullptr;
static std::unordered_set<void *> g_skyPipe, g_outlinePipe, g_markPipe;  // g_markPipe: water that air::markWater can mark
static air::Renderer<JumpTable> g_airR;
// v1.1.8-test8: ground and machine pipelines get marks of their own, for the looks (contact shadows .. shine)
static std::unordered_map<SDL_GPUShader *, int> g_lookFs;  // 1 ground, 2 machine, 3 trees, 4 grass
static std::unordered_set<void *> g_groundPipe, g_machPipe, g_treePipe, g_grassPipe;
// the blend constant to set while pipeline p is bound (null: none; the game sets no constants itself)
static const SDL_FColor *airMark(void *p) {
    if (!g_air.any()) return nullptr;
    if (g_markPipe.count(p)) return &air::kWaterMark;
    const bool on = g_air.looks();
    if (g_groundPipe.count(p)) return on ? &air::kGroundMark : &air::kNoMark;
    if (g_machPipe.count(p)) return on ? &air::kMachineMark : &air::kNoMark;
    if (g_treePipe.count(p)) return on ? &air::kTreeMark : &air::kNoMark;
    if (g_grassPipe.count(p)) return on ? &air::kGrassMark : &air::kNoMark;
    return nullptr;
}
static bool g_treeVs = false;  // the game's trees are drawn with our shader (src/tree.h)
static unsigned long long g_airWaterFrame = ~0ull;  // last frame with water in the picture
static SDL_GPUTexture *g_airShadow = nullptr;     // the game's shadow map, as bound in this frame's scene pass
static unsigned long long g_airShadowFrame = ~0ull, g_airFrame = ~0ull;  // g_airFrame: last frame ours was drawn
static unsigned g_airDrawn = 0;
static bool g_replaySky = false;  // the right-eye replay is drawing the sky
static bool airOwnClouds() { return g_air.graphics && g_air.clouds && g_airR.ready() && g_airFrame != ~0ull && g_frame - g_airFrame < 5; }  // the game's flat ones are left out
static bool g_cloudLit = false;  // this frame's camera blocks went through air::cloudLight
static const int kCloudCover = 123;  // float in the camera block: the game's share of cloud
static std::unordered_map<SDL_GPUGraphicsPipeline *, WaterPipeInfo> g_waterInfo;
// Water diagnostics: water draws and instances (visible water cells, culled by the game against its own camera) per frame.
static SDL_GPURenderPass *g_waterPass = nullptr;
static unsigned g_wDraws = 0, g_wInst = 0, g_wPrevInst = 0, g_wMin = ~0u, g_wMax = 0, g_wFrames = 0, g_wDropLogs = 0, g_wDMin = ~0u, g_wDMax = 0;
static void waterDraw(SDL_GPURenderPass *a, Uint32 inst) { if (a && a == g_waterPass) { g_wDraws++; g_wInst += inst; if (inst) g_airWaterFrame = g_frame; } }
static void waterFrameEnd() {
    if (g_wInst < g_wMin) g_wMin = g_wInst;
    if (g_wInst > g_wMax) g_wMax = g_wInst;
    if (g_wDraws < g_wDMin) g_wDMin = g_wDraws;
    if (g_wDraws > g_wDMax) g_wDMax = g_wDraws;
    g_wFrames++;
    if (g_wDropLogs < 60 && g_wPrevInst >= 8 && g_wInst * 2 < g_wPrevInst) {
        g_wDropLogs++;
        logf("water: visible cells dropped %u -> %u (frame %llu, %s, eye offset from the game camera %.2f %.2f %.2f m)", g_wPrevInst, g_wInst,
             (unsigned long long)g_frame, g_inVeh ? "in a vehicle" : (g_fpValid ? "first person" : "on foot"), g_eyeOffW[0][0], g_eyeOffW[0][1], g_eyeOffW[0][2]);
    }
    if (g_wFrames >= 450) {
        static int n = 0;
        if (n++ < 60 && g_wDMax > 0)
            logf("water: last 5 s %u..%u water draws, %u..%u instances (visible cells) per frame (%s)", g_wDMin, g_wDMax, g_wMin, g_wMax,
                 g_inVeh ? "in a vehicle" : (g_fpValid ? "first person" : "on foot"));
        g_wFrames = 0; g_wMin = ~0u; g_wMax = 0; g_wDMin = ~0u; g_wDMax = 0;
    }
    g_wPrevInst = g_wInst; g_wDraws = 0; g_wInst = 0;
}
static void waterBlock(const float *src, size_t nfl, int eye, float *out) {
    memcpy(out, src, nfl * sizeof(float));
    const float *e = g_eyeOffW[eye & 1];
    out[64] += e[0]; out[65] += e[1]; out[66] += e[2];
    for (int r = 0; r < 4; r++) out[12 + r] += out[r] * e[0] + out[4 + r] * e[1] + out[8 + r] * e[2];
    if (nfl == 532 && g_air.graphics) air::murkWater(out, g_air.active().murk);
    static int logged = 0;
    if (logged < 3 && (e[0] != 0.0f || e[1] != 0.0f || e[2] != 0.0f) && (g_frame % 300) == 0) {
        logged++;
        logf("water: camera block rebased onto eye %d (offset from the game camera %.2f %.2f %.2f m)", eye, e[0], e[1], e[2]);
    }
}
static void fragCamStore(int eye, const float *f, Uint32 len) { g_fragCam[eye & 1].assign(f, f + len / 4); }
// v1.0.14 camera hook (src/gamecam, ported from Patrick Veilleux's fork). followGameCamera: this frame's game camera before the
// mod changes the block, and the eyes as rendered in the last frame, from which it aims the renderer's next camera. Nothing in
// the game is touched until the option has been on once.
static void followGameCamera(const float *f) {
    static bool used = false;
    if (!g_camHook && !used) return;
    used = true;
    gamecam::Observed seen = gamecam::observe(f);
    seen.frame = g_frame;
    seen.inVehicle = g_inVeh;
    seen.cameraMode = g_cplMode;
    gamecam::EyeViews eyes;
    eyes.valid = true;
    for (int e = 0; e < 2; e++) {
        memcpy(eyes.view[e], g_vwVe[e], sizeof eyes.view[e]);
        eyes.tanH[e] = g_xe[e].tanH;
        eyes.tanV[e] = g_xe[e].tanV;
        eyes.valid = eyes.valid && g_vwFrame[e] != ~0ull && g_frame - g_vwFrame[e] <= 2;
    }
    gamecam::onCameraBlock(seen, eyes, g_camHook && g_xrOk && !g_flat && !g_flatOnly);
}
// With the hook on, the block shows where the headset looks. The view below is built on the game's own direction (which the mouse
// and stick turn), so put that back. The view-projection f[0..15] stays: the per-draw blocks were built with it.
static void restoreGameRotation(float *f) {
    const gamecam::Observed seen = gamecam::observe(f);
    float V[gamecam::kMatrixFloats];
    if (!gamecam::gameRotation(seen, V)) return;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) f[48 + 4 * j + i] = V[i * 3 + j];
}

// v1.0.18 (from Patrick Veilleux's fork): the camera mode from the game's near plane: f[27] is 1 / near, 3.33 on foot and in the
// chase camera, 20 in the cockpit. In the cockpit the game takes the chase camera's near plane for moments (the stick's camera
// recenter, hard bumps); the cab lock let go and the view snapped to the game's bouncing seat camera. While the cab lock still
// sees its reference part within reach, the camera is in the cab; a real switch to the chase camera puts it metres away.
static int cameraMode(const float *f) {
    const int byNear = f[27] < 6.0f ? 0 : (f[27] < 15.0f ? 1 : 2);
    if (byNear == 2 || g_cplMode != 2 || !g_inVeh || !g_lockUse) return byNear;
    const float *t = g_refPrev.t;  // camera-relative, 0.7 to 1.5 m from the eye in the cab
    if (!(t[0] * t[0] + t[1] * t[1] + t[2] * t[2] < 2.5f * 2.5f)) return byNear;
    static unsigned n = 0;
    if (n++ < 20) logf("cab lock: the game took the chase camera's near plane in the cab (frame %llu); cockpit mode kept", (unsigned long long)g_frame);
    return 2;
}
static double qpcSeconds();
// v1.1.3: "Stay level on slopes": turns the cockpit view (rows right, up, back) from the cab's up towards the world's. The eye spot
// stays where it is in the cab. While the cab lock is lost for a moment the last turn is kept.
static void cabHorizon(float (&Vg)[3][3], int eye) {
    static float L[9], gain = 0.0f;
    static unsigned long long lastF = 0, gainF = 0;
    static bool have = false;
    if (eye == 0 && gainF != g_frame) {  // eased in when the cab view starts and when the setting changes
        if (g_frame > gainF + 60) { gain = 0.0f; have = false; }
        gainF = g_frame;
        const float want = (float)g_cabHorizon * 0.01f;
        gain += clampf(want - gain, -0.02f, 0.02f);
    }
    if (g_rotLockOn) {
        if (eye == 0) {
            const float up[3] = {Vg[1][0], Vg[1][1], Vg[1][2]};
            const float a = cabmotion::levelRotation(up, gain, L);
            have = gain > 0.0f;
            lastF = g_frame;
            static unsigned long long logF = 0;
            if (have && g_frame - logF > 1800) { logF = g_frame; logf("cab camera: view levelled by %.1f deg (%.0f %%)", a * 57.2958f, gain * 100.0f); }
        }
    } else if (g_frame - lastF > 60) have = false;
    if (!have) return;
    for (int i = 0; i < 3; i++) {
        const float v[3] = {Vg[i][0], Vg[i][1], Vg[i][2]};
        for (int r = 0; r < 3; r++) Vg[i][r] = L[r * 3] * v[0] + L[r * 3 + 1] * v[1] + L[r * 3 + 2] * v[2];
    }
}

// v1.1.3: "Body sway and bounce": eye offset in the world. spot = the locked eye spot (null while the cab is not locked).
static void cabSway(const double *spot, int eye, float (&out)[3]) {
    static cabmotion::BodySway body;
    static float o[3] = {0, 0, 0}, most = 0.0f;
    static unsigned long long fr = ~0ull, logF = 0;
    if (eye == 0 && fr != g_frame) {
        fr = g_frame;
        body.update(spot, g_tickNow, qpcSeconds());
        body.offset((float)g_cabSway * 0.01f, o);
        most = std::fmax(most, std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]));
        if (g_cabSway > 0 && g_frame - logF > 1800) { logF = g_frame; logf("cab camera: body sway up to %.1f cm (%d %%)", most * 100.0f, g_cabSway); most = 0.0f; }
    }
    for (int i = 0; i < 3; i++) out[i] = o[i];
}

static bool patchCameraBlockXR(float *f, int eye, bool patchCamPos) {
    if (!isCameraBlock(f)) return false;
    if (g_rcMode && eye == 0 && !patchCamPos) {  // v1.1.6-test1: the depth rows of the scene's projection, for the reverse camera
        float P[16];
        rearcam::projectionOf(f, f + 48, P);
        if (std::fabs(P[11] + 1.0f) < 1e-3f && std::fabs(P[3]) < 1e-3f && std::fabs(P[7]) < 1e-3f && std::fabs(P[15]) < 1e-3f) {
            for (int k = 0; k < 4; k++) { g_rcPz[k] = P[k * 4 + 2]; g_rcPw[k] = P[k * 4 + 3]; }
            if (!g_rcHaveP) logf("reverse camera: scene depth rows %.4g %.4g %.4g %.4g / %.4g %.4g %.4g %.4g", g_rcPz[0], g_rcPz[1], g_rcPz[2], g_rcPz[3], g_rcPw[0], g_rcPw[1], g_rcPw[2], g_rcPw[3]);
            g_rcHaveP = true;
            // exposure (post.x) and colour grade of the game's last picture step
            const float ex = f[108], *gr = f + 168;
            const bool ok = ex > 0.02f && ex < 50.0f && gr[0] > 0.1f && gr[0] < 5.0f && gr[1] > 0.1f && gr[1] < 5.0f && gr[2] > 0.1f && gr[2] < 5.0f && gr[3] > -1.5f && gr[3] < 3.0f;
            if (ok) { g_rcTone.exposure = ex; memcpy(g_rcTone.grade, gr, sizeof g_rcTone.grade); g_rcTone.gradeSat = gr[3]; }
            static int nTone = 0;
            static float lastEx = 0.0f;
            if (nTone < 12 && std::fabs(ex - lastEx) > 0.1f * std::fabs(lastEx)) {
                nTone++;
                lastEx = ex;
                logf("reverse camera: the game's exposure %.3f, colour grade %.3f %.3f %.3f, saturation %+.3f%s", ex, gr[0], gr[1], gr[2], gr[3], ok ? "" : " (not plausible: not used)");
            }
        }
    }
    if (eye == 0) followGameCamera(f);
    restoreGameRotation(f);
    const XrEyeData &xe = g_xe[eye];
    if (patchCamPos) {  // a pass without depth: the outline pass is one of them (the ground shaders read the width too, they keep it)
        float a, c, sx, sy;
        frustumParams(eye, a, c, sx, sy);
        const float own = f[outline::kFloat];
        f[outline::kFloat] = outline::width(own, c, g_outlinePct);
        static int loggedPct = -1;
        static float loggedOwn = 0.0f;
        if (eye == 0 && g_xrOk && !observeOnly() && (loggedPct != g_outlinePct || std::fabs(loggedOwn - own) > 0.05f)) {
            static int n = 0;
            if (n++ < 20) logf("outlines: %.2f px instead of the game's %.2f (setting %d %%, view scale %.3f)", f[outline::kFloat], own, g_outlinePct, c);
            loggedPct = g_outlinePct; loggedOwn = own;
        }
    }
    g_obsF5 = std::sqrt(f[1] * f[1] + f[5] * f[5] + f[9] * f[9]); g_obsF0 = std::sqrt(f[0] * f[0] + f[4] * f[4] + f[8] * f[8]); g_obsStamp = g_frame;  // the FOV the game rendered with this frame (f[0..15] is the view-projection: the row lengths are the projection scale)
    if (eye == 0) {  // diagnostics: every camera block of the frame (the trace shows whether they all agree)
        if (g_blkFrame != g_frame) { g_blkFrame = g_frame; memcpy(g_blkPrev, g_blkRec, sizeof g_blkRec); g_blkNPrev = g_cbN; g_cbN = 0; }
        if (g_cbN < 6) {
            const float bx = f[48 + 2], by = f[48 + 6], bz = f[48 + 10];  // back axis of the view rotation
            g_blkRec[g_cbN++] = {f[5], f[27], std::atan2(-bx, bz) * 57.29578f, std::asin(clampf(by, -1.0f, 1.0f)) * -57.29578f};
        }
    }
    if (eye == 0) {
        {   // v0.9.84: game step detection, once per frame (the camera position only changes on the game's 60 Hz steps)
            static unsigned long long tkF = ~0ull;
            static float prevC[3] = {0, 0, 0};
            if (tkF != g_frame) {
                tkF = g_frame;
                g_tickNow = f[64] != prevC[0] || f[65] != prevC[1] || f[66] != prevC[2];
                prevC[0] = f[64]; prevC[1] = f[65]; prevC[2] = f[66];
                for (int j = 0; j < 3; j++) g_tkFwdFrame[j] = -f[48 + 4 * j + 2];
            }
        }
        g_fpCam[0] = f[64]; g_fpCam[1] = f[65]; g_fpCam[2] = f[66];
        // Vehicle detection, once per game frame. The chase-camera parameter f[27] is ~3.33 on foot and ~20 in vehicles, but it lags
        // the camera flight, so two more signals are used: the camera being far from the tracked character, and the character
        // no longer being drawn. First person is suspended in vehicles and comes back on foot.
        if (g_vehLastFrame != g_frame) {
            g_vehLastFrame = g_frame;
            float dist = 0.0f;
            if (g_fpHave) {
                float d2 = 0;
                for (int j = 0; j < 3; j++) { const float d = g_fpWorld[j] - f[64 + j]; d2 += d * d; }
                dist = std::sqrt(d2);
            }
            const bool hi = f[27] > 6.0f;
            g_vehCount = hi ? (g_vehCount < 1000 ? g_vehCount + 1 : g_vehCount) : 0;
            g_onFootCnt = hi ? 0 : (g_onFootCnt < 1000 ? g_onFootCnt + 1 : g_onFootCnt);
            {   // riding or walking
                static ride::Detector det;
                static float was[3] = {0, 0, 0}, mostTilt = 0.0f, mostSpeed = 0.0f;
                static double wasT = 0.0;
                static bool had = false;
                static unsigned long long logF = 0;
                const double now = qpcSeconds();
                const float dt = (float)(now - wasT);
                wasT = now;
                const bool tr = g_fpHave && g_fpMiss == 0 && !g_inVeh;
                if (tr) g_rideTilt = ride::tiltDeg(g_rideUpAx);
                if (tr && had && dt > 0.0f && dt < 0.25f) {
                    const float dx = g_fpWorld[0] - was[0], dz = g_fpWorld[2] - was[2], v = std::sqrt(dx * dx + dz * dz) / dt;
                    if (v < 80.0f) g_rideSpeed += (v - g_rideSpeed) * (1.0f - std::exp(-dt / 0.15f));
                } else if (!tr) g_rideSpeed = 0.0f;
                had = tr;
                memcpy(was, g_fpWorld, sizeof was);
                if (g_inVeh) det.reset();
                const bool moves = det.update(tr, g_rideTilt, g_rideSpeed, dt);
                const int gv = gameVehicle();  // the game knows better; how the character moves decides only for vehicles of mods, or when it cannot be read
                const bool r = gv == -2 || gv >= vehicles::kKnown ? moves : vehicles::ridden(gv) && !g_inVeh && (tr || g_riding);
                if (tr) { mostTilt = std::fmax(mostTilt, g_rideTilt); mostSpeed = std::fmax(mostSpeed, g_rideSpeed); }
                if (r != g_riding) {
                    g_riding = r;
                    g_rideRows.reset();
                    g_rideParts.reset();
                    if (r) logf("vehicle detected: %s (the character rides it)", vehName(gv >= 0 ? gv : kVehBike));
                    logf("riding: %s (tilt %.1f deg, %.1f m/s, camera %.1f m from the character, f[27]=%.2f, first person %s)", r ? "on a bike or snowmobile" : "no longer", g_rideTilt, g_rideSpeed, dist, f[27], g_rideOn ? "on" : "off");
                }
                if (tr && g_frame - logF > (g_riding ? 450u : 1800u)) {
                    logF = g_frame;
                    logf("riding: %s, tilt up to %.2f deg, up to %.1f m/s, camera %.1f m away; model axes %.2f %.2f %.2f / %.2f %.2f %.2f / %.2f %.2f %.2f, camera heading %.0f deg", g_riding ? "yes" : "no", mostTilt, mostSpeed, dist,
                         g_rideAxes[0], g_rideAxes[1], g_rideAxes[2], g_rideAxes[4], g_rideAxes[5], g_rideAxes[6], g_rideAxes[8], g_rideAxes[9], g_rideAxes[10], std::atan2(-f[50], f[58]) * 57.2958f);
                    mostTilt = mostSpeed = 0.0f;
                }
            }
            g_vehFar = (g_fpHave && dist > 9.0f && !g_riding) ? (g_vehFar < 1000 ? g_vehFar + 1 : g_vehFar) : 0;
            bool inVeh = g_inVeh;
            const char *why = "";
            if (!inVeh) {
                if (g_vehCount >= 4) { inVeh = true; why = "chase camera parameter"; }
                else if (g_vehFar >= 6) { inVeh = true; why = "camera far from the character"; }
                else if (g_fpSeen && g_fpMiss >= 30) { inVeh = true; why = "character no longer drawn"; }
            } else if (g_onFootCnt >= 10 && g_fpHave && g_fpMiss <= 5 && dist < 8.0f) inVeh = false;
            if (inVeh != g_inVeh) {
                g_inVeh = inVeh;
                if (inVeh) g_vehEnterFrame = g_frame;
                g_simDisc++;
                if (inVeh) { g_fpHave = false; g_fpSeen = false; g_fpMiss = 0; }
                logf("vehicle: %s (%s, camera f[27]=%.2f, character distance %.1f m)", inVeh ? "entered" : "left", inVeh ? why : "back on foot", f[27], dist);
            }
        }
        g_fpAct = !g_inVeh && (g_riding ? g_rideOn : g_fpOn);
        {   // How far does the game camera swing sideways when the injected yaw turns it? (orbit radius around a pivot straight ahead of the camera)
            float fh[2] = {-f[50], -f[58]};
            const float hl = std::sqrt(fh[0] * fh[0] + fh[1] * fh[1]);
            if (hl > 0.2f) {
                fh[0] /= hl; fh[1] /= hl;
                const float sg = (f[48] * (-f[58]) - f[56] * (-f[50])) >= 0.0f ? 1.0f : -1.0f;
                const int m = f[27] < 6.0f ? 0 : (f[27] < 15.0f ? 1 : 2);
                if (g_regHave && g_regMode == m) {
                    const float dph = (g_cplIa[0] - g_regIaPrev) * sg;
                    if (std::fabs(dph) > 1e-4f && std::fabs(dph) < 0.3f) {
                        const float cy = std::cos(dph), sy = std::sin(dph);
                        const float ux = -((cy - 1.0f) * g_regFwd[0] + sy * g_regFwd[1]);
                        const float uz = -(-sy * g_regFwd[0] + (cy - 1.0f) * g_regFwd[1]);
                        const float dx = f[64] - g_regPos[0], dz = f[66] - g_regPos[2];
                        if (std::fabs(dx) < 1.0f && std::fabs(dz) < 1.0f) {
                            g_regSxy[m] = g_regSxy[m] * 0.998 + (double)(dx * ux + dz * uz);
                            g_regSxx[m] = g_regSxx[m] * 0.998 + (double)(ux * ux + uz * uz);
                        }
                    }
                }
                g_regHave = true; g_regMode = m; g_regIaPrev = g_cplIa[0];
                g_regPos[0] = f[64]; g_regPos[1] = f[65]; g_regPos[2] = f[66];
                g_regFwd[0] = fh[0]; g_regFwd[1] = fh[1];
                g_pivR = clampf((float)(g_regSxy[m] / (g_regSxx[m] + 2e-4)), -1.0f, 15.0f);  // negative: the pivot is behind the camera (cockpit view: the head turns about a point ~10 cm behind the eye)
                static float lastLog = 1e9f;
                if ((g_frame % 240) == 0 && std::fabs(g_cplIa[0]) > 0.05f && std::fabs(g_pivR - lastLog) > 0.05f) {
                    lastLog = g_pivR;
                    logf("couple: camera orbit radius (mode %d) %.2f m", m, g_pivR);
                }
            }
        }
    }
    float Vg[3][3], Ve[3][3], t[3], ev[3] = {xe.ev[0], xe.ev[1], xe.ev[2]};
    const float ev0[3] = {ev[0], ev[1], ev[2]};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) Vg[i][j] = f[48 + 4 * j + i];
    const float *Qr = xe.Q;
    float fpP[3] = {0, 0, 0};
    float dp[3] = {0, 0, 0};  // world offset of the eye from the game camera (orbit swing-back, vertical smoothing)
    g_fpValid = false;
    if (eye == 0) {
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) g_cplVg[i * 3 + j] = Vg[i][j];
        g_cplNew = true;
        g_cplMode = cameraMode(f);
        g_camF27 = f[27];
        g_camF5 = f[5];
    }
    if (eye == 0)
        for (int j = 0; j < 3; j++) g_fpFw[j] = -Vg[2][j];
    if (g_fpAct) {
        g_fpDist = f[27];
        if (g_fpHave) {  // eye = character origin + head height (+ forward offset); the character is tracked in world space,
                         // so it stays right even though the game camera moves with the mouse
            for (int j = 0; j < 3; j++) {
                g_fpPiv[j] = g_fpWorld[j] - f[64 + j];
            }
            static cabmotion::WalkEye walk;
            static unsigned long long walkF = ~0ull, walkLog = 0;
            static long long walkPdt = 0;
            static double walkT = 0.0;
            static float rideT = 0.0f, rideK = 0.0f, bikeP[3] = {0, 0, 0}, eyeUp[3] = {0, 1, 0}, walkP[3] = {0, 0, 0}, wasIn = 0.0f, wasOut = 0.0f, vIn = 0.0f, vOut = 0.0f, mostIn = 0.0f, mostOut = 0.0f, mostOff = 0.0f;
            if (walkF != g_frame) {  // once per frame, the same for both eyes
                walkF = g_frame;
                const long long pdt = g_xrFrameValid ? vrxr::displayTimeNs() : 0;  // when the headset shows it: steady, unlike the time now
                const double now = qpcSeconds(), dt = pdt > 0 && walkPdt > 0 ? (double)(pdt - walkPdt) * 1e-9 : now - walkT;
                walkPdt = pdt; walkT = now;
                const bool on = walk.update(g_fpWorld, g_riding ? std::fmax(g_rideSmooth, 0.10f) : g_fpSmooth, dt, walkP);
                {   // on and off the bike in about half a second; at once when first person starts with it
                    const float h = clampf((float)dt, 0.0f, 0.1f);
                    rideT = on ? clampf(rideT + (g_riding ? h : -h) / 0.6f, 0.0f, 1.0f) : (g_riding ? 1.0f : 0.0f);
                    g_rideK = rideK = rideT * rideT * (3.0f - 2.0f * rideT);  // starts and ends gently
                }
                const float ahead = on ? rideK * clampf((float)dt, 0.0f, 0.05f) : 0.0f;  // the place is last frame's: 20 cm at 20 m/s
                for (int j = 0; j < 3; j++) g_rideAhead[j] = walk.speed(j) * ahead;
                if (g_riding || rideK > 0.0f) {
                    float up[3];
                    for (int j = 0; j < 3; j++) { up[j] = g_rideUpAx[j]; g_rideOld[j] = bikeP[j] = walkP[j] + g_rideAhead[j]; }
                    if (rideSolve(f, bikeP, up)) { memcpy(g_ridePred, bikeP, sizeof bikeP); g_ridePredF = g_frame; }
                    if (g_rideSmooth > 0.0f) bikeP[1] = walkP[1] + g_rideAhead[1];
                    const float s = on && rideK > 0.02f ? 1.0f - std::exp(-clampf((float)dt, 0.0f, 0.1f) / 0.04f) : 1.0f;
                    for (int j = 0; j < 3; j++) eyeUp[j] += (up[j] - eyeUp[j]) * s;
                }
                const float nIn = g_fpWorld[1] - wasIn, nOut = walkP[1] - wasOut;
                if (on) {
                    mostIn = std::fmax(mostIn, std::fabs(nIn - vIn)); mostOut = std::fmax(mostOut, std::fabs(nOut - vOut));
                    mostOff = std::fmax(mostOff, std::fabs(walkP[1] - g_fpWorld[1]));
                }
                wasIn = g_fpWorld[1]; wasOut = walkP[1]; vIn = on ? nIn : 0.0f; vOut = on ? nOut : 0.0f;
                if (g_frame - walkLog > 1800) {
                    if (mostIn > 0.005f) logf("first person: height jolts up to %.1f cm from one frame to the next, smoothed to %.1f cm (%.2f s, up to %.0f cm behind)", mostIn * 100.0f, mostOut * 100.0f, g_fpSmooth, mostOff * 100.0f);
                    walkLog = g_frame; mostIn = mostOut = mostOff = 0.0f;
                }
            }
            const float fl = std::fmax(std::sqrt(g_fpFw[0] * g_fpFw[0] + g_fpFw[2] * g_fpFw[2]), 0.05f);
            for (int j = 0; j < 3; j++) {
                const float foot = g_fpFw[j] * g_fpFwd + (j == 1 ? g_fpUp : 0.0f);
                const float bike = (j == 1 ? 0.0f : g_fpFw[j] / fl * g_rideFwd) + eyeUp[j] * g_rideUp;
                const float a = walkP[j] + foot, b = bikeP[j] + bike;
                fpP[j] = (rideK > 0.0f ? a + (b - a) * rideK : a) - f[64 + j];
            }
            g_fpValid = true;
        }
    }
    if (g_cplIa[0] != 0.0f || g_cplIa[1] != 0.0f) {
        // Remove the rotation the game camera took through injected mouse movement, exactly as the game applied it:
        // yaw about the WORLD up axis, pitch about the camera's own right axis (V_base = Rx(Ip) * V * Ry(phi)).
        const float *fwv = &Vg[2][0];  // back axis; forward = -back
        const float sgn = (Vg[0][0] * (-fwv[2]) - Vg[0][2] * (-fwv[0])) >= 0.0f ? 1.0f : -1.0f;  // which way a +y rotation turns relative to "right"
        const float ph = g_cplIa[0] * sgn, cy = std::cos(ph), sy = std::sin(ph);
        const float Ry[3][3] = {{cy, 0, sy}, {0, 1, 0}, {-sy, 0, cy}};
        {   // the camera orbited a pivot straight ahead of it by the injected yaw: put the eye back where it would have been
            float fx = -Vg[2][0], fz = -Vg[2][2];
            const float hl = std::sqrt(fx * fx + fz * fz);
            if (g_cplMode == 0 && g_fpHave && !g_fpAct) {  // on-foot third person: orbit about the tracked character
                const float dx = f[64] - g_fpWorld[0], dz = f[66] - g_fpWorld[2];
                dp[0] = (cy * dx - sy * dz) - dx;
                dp[2] = (sy * dx + cy * dz) - dz;
            } else if (hl > 0.2f && g_pivR != 0.0f) {
                fx /= hl; fz /= hl;
                const float rx = cy * fx - sy * fz, rz = sy * fx + cy * fz;  // forward rotated back by the injected yaw
                dp[0] = -g_pivR * (rx - fx);
                dp[2] = -g_pivR * (rz - fz);
            }
        }
        float T[3][3];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) {
                float acc = 0;
                for (int k = 0; k < 3; k++) acc += Vg[i][k] * Ry[k][j];
                T[i][j] = acc;
            }
        const float cp = std::cos(g_cplIa[1]), sp = std::sin(g_cplIa[1]);
        const float Mx[3][3] = {{1, 0, 0}, {0, cp, -sp}, {0, sp, cp}};
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) {
                float acc = 0;
                for (int k = 0; k < 3; k++) acc += Mx[i][k] * T[k][j];
                Vg[i][j] = acc;
            }
    }
    if (eye == 0) for (int j = 0; j < 3; j++) g_dpW[j] = g_fpValid ? 0.0f : dp[j];
    if (eye == 0) {  // vehicle pose for the SimHub output (game rotation without the head-coupling injection)
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) g_simVg[i * 3 + j] = Vg[i][j];
        g_simNew = true;
        g_rotLockOn = false;
    }
    if (g_fpValid && g_rideK > 0.001f) ride::level(Vg, g_rideK);  // on the bike: the camera's heading, level
    {   // turning, evened out: once per frame, the same for both eyes
        static cabmotion::TurnEye turn;
        static unsigned long long turnF = ~0ull, logF = 0;
        static long long turnPdt = 0;
        static double turnT = 0.0;
        static float by[2] = {0, 0}, wasOut[2] = {0, 0}, sIn = 0.0f, sOut = 0.0f, most = 0.0f, was[2] = {0, 0};
        static double jIn = 0.0, jOut = 0.0;
        static int n = 0;
        if (!g_fpValid) { if (eye == 0) turn.reset(); }
        else {
            if (turnF != g_frame) {
                const bool next = turnF + 1 == g_frame;
                turnF = g_frame;
                const long long pdt = g_xrFrameValid ? vrxr::displayTimeNs() : 0;
                const double now = qpcSeconds(), dt = pdt > 0 && turnPdt > 0 ? (double)(pdt - turnPdt) * 1e-9 : now - turnT;
                turnPdt = pdt; turnT = now;
                float a[2];
                cabmotion::viewAngles(Vg, a);
                turn.update(a, g_fpTurn, dt, by);
                const float in = a[0] - was[0], out = in + by[0] - wasOut[0];  // this frame's step, as the game has it and as shown
                if (next && std::fabs(in) > 0.3f && std::fabs(in) < 20.0f && std::fabs(sIn) > 0.3f && std::fabs(sIn) < 20.0f) {
                    jIn += (in - sIn) * (in - sIn); jOut += (out - sOut) * (out - sOut); n++;
                    most = std::fmax(most, std::fabs(by[0]));
                }
                sIn = in; sOut = out; was[0] = a[0]; wasOut[0] = by[0];
                if (g_frame - logF > 1800) {
                    if (n > 30) logf("first person: turning steps vary by %.2f deg from frame to frame, smoothed to %.2f (%.2f s, up to %.0f deg behind, %d frames)", std::sqrt(jIn / n), std::sqrt(jOut / n), g_fpTurn, most, n);
                    logF = g_frame; jIn = jOut = 0.0; n = 0; most = 0.0f;
                }
            }
            if (by[0] != 0.0f || by[1] != 0.0f) cabmotion::turnView(Vg, by);
        }
    }
    float Rcb[9];  // this frame's game camera (head coupling removed), world <- camera
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) Rcb[i * 3 + j] = Vg[j][i];
    float Rcb0[9], tkR[9], tkD[3] = {0, 0, 0};  // v0.9.84: carried pose, step-predicted cab and eye offset
    memcpy(Rcb0, Rcb, sizeof Rcb0);
    bool tkOk = false;
    bool cfUsed = false;  // v0.9.85: tkR / tkD are this frame's measured cab (not a prediction)
    if (g_inVeh && g_lockUse) {
        // The head-coupling estimate can be wrong by many degrees for a few frames (the game stops turning its cockpit camera at
        // about 91 degrees; after the VR menu closes the coupling catches up a large turn). Then the game camera jumps against the
        // cab; use the measured cab pose instead and treat the camera as where the cab says it is.
        float Rc1[9];
        m3mul(Rcb, g_lockRrel, Rc1);
        // The backup is an extrapolation and the game moves the vehicle in uneven steps, so allow for the vehicle's own turn per frame.
        const float jang = matAngle(Rc1, g_refExt);
        const bool jump = g_kRescale > 0 || jang > 0.0105f + 2.0f * (g_cabDR > 0.0f ? g_cabDR : 0.0f);
        if (eye == 0) g_lockDbg[1] = jang * 57.29578f;
        if (jump) {
            float Rrt[9];
            m3tr(g_lockRrel, Rrt);
            m3mul(g_refExt, Rrt, Rcb);
        }
        if (eye == 0) { g_camJump = jump; if (jump) g_camJumpN++; }
        memcpy(Rcb0, Rcb, sizeof Rcb0);
        // v0.9.84: predict the cab for this frame from the game steps instead of carrying it on the game camera minus the head-coupling
        // estimate. On a repeated frame the cab has not moved (last measured pose exact); on a game step it moved one step (the last
        // step's turn). The game camera's place in the cab follows from its real turn against the cab (orbit about its pivot), so
        // neither the coupling estimate nor the 60/72 Hz pattern enters the eye position or the view rotation.
        // v0.9.85: this frame's cab from this frame's part rows when they are already uploaded (no prediction needed)
        static unsigned long long cfF = ~0ull;
        static bool cfOk = false;
        static float cfR[9], cfG[3];
        if (cfF != g_frame) {
            cfF = g_frame;
            int nU = 0;
            cfOk = g_refLost == 0 && cabNowSolve(cfR, cfG, nU);
            if (cfOk) g_cfHit++; else g_cfMiss++;
            if (cfOk) { memcpy(g_cabNowR, cfR, sizeof g_cabNowR); memcpy(g_cabNowG, cfG, sizeof g_cabNowG); g_cabNowF = g_frame; }
            static int nLog = 0;
            if ((g_cfHit + g_cfMiss) % 900 == 0 && nLog < 40) {
                nLog++;
                logf("cab lock: this frame's cab parts available at the camera in %llu of %llu frames (%d of %d parts used now)", g_cfHit, g_cfHit + g_cfMiss, nU, g_cfN);
            }
        }
        if (!jump && cfOk) {
            float Rrt[9], Rt2[9];
            memcpy(tkR, cfR, sizeof tkR);
            for (int i = 0; i < 3; i++) tkD[i] = cfG[i] + tkR[i * 3 + 0] * g_lockO[0] + tkR[i * 3 + 1] * g_lockO[1] + tkR[i * 3 + 2] * g_lockO[2];
            m3tr(g_lockRrel, Rrt);
            m3mul(tkR, Rrt, Rt2);
            tkOk = matAngle(Rt2, Rcb0) < 0.035f;
            if (tkOk) { memcpy(Rcb, Rt2, sizeof Rt2); cfUsed = true; }
            else {
                static int nBad = 0;
                if (nBad++ < 10) logf("cab lock: this frame's cab parts are %.1f deg off the game camera; not used", matAngle(Rt2, Rcb0) * 57.2958f);
            }
        }
        if (!tkOk && !jump && g_tkValid && g_tkFwdOk && g_refLost == 0) {
            if (g_tickNow && g_tkDROk) m3mul(g_tkDR, g_cabMeasR, tkR); else memcpy(tkR, g_cabMeasR, sizeof tkR);
            float pos[3] = {g_tkPos[0], g_tkPos[1], g_tkPos[2]};
            if (g_tickNow) {
                float fP[3], uP[3];
                for (int k = 0; k < 3; k++) {
                    fP[k] = tkR[0 * 3 + k] * g_tkFwdFrame[0] + tkR[1 * 3 + k] * g_tkFwdFrame[1] + tkR[2 * 3 + k] * g_tkFwdFrame[2];
                    uP[k] = tkR[1 * 3 + k];
                }
                const float du = fP[0] * uP[0] + fP[1] * uP[1] + fP[2] * uP[2];
                for (int k = 0; k < 3; k++) fP[k] -= du * uP[k];
                const float l = std::sqrt(fP[0] * fP[0] + fP[1] * fP[1] + fP[2] * fP[2]);
                if (l > 0.2f) for (int k = 0; k < 3; k++) pos[k] -= g_pivR * (fP[k] / l - g_tkFwdP[k]);  // camera = C - pivR * forward
            }
            for (int i = 0; i < 3; i++)
                tkD[i] = tkR[i * 3 + 0] * (g_lockO[0] - pos[0]) + tkR[i * 3 + 1] * (g_lockO[1] - pos[1]) + tkR[i * 3 + 2] * (g_lockO[2] - pos[2]);
            float Rrt[9], Rt2[9];
            m3tr(g_lockRrel, Rrt);
            m3mul(tkR, Rrt, Rt2);  // the game camera this cab implies (head coupling removed)
            tkOk = matAngle(Rt2, Rcb0) < 0.035f;  // within 2 deg of the carried pose, else something is off: keep the carried pose
            if (tkOk) memcpy(Rcb, Rt2, sizeof Rt2);
            if (tkOk && g_cabNowF != g_frame) {  // v0.10.1: the predicted cab for this frame (its rows are not uploaded yet)
                memcpy(g_cabNowR, tkR, sizeof g_cabNowR);
                for (int i = 0; i < 3; i++) g_cabNowG[i] = -(tkR[i * 3] * pos[0] + tkR[i * 3 + 1] * pos[1] + tkR[i * 3 + 2] * pos[2]);
                g_cabNowF = g_frame;
            }
            {
                static int nBad = 0;
                static unsigned long long lastBad = 0;
                if (!tkOk && nBad < 20 && g_frame - lastBad > 900) { nBad++; lastBad = g_frame; logf("cab lock: step prediction off by %.1f deg against the game camera; carried pose used", matAngle(Rt2, Rcb0) * 57.2958f); }
            }
        }
        // v0.9.81: the game camera carries the cab into this frame only as well as the head-coupling estimate removes the injected turn.
        // The game smooths injected mouse movement, so while the head speeds up or slows down the estimate is a fraction of a degree off
        // and the view wobbled (+-0.4 deg on fast head turns, vehicle standing still). While the cab itself hardly turns, the measured
        // cab pose (last frame's parts; nothing to extrapolate then) is exact, so use it; blend back to the carried pose as the vehicle
        // turns (there the measured pose steps unevenly, see "No prediction" above).
        static float wMeas = 0.0f;
        static unsigned long long wMeasF = ~0ull;
        if (eye == 0 && wMeasF != g_frame) {  // v0.9.84: once per frame (this runs for every camera block)
            wMeasF = g_frame;
            // v0.9.83: full weight up to 0.0012 rad/frame (~5 deg/s: a loader at idle jitters ~0.03 deg/frame and that pulled the weight
            // down to 0.67), none from 0.003 (~13 deg/s); only with a fresh measurement
            const float tgt = (g_cabDR >= 0.0f && g_refLost == 0) ? clampf((0.003f - g_cabDR) / 0.0018f, 0.0f, 1.0f) : 0.0f;
            wMeas += (tgt > wMeas ? 0.04f : 0.3f) * (tgt - wMeas);  // back to the carried pose quickly when the vehicle starts turning
            g_lockDbgW = wMeas;
        }
        if (!jump && wMeas > 0.001f && !cfUsed) {
            float Rrt[9], Rm[9], qa[4], qb[4];
            m3tr(g_lockRrel, Rrt);
            m3mul(g_refExt, Rrt, Rm);
            matToQuat(Rcb, qa);
            matToQuat(Rm, qb);
            if (qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3] < 0.0f) for (int k = 0; k < 4; k++) qb[k] = -qb[k];
            for (int k = 0; k < 4; k++) qa[k] = (1.0f - wMeas) * qa[k] + wMeas * qb[k];
            quatNormalize(qa);
            quatToMat(qa, Rcb);
        }
    }
    if (g_rotLock && g_inVeh && g_lockUse && g_cplMode == 2) {
        // Cab rotation lock: view rotation = cab orientation * slow camera-in-cab average. The game camera (turned by the head
        // coupling, only needed for culling) no longer decides what you see, so coupling errors and lag cannot turn the world.
        float Ro[9], Rb[9];
        quatToMat(g_lockQoff, Ro);
        m3mul(Rcb, g_lockRrel, g_refPred.R);  // the cab now
        if (g_cabLevel) {
            // v0.9.86: the game's cockpit camera keeps whatever up/down tilt it had (mouse, last vehicle): 15-22 deg down against the cab
            // after getting in, until you get out and in again. The headset adds its own pitch on top, so the cab looked tilted, and
            // turning the head sideways turned that tilt into a roll the wrong way. Keep only the heading of the camera in the cab:
            // forward levelled against the cab's up axis (the part axis closest to world up, so the view still tilts with the cab).
            // v0.9.87: the cab's up axis is chosen once when the lock (re)starts and then kept. Choosing it every frame switched axes
            // when the vehicle tilted past 30 deg, and the view jumped ~28 deg and back.
            static float upC[3] = {0, 1, 0};
            static unsigned long long upF = 0;
            static unsigned upGen = 0;
            // v0.9.93: also when the cab reference part changed. Right after getting into the dozer the lock took a small part
            // (up = its y axis), lost it and 10 frames later took the main cab part (up = its z axis) with no 30-frame pause, so
            // the old part's up axis was kept and the view was levelled against a sideways axis: tilted 90 deg.
            if (g_frame > upF + 30 || upGen != g_cabRefGen) {  // lock just started (or came back after a pause, or a new reference part)
                upGen = g_cabRefGen;
                const float *Rw = g_refPred.R;
                float u[3] = {Rw[3], Rw[4], Rw[5]};  // world up in the cab part frame (row 1 of world <- cab)
                int bk = 0;
                for (int k = 1; k < 3; k++) if (std::fabs(u[k]) > std::fabs(u[bk])) bk = k;
                if (std::fabs(u[bk]) > 0.866f) { const float sg = u[bk] > 0.0f ? 1.0f : -1.0f; u[0] = u[1] = u[2] = 0.0f; u[bk] = sg; }  // within 30 deg: the cab's own axis
                memcpy(upC, u, sizeof upC);
                logf("cab lock: cab up axis %s (%.2f %.2f %.2f in the cab part frame)", std::fabs(u[bk]) == 1.0f ? "taken from the cab" : "taken from the world (cab tilted at lock-in)", u[0], u[1], u[2]);
            }
            upF = g_frame;
            const float up[3] = {upC[0], upC[1], upC[2]};
            const float bz[3] = {Ro[2], Ro[5], Ro[8]};  // camera back axis in the cab frame
            const float d = bz[0] * up[0] + bz[1] * up[1] + bz[2] * up[2];
            float z[3] = {bz[0] - d * up[0], bz[1] - d * up[1], bz[2] - d * up[2]};
            const float zl = std::sqrt(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
            if (zl > 0.2f) {
                for (int k = 0; k < 3; k++) z[k] /= zl;
                const float x[3] = {up[1] * z[2] - up[2] * z[1], up[2] * z[0] - up[0] * z[2], up[0] * z[1] - up[1] * z[0]};
                for (int k = 0; k < 3; k++) { Ro[k * 3 + 0] = x[k]; Ro[k * 3 + 1] = up[k]; Ro[k * 3 + 2] = z[k]; }
                if (g_seatSnapReq) {
                    // v0.9.89: face the cab's forward: the cab part's horizontal axis closest to where the camera looks (the parts are
                    // boxes lined up with the vehicle), whatever the game camera's own heading in the cab was.
                    g_seatSnapReq = false;
                    float bz[3] = {z[0], z[1], z[2]}, bd = -2.0f;
                    for (int a = 0; a < 3; a++)
                        for (int sg = -1; sg <= 1; sg += 2) {
                            float c[3] = {0, 0, 0};
                            c[a] = (float)sg;
                            const float cu = c[0] * up[0] + c[1] * up[1] + c[2] * up[2];
                            for (int k = 0; k < 3; k++) c[k] -= cu * up[k];
                            const float cl = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
                            if (cl < 0.5f) continue;  // the up axis itself
                            for (int k = 0; k < 3; k++) c[k] /= cl;
                            const float dd = c[0] * z[0] + c[1] * z[1] + c[2] * z[2];
                            if (dd > bd) { bd = dd; memcpy(bz, c, sizeof bz); }
                        }
                    const float nx[3] = {up[1] * bz[2] - up[2] * bz[1], up[2] * bz[0] - up[0] * bz[2], up[0] * bz[1] - up[1] * bz[0]};
                    for (int k = 0; k < 3; k++) { Ro[k * 3 + 0] = nx[k]; Ro[k * 3 + 1] = up[k]; Ro[k * 3 + 2] = bz[k]; }
                    matToQuat(Ro, g_lockQoff);
                    g_qoffHold = true;
                    logf("seat snap: view faces the cab's forward (game camera was %.1f deg to the side of it)", std::acos(clampf(bd, -1.0f, 1.0f)) * 57.2958f);
                }
                if (eye == 0) {
                    static int nLog = 0;
                    static float lastTilt = 0.0f;
                    const float tilt = std::asin(clampf(d, -1.0f, 1.0f)) * 57.2958f;
                    if (std::fabs(tilt - lastTilt) > 3.0f && nLog < 30) { nLog++; lastTilt = tilt; logf("cab lock: game camera tilted %.1f deg in the cab; view kept level with the cab", tilt); }
                }
            }
        }
        m3mul(g_refPred.R, Ro, Rb);  // world <- camera
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) Vg[i][j] = Rb[j * 3 + i];
        if (eye == 0) g_rotLockOn = true;
    }
    if (eye == 0) for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) g_viewVg[i * 3 + j] = Vg[i][j];
    if (g_inVeh && g_cplMode == 2 && !g_fpValid) {
        float fwd, up;
        seatOffset(fwd, up);
        float seatW[3];  // in the world, along the cab
        for (int j = 0; j < 3; j++) seatW[j] = Vg[1][j] * up - Vg[2][j] * fwd;
        cabHorizon(Vg, eye);
        for (int i = 0; i < 3; i++) ev[i] += Vg[i][0] * seatW[0] + Vg[i][1] * seatW[1] + Vg[i][2] * seatW[2];
    }  // along the cab (with the rotation lock), not along the head; -z is forward
    double swaySpot[3];
    bool swayKnown = false;
    if (g_inVeh && g_lockUse) {  // cockpit position lock: hold the eye at the camera's slow-average spot in the cab (removes shake and sway)
        for (int j = 0; j < 3; j++) dp[j] = 0.0f;  // the lock's spot already includes the swing-back
        float dW[3];  // lock offset in world axes (it is kept in the game camera's axes)
        for (int i = 0; i < 3; i++) dW[i] = Rcb0[i * 3 + 0] * g_lockD[0] + Rcb0[i * 3 + 1] * g_lockD[1] + Rcb0[i * 3 + 2] * g_lockD[2];
        if (tkOk) {  // v0.9.84: the step-predicted eye, unless it is far (5 cm) from the carried one
            const float ex = tkD[0] - dW[0], ey = tkD[1] - dW[1], ez = tkD[2] - dW[2];
            if (ex * ex + ey * ey + ez * ez < 0.0025f) memcpy(dW, tkD, sizeof dW);
            else tkOk = false;
        }
        if (eye == 0) g_lockDbgT = (tkOk ? 1.0f : 0.0f) + (g_tickNow ? 2.0f : 0.0f) + (cfUsed && tkOk ? 4.0f : 0.0f);
        // v0.9.82: g_lockD is the eye spot as an offset from LAST frame's game camera. With head coupling the camera swings in the cab
        // (a few mm per frame), so the eye trailed it by a frame; the game moves its camera at 60 Hz, and on the repeated frames (every
        // 6th at 72 Hz) the trailing vanished: a 1.6 mm jump and 2.4 mm back, 12 times a second, seen as judder of the cab (not of the
        // far scenery). While the vehicle stands still, place the eye from the measured cab instead (nothing to carry then).
        static float wPos = 0.0f;
        static unsigned long long wPosF = ~0ull;
        if (eye == 0 && wPosF != g_frame) {
            wPosF = g_frame;
            const float tgt = g_refLost == 0 ? clampf((0.4f - g_cabSpdE) / 0.3f, 0.0f, 1.0f) * clampf((0.2f - g_cabTurnE) / 0.12f, 0.0f, 1.0f) : 0.0f;  // v0.9.83: full up to 0.1 m/s and 0.08 rad/s
            wPos += (tgt > wPos ? 0.04f : 0.3f) * (tgt - wPos);
            g_lockDbgP = wPos;
        }
        if (wPos > 0.001f && !(cfUsed && tkOk)) {
            for (int i = 0; i < 3; i++) {
                const float eW = g_cabMeasT[i] + g_cabMeasR[i * 3 + 0] * g_lockO[0] + g_cabMeasR[i * 3 + 1] * g_lockO[1] + g_cabMeasR[i * 3 + 2] * g_lockO[2];
                dW[i] = (1.0f - wPos) * dW[i] + wPos * (eW - f[64 + i]);
            }
        }
        for (int i = 0; i < 3; i++) {
            float acc = 0;
            for (int j = 0; j < 3; j++) acc += Vg[i][j] * dW[j];
            ev[i] += acc;
        }
        for (int i = 0; i < 3; i++) swaySpot[i] = (double)f[64 + i] + dW[i];
        swayKnown = true;
        if (eye == 0) { g_lockDbg[0] = g_camJump ? 2.0f : 1.0f; g_lockDbg[2] = g_lockD[0]; g_lockDbg[3] = g_lockD[1]; g_lockDbg[4] = g_lockD[2]; }
    }
    if (g_cabSway > 0 && g_inVeh && g_cplMode == 2 && !g_fpValid) {
        float o[3];
        cabSway(swayKnown ? swaySpot : nullptr, eye, o);
        for (int i = 0; i < 3; i++) ev[i] += Vg[i][0] * o[0] + Vg[i][1] * o[1] + Vg[i][2] * o[2];
    }
    {   // pitch offset: tilt the game camera about its own right axis by the pitch offset
        const float alpha = (g_pitchOff + (g_fpValid ? g_fpPitch : 0.0f)) * (float)(kPi / 180.0) + (g_fpValid ? g_fpOverS : 0.0f);
        if (std::fabs(alpha) > 1e-4f) {
            const float c = std::cos(alpha), sn = std::sin(alpha);
            for (int j = 0; j < 3; j++) {
                const float r1 = Vg[1][j], r2 = Vg[2][j];
                Vg[1][j] = c * r1 + sn * r2;
                Vg[2][j] = -sn * r1 + c * r2;
            }
        }
    }
    if (std::fabs(g_rollOff) > 1e-3f) {  // horizon roll: turn the camera about its own forward axis (positive: the view turns clockwise)
        const float be = g_rollOff * (float)(kPi / 180.0), c = std::cos(be), sn = std::sin(be);
        for (int j = 0; j < 3; j++) {
            const float r0 = Vg[0][j], r1 = Vg[1][j];
            Vg[0][j] = c * r0 + sn * r1;
            Vg[1][j] = -sn * r0 + c * r1;
        }
    }
    if (!g_fpValid && (dp[0] != 0.0f || dp[1] != 0.0f || dp[2] != 0.0f))
        for (int i = 0; i < 3; i++) {
            float acc = 0;
            for (int j = 0; j < 3; j++) acc += Vg[i][j] * dp[j];
            ev[i] += acc;
        }
    if (g_fpValid)  // move the eye from the chase camera to the head: world offset fpP, in the (levelled) camera frame
        for (int i = 0; i < 3; i++) {
            float acc = 0;
            for (int j = 0; j < 3; j++) acc += Vg[i][j] * fpP[j];
            ev[i] += acc;
        }
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            float acc = 0;
            for (int k = 0; k < 3; k++) acc += Qr[k * 3 + i] * Vg[k][j];
            Ve[i][j] = acc;
        }
    for (int i = 0; i < 3; i++) {
        float acc = 0;
        for (int k = 0; k < 3; k++) acc += Qr[k * 3 + i] * ev[k];
        t[i] = -acc;
    }
    float a, c, sx, sy;
    frustumParams(eye, a, c, sx, sy);
    const float nearP = f[14];

    memcpy(g_M, f, sizeof g_M);  // original M, for validating per-draw MVPs
    float M[16];
    for (int j = 0; j < 3; j++) {
        M[4 * j + 0] = a * Ve[0][j] - sx * Ve[2][j];
        M[4 * j + 1] = c * Ve[1][j] - sy * Ve[2][j];
        M[4 * j + 2] = 0.0f;
        M[4 * j + 3] = -Ve[2][j];
    }
    M[12] = a * t[0] - sx * t[2]; M[13] = c * t[1] - sy * t[2]; M[14] = nearP; M[15] = -t[2];
    memcpy(g_Mnew, M, sizeof M);

    for (int i = 0; i < 3; i++) {  // camera world position += Vg^T * e
        float acc = 0;
        for (int k = 0; k < 3; k++) acc += Vg[k][i] * ev[k];
        if (patchCamPos && eye == 0) {
            float a2 = 0;
            for (int k = 0; k < 3; k++) a2 += Vg[k][i] * (ev[k] - ev0[k]);
            g_eyeBase[i] = f[64 + i] + a2;
        }
        if (patchCamPos) f[64 + i] += acc;
        if (!patchCamPos) g_eyeOffW[eye & 1][i] = acc;  // depthless passes (post) move camWorld themselves and draw no water
        g_vwOff[eye & 1][i] = acc;  // v0.10.0: for placing things in the game world on compositor layers
    }
    {   // v0.10.0: this eye's view and the headset pose it was rendered for (world <-> headset for the music player in the cab)
        const int e = eye & 1;
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) g_vwVe[e][i * 3 + j] = Ve[i][j];
        const vrxr::Eye &xe = vrxr::eye(e);
        memcpy(g_vwEyeP[e], xe.p, sizeof g_vwEyeP[e]);
        memcpy(g_vwEyeQ[e], xe.q, sizeof g_vwEyeQ[e]);
        g_vwFrame[e] = g_frame;
    }
    memcpy(f, M, sizeof M);                                                         // view-projection
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) f[48 + 4 * j + i] = Ve[i][j];                    // view rotation
    // Floats 16..31 are the game's invViewProj, but its shaders (water, sky, outlines) only cast rays with columns 0, 1 and 3 and
    // divide by their w, which the game's finite far plane keeps non-zero. The exact inverse of this eye's infinite-far matrix
    // has w = 0 there (v0.9.50 wrote it: NaN outlines turned vehicles and trees black), so only the ray basis is replaced.
    for (int j = 0; j < 3; j++) { f[28 + j] = -Ve[2][j] - (sx / a) * Ve[0][j] - (sy / c) * Ve[1][j]; f[16 + j] = Ve[0][j] / a; f[20 + j] = Ve[1][j] / c; }  // centre ray, ray basis
    if (!patchCamPos) {
        air::eyeDistance(f, t);
        static int nTold = 0;
        static float told = 0.0f;
        if (eye == 0 && nTold < 6 && std::fabs(t[2] - told) > 0.25f) { nTold++; told = t[2]; logf("looks: distances are the eye's, %.2f m from the game camera's", -t[2]); }
    }
    g_haveM = true;
    return true;
}

// Per-draw block (240 bytes): floats 0..15 = baked MVP = M * Model, floats 16..31 = Model (camera-relative).
static bool drawBlockMatchesM(const float *f) {
    float mag = 0.0f, err = 0.0f;
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) {
            float acc = 0.0f;
            for (int j = 0; j < 4; j++) acc += g_M[4 * j + r] * f[16 + 4 * c + j];
            err = std::fmax(err, std::fabs(acc - f[4 * c + r]));
            mag = std::fmax(mag, std::fabs(f[4 * c + r]));
        }
    return err <= 1e-3f + 1e-4f * mag;
}

static bool patchDrawBlock(float *f) {
    if (!g_haveM || !drawBlockMatchesM(f)) return false;
    for (int k = 0; k < 4; k++) f[12 + k] -= g_D[k];
    return true;
}

// Full game: the vehicle body is drawn by part_vs from a storage buffer of 96-byte rows (3x4 transform, rows; camera-relative
// translation, then colour data), so its pieces never show up as 240-byte draw blocks and the cab lock only saw a few loose
// parts (levers, the loader boom, the dump bed) and drifted with them. The rows are read as the game uploads them: the buffer
// bound while the part block is pushed is the row buffer, uploads into it are remembered by transfer buffer, and that transfer
// buffer's bytes are copied when the game unmaps it the next time. The rows near the camera feed the cab lock like draw blocks.
struct TbSpan { Uint32 lo = 0xffffffffu, hi = 0; std::vector<unsigned char> snap; Uint32 snapLo = 0; bool snapOk = false; int phase = -1; };  // phase: where its 96-byte rows begin, -2: nowhere in particular
static std::unordered_map<SDL_GPUTransferBuffer *, void *> g_tbPtr;     // mapped transfer buffers
static std::unordered_map<SDL_GPUTransferBuffer *, TbSpan> g_tbPart;    // transfer buffers that feed the part rows
static transfer::Sizes g_tbSize;                                        // every transfer buffer of the game
// The game draws parts from more than one row buffer in a frame (two in the full game), so each is tracked on its own.
struct PartBuf {
    SDL_GPUBuffer *b = nullptr; std::vector<float> rows; unsigned long long frame = 0, fed = ~0ull;
    unsigned long long used = 0;  // v0.9.95: last frame a part block was drawn from this buffer
    // per row: where the camera sits in the row's own frame, how fast that point moves (m per frame, smoothed), samples
    std::vector<float> pc, rate; std::vector<int> nS; size_t nRows = 0;
};
static float g_partThr = 0.0035f;  // eye-point rate (m per frame) under which a part row counts as cab
// v0.9.95: the game makes new row buffers as you drive around the map (8 by frame ~9100 in a 90 Hz test). Only the first 8 were
// ever tracked, so from then on the cab's rows were not read: no exact cab pose for this frame ("0 of 0 parts used now") and the
// view fell back to the step prediction, which turns unevenly. A new buffer now takes the slot unused for longest (over 2 s).
static const int PB_MAX = 16;
static PartBuf g_pb[PB_MAX];
static int g_pbN = 0;
static SDL_GPUBuffer *g_lastVsb = nullptr;
static int g_partNear = 0;
static PartBuf *partBufFind(SDL_GPUBuffer *b) { for (int i = 0; i < g_pbN; i++) if (g_pb[i].b == b) return &g_pb[i]; return nullptr; }
// v0.9.85: the cab pose (world <- cab, position relative to this frame's game camera) from the cab group's rows uploaded THIS frame.
// Each row gives a cab pose through its member's fixed place in the cab; the estimates must agree (0.2 deg, 1.2 cm) with their
// average, else nothing is returned and the caller keeps the prediction.
static bool cabNowSolve(float Rout[9], float gout[3], int &nUsed) {
    nUsed = 0;
    if (g_cfN < 3) return false;
    static float q[48][4], gg[48][3];
    float qref[4] = {0, 0, 0, 0};
    int n = 0;
    for (int k = 0; k < g_cfN; k++) {
        const CabRow &cr = g_cfRows[k];
        if (cr.buf < 0 || cr.buf >= g_pbN || cr.m < 0 || cr.m >= g_memN) continue;
        const PartBuf &pb = g_pb[cr.buf];
        if (pb.frame != g_frame || (size_t)(cr.row + 1) * 24 > pb.rows.size()) continue;  // not uploaded yet this frame
        const CabMember &mb = g_mem[cr.m];
        if (mb.off) continue;
        const float *r = &pb.rows[(size_t)cr.row * 24];
        float l[3], R[9];
        for (int j = 0; j < 3; j++) l[j] = std::sqrt(r[j] * r[j] + r[4 + j] * r[4 + j] + r[8 + j] * r[8 + j]);
        if (std::fabs(l[0] - mb.l) >= 0.005f * mb.l || l[1] < 0.01f || l[2] < 0.01f) continue;  // another part sits in this row now
        for (int j = 0; j < 3; j++) { R[j * 3 + 0] = r[4 * j + 0] / l[0]; R[j * 3 + 1] = r[4 * j + 1] / l[1]; R[j * 3 + 2] = r[4 * j + 2] / l[2]; }
        const float t[3] = {r[3], r[7], r[11]};
        float Rmt[9], Rc[9];
        m3tr(mb.Rm, Rmt);
        m3mul(R, Rmt, Rc);
        if (matAngle(Rc, g_cabMeasR) >= 0.07f) continue;  // far from last frame's cab (4 deg): not this part
        matToQuat(Rc, q[n]);
        if (n == 0) memcpy(qref, q[0], sizeof qref);
        else if (q[n][0] * qref[0] + q[n][1] * qref[1] + q[n][2] * qref[2] + q[n][3] * qref[3] < 0.0f) for (int c = 0; c < 4; c++) q[n][c] = -q[n][c];
        for (int c = 0; c < 3; c++) gg[n][c] = t[c] - (Rc[c * 3 + 0] * mb.o[0] + Rc[c * 3 + 1] * mb.o[1] + Rc[c * 3 + 2] * mb.o[2]);
        n++;
    }
    if (n < 3 || n * 2 < g_cfN) return false;
    float qa[4] = {0, 0, 0, 0}, ga[3] = {0, 0, 0};
    for (int i = 0; i < n; i++) { for (int c = 0; c < 4; c++) qa[c] += q[i][c]; for (int c = 0; c < 3; c++) ga[c] += gg[i][c]; }
    quatNormalize(qa);
    for (int c = 0; c < 3; c++) ga[c] /= (float)n;
    for (int i = 0; i < n; i++) {
        const float d = std::fabs(q[i][0] * qa[0] + q[i][1] * qa[1] + q[i][2] * qa[2] + q[i][3] * qa[3]);
        const float ang = 2.0f * std::acos(d > 1.0f ? 1.0f : d);
        const float dx = gg[i][0] - ga[0], dy = gg[i][1] - ga[1], dz = gg[i][2] - ga[2];
        if (ang > 0.0035f || dx * dx + dy * dy + dz * dz > 0.012f * 0.012f) return false;
    }
    quatToMat(qa, Rout);
    memcpy(gout, ga, sizeof ga);
    nUsed = n;
    return true;
}
static void labSample(const float *f);
static void partFeed(PartBuf &pb) {  // once per frame and buffer, at its first part draw: rows near the camera become cab lock candidates
    if (pb.fed == g_frame) return;
    pb.fed = g_frame;
    if (pb.frame + 1 < g_frame || pb.rows.empty()) return;  // not uploaded this frame (or the last)
    const int before = g_labN;
    float f[32];
    const size_t n = pb.rows.size() / 24;
    // Excavator: its upper body turns on the tracks, and the tracks' rows used to win the cab lock while the game camera swung
    // round with the cab, so the view drifted. In a vehicle only rows the camera stays put in (the eye point in the row's own
    // frame) are fed: tracks under a swinging cab, a loader's other half, wheels, booms and buckets move against the eye.
    if (pb.nRows != n) { pb.nRows = n; pb.pc.assign(n * 3, 0.0f); pb.rate.assign(n, 0.05f); pb.nS.assign(n, 0); }
    int nNear = 0, nSteady = 0;
    static unsigned char skip[4096];
    for (size_t i = 0; i < n && i < 4096; i++) {
        skip[i] = 1;
        const float *r = &pb.rows[i * 24];
        const float tx = r[3], ty = r[7], tz = r[11];
        if (!(tx * tx + ty * ty + tz * tz < 25.0f * 25.0f)) { pb.nS[i] = 0; continue; }
        nNear++;
        float pc[3];
        for (int j = 0; j < 3; j++) {
            const float cx = r[j], cy = r[4 + j], cz = r[8 + j], l2 = cx * cx + cy * cy + cz * cz;
            pc[j] = l2 > 1e-8f ? -(cx * tx + cy * ty + cz * tz) / l2 : 0.0f;
        }
        float *q = &pb.pc[i * 3];
        if (pb.nS[i] > 0) {
            const float dx = pc[0] - q[0], dy = pc[1] - q[1], dz = pc[2] - q[2];
            const float dm = std::fmin(0.05f, std::sqrt(dx * dx + dy * dy + dz * dz));
            pb.rate[i] = pb.nS[i] == 1 ? dm : 0.8f * pb.rate[i] + 0.2f * dm;
        }
        q[0] = pc[0]; q[1] = pc[1]; q[2] = pc[2];
        if (pb.nS[i] < 1000) pb.nS[i]++;
        skip[i] = 2;  // near, rate updated
    }
    // The game camera is not rigid in every cab: while an excavator swings it slides ~0.75 m/s inside the cab (its rotation is
    // smoothed and the position follows it), so a fixed limit threw the cab out with the tracks (which move 5 m/s or more
    // against the eye). Steady is relative to the steadiest parts: under 2.5x the 15th percentile of the near rows' rates.
    static float rs[4096];
    int nr = 0;
    for (size_t i = 0; i < n && i < 4096; i++) if (skip[i] == 2 && pb.nS[i] >= 5) rs[nr++] = pb.rate[i];
    float thr = 0.0035f;
    if (nr >= 4) {
        const int k = nr * 15 / 100;
        std::nth_element(rs, rs + k, rs + nr);
        thr = std::fmax(0.0035f, std::fmin(0.03f, 2.5f * rs[k]));
    }
    // Excavator: the cab and the track frame both move ~0.8 m/s against the eye while it swings; only the track links and the
    // arm run far faster. Keep both frames (the cab lock tells them apart by which one turns with the camera).
    if (vehEffective() == 4) thr = 0.03f;
    g_partThr = thr;
    for (size_t i = 0; i < n && i < 4096; i++) {
        if (skip[i] != 2) continue;
        skip[i] = 1;
        const float *r = &pb.rows[i * 24];
        const bool steady = pb.nS[i] >= 5 && pb.rate[i] < thr;
        if (steady) nSteady++;
        if (!g_inVeh || steady) skip[i] = 0;
    }
    // No steady row at all is more likely the rows being reordered than the whole machine moving against the eye: feed them all.
    const bool allSkip = g_inVeh && nNear > 0 && nSteady == 0;
    static int loggedF = 0;
    if (g_inVeh && loggedF < 24 && (g_frame % 450) == 0 && nNear > 0) {
        loggedF++;
        logf("part rows: buffer %d, %d near rows, %d move against the eye point (over %.2f m/s) and are left out of the cab lock%s", (int)(&pb - g_pb) + 1, nNear,
             nNear - nSteady, thr * 90.0f, allSkip ? " (none steady: all used)" : "");
    }
    // nearest rows first: the candidate list holds 256, and the game lists the undercarriage before the cab
    static int ordF[4096];
    int nf = 0;
    for (size_t i = 0; i < n && i < 4096; i++) if (!(skip[i] && !(allSkip && pb.nS[i] > 0))) ordF[nf++] = (int)i;
    std::sort(ordF, ordF + nf, [&pb](int x, int y) {
        const float *a = &pb.rows[(size_t)x * 24], *b = &pb.rows[(size_t)y * 24];
        return a[3] * a[3] + a[7] * a[7] + a[11] * a[11] < b[3] * b[3] + b[7] * b[7] + b[11] * b[11];
    });
    for (int oi = 0; oi < nf; oi++) {
        const size_t i = (size_t)ordF[oi];
        const float *r = &pb.rows[i * 24];
        const float tx = r[3], ty = r[7], tz = r[11];
        // columns of the 3x3: column j = (row0[j], row1[j], row2[j])
        for (int j = 0; j < 3; j++) { f[16 + 4 * j + 0] = r[j]; f[16 + 4 * j + 1] = r[4 + j]; f[16 + 4 * j + 2] = r[8 + j]; f[16 + 4 * j + 3] = 0.0f; }
        f[28] = tx; f[29] = ty; f[30] = tz; f[31] = 1.0f;
        g_labBuf = (int)(&pb - g_pb); g_labRow = (int)i;
        labSample(f);
        g_labBuf = g_labRow = -1;
    }
    g_partNear = g_labN - before;
    static int logged = 0;
    if (logged < 6 && g_partNear > 0 && (g_frame % 600) == 0) { logged++; logf("part rows: buffer %d, %zu rows uploaded, %d near the camera used by the cab lock", (int)(&pb - g_pb) + 1, n, g_partNear); }
}

// Full game: vehicle / machine parts (part_vs) are drawn instanced with their own 80-byte block {viewProj, uint4 base} in
// vertex slot 0. Its viewProj is a copy of the camera's; replace it with this eye's. (The shadow variant carries a light
// matrix, which does not match and is left alone.)
static bool patchPartBlockXR(float *f) {
    if (!g_haveM) return false;
    float err = 0.0f, mag = 0.0f;
    for (int k = 0; k < 16; k++) { err = std::fmax(err, std::fabs(f[k] - g_M[k])); mag = std::fmax(mag, std::fabs(g_M[k])); }
    const bool ok = err <= 1e-4f + 1e-5f * mag;
    static int logged = 0;
    if (logged < 2 && (ok || logged == 0)) {
        logged = ok ? 2 : 1;
        logf("part block (80 bytes): viewProj %s the camera's (max difference %.6f)", ok ? "matches" : "does NOT match", err);
    }
    if (!ok) return false;
    PartBuf *pb = g_lastVsb ? partBufFind(g_lastVsb) : nullptr;
    if (g_lastVsb && !pb) {
        if (g_pbN < PB_MAX) { pb = &g_pb[g_pbN++]; pb->b = g_lastVsb; logf("part rows: row buffer %d (%p) found", g_pbN, (void *)g_lastVsb); }
        else {
            int old = 0;
            for (int i = 1; i < g_pbN; i++) if (g_pb[i].used < g_pb[old].used) old = i;
            if (g_pb[old].used + 180 < g_frame) {
                static int nLog = 0;
                if (nLog++ < 40) logf("part rows: row buffer %p takes slot %d (its buffer unused for %llu frames)", (void *)g_lastVsb, old + 1, g_frame - g_pb[old].used);
                g_pb[old] = PartBuf();
                pb = &g_pb[old];
                pb->b = g_lastVsb;
                g_cfN = 0;  // the cab group's rows may point into that slot; set again by the next cab solve
            }
        }
    }
    if (pb) pb->used = g_frame;
    if (pb && ((g_xrOk && g_xrFrameValid) || observeOnly()) && g_eye == 0) partFeed(*pb);
    memcpy(f, g_Mnew, 16 * sizeof(float));
    return true;
}
static bool patchDrawBlockXR(float *f) {
    if (!g_haveM || !drawBlockMatchesM(f)) return false;
    float out[16];
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) {
            float acc = 0.0f;
            for (int j = 0; j < 4; j++) acc += g_Mnew[4 * j + r] * f[16 + 4 * c + j];
            out[4 * c + r] = acc;
        }
    memcpy(f, out, sizeof out);
    return true;
}

// ---------------------------------------------------------------------------
// Both eyes every frame: scene-sized render passes are recorded (all state-setting and draw calls, deep-copied, with
// the ORIGINAL uniform data) while the game renders the left eye normally. At the game's final swapchain blit the same
// passes are replayed with the right-eye camera patched in, and the result is blitted to the right eye texture.
// ---------------------------------------------------------------------------
enum : uint8_t {
    OP_PIPE, OP_VP, OP_SCISSOR, OP_BLEND, OP_STENCIL, OP_VBUF, OP_IBUF, OP_SAMP_V, OP_SAMP_F, OP_STEX_V, OP_STEX_F,
    OP_SBUF_V, OP_SBUF_F, OP_DRAW, OP_DRAWI, OP_DRAWIND, OP_DRAWIIND, OP_PUSH_V, OP_PUSH_F
};
struct RecOp {
    uint8_t op;
    uint32_t a, b, c, d, e;
    void *p;
    uint32_t off, n;
};
struct RecPass {
    SDL_GPUColorTargetInfo col[8]{};
    Uint32 ncol = 0;
    bool hasDepth = false;
    SDL_GPUDepthStencilTargetInfo ds{};
    std::vector<RecOp> ops;
    std::vector<unsigned char> arena;
    int rear = 0;  // v1.1.6-test1: 1 = the mirror pass, 2 = its lighting pass, drawn again for the reverse camera (not for the right eye)
};
static std::vector<RecPass> g_replay;
static std::unordered_map<void *, int> g_recByPass;
static void *g_recPassPtr = nullptr;
static int g_recIdx = -1;
static bool g_dual = false, g_replayOk = false;
static unsigned g_statPasses = 0, g_statOps = 0;
static std::unordered_map<SDL_GPUTexture *, SDL_GPUTextureCreateInfo> g_texCI;  // how each texture was created
static std::unordered_map<SDL_GPUTexture *, SDL_GPUTexture *> g_clone;          // render target -> right-eye twin
static unsigned g_cloneLogged = 0;
// Right-eye twin of a texture the scene passes render into (created on first use). Textures that are only read
// (shadow maps, probes, material textures) have no twin and are shared by both eyes.
static SDL_GPUTexture *cloneOf(SDL_GPUTexture *t, bool create) {
    if (!t) return t;
    auto it = g_clone.find(t);
    if (it != g_clone.end()) return it->second;
    if (!create || !g_device) return t;
    auto ci = g_texCI.find(t);
    if (ci == g_texCI.end()) return t;
    SDL_GPUTextureCreateInfo info = ci->second;
    info.props = 0;
    SDL_GPUTexture *c = g_real.SDL_CreateGPUTexture(g_device, &info);
    if (!c) { logf("right-eye twin: creating a %ux%u texture failed", info.width, info.height); return t; }
    g_clone[t] = c;
    if (g_cloneLogged++ < 40) logf("right-eye twin of %p -> %p (%ux%u fmt=%d)", (void *)t, (void *)c, info.width, info.height, (int)info.format);
    return c;
}

static RecOp &recOp(RecPass &rp, uint8_t op) {
    rp.ops.emplace_back();
    RecOp &o = rp.ops.back();
    memset(&o, 0, sizeof o);
    o.op = op;
    return o;
}
static uint32_t arenaPut(RecPass &rp, const void *p, size_t n) {
    const uint32_t off = (uint32_t)rp.arena.size();
    if (p && n) rp.arena.insert(rp.arena.end(), (const unsigned char *)p, (const unsigned char *)p + n);
    return off;
}
static RecPass *recFor(void *pass) {  // lock held
    if (pass == g_recPassPtr && g_recIdx >= 0 && g_recIdx < (int)g_replay.size()) return &g_replay[g_recIdx];
    auto it = g_recByPass.find(pass);
    if (it == g_recByPass.end() || it->second >= (int)g_replay.size()) return nullptr;
    g_recPassPtr = pass;
    g_recIdx = it->second;
    return &g_replay[g_recIdx];
}
static void recArr(void *pass, uint8_t op, Uint32 first, const void *data, Uint32 n, size_t elem) {
    if (!g_dual || n > 16) return;
    Lock l;
    RecPass *rp = recFor(pass);
    if (!rp) return;
    RecOp &o = recOp(*rp, op);
    o.a = first;
    o.n = n;
    o.off = arenaPut(*rp, data, n * elem);
}
static void recPush(void *cmd, int stage, Uint32 slot, const void *data, Uint32 len) {  // lock held
    if (slot >= 4 || len > 65536 || !data) return;
    CmdState &cs = g_cmd[cmd];
    cs.last[stage][slot].assign((const unsigned char *)data, (const unsigned char *)data + len);
    if (cs.recIdx >= 0 && cs.recIdx < (int)g_replay.size()) {
        RecPass &rp = g_replay[cs.recIdx];
        RecOp &o = recOp(rp, stage ? OP_PUSH_F : OP_PUSH_V);
        o.a = slot;
        o.n = len;
        o.off = arenaPut(rp, data, len);
    }
}

// v1.0.22: the vehicle mirrors (see mirror_math.h). The game reflects its own camera's position, which knows nothing of the head,
// so the picture in a mirror stood still when you moved. A mirror pass (square colour target with depth, before the scene) is
// recognised by looking along the normal of a mirror the game drew in the last frame; its matrices are changed, and the same
// change goes into the block the mirror glass is drawn with (384 bytes: 3 view-projections, centres, normals, two axes).
struct MirrorSeen { float n[3]; double k; };
static MirrorSeen g_mirSeen[3];                            // the mirrors drawn last, from the glass block
static int g_mirSeenN = 0;
static unsigned long long g_mirSeenF = 0;
struct MirrorPass { float m[16], mNew[16]; mirrors::Shear s; };
static MirrorPass g_mirPass[3];                            // this frame's changed passes
static int g_mirPassN = 0, g_mirCur = -1;                  // g_mirCur: the one being rendered
static unsigned long long g_mirPassF = 0;
static bool sameMatrix(const float *a, const float *b) {
    float err = 0.0f, mag = 0.0f;
    for (int i = 0; i < 16; i++) { err = std::fmax(err, std::fabs(a[i] - b[i])); mag = std::fmax(mag, std::fabs(b[i])); }
    return err <= 1e-4f + 1e-5f * mag;
}
static bool mirrorOffset(double (&o)[3]) {  // the middle of the two eyes from the game camera, as rendered in the last frame
    for (int e = 0; e < 2; e++)
        if (g_vwFrame[e] == ~0ull || g_frame - g_vwFrame[e] > 2) return false;
    for (int i = 0; i < 3; i++) o[i] = 0.5 * ((double)g_vwOff[0][i] + g_vwOff[1][i]);
    return true;
}
static bool rcOwnView(const float *f);
static bool mirrorBlock(float *f, Uint32 len) {  // a uniform block pushed in a pass that is not the scene; true = changed
    if (g_mirPassF != g_frame) { g_mirPassF = g_frame; g_mirPassN = 0; g_mirCur = -1; }
    if (isCamLen(len)) {
        g_mirCur = -1;
        if (rcOwnView(f)) return false;  // the reverse camera's own pass is no mirror
        for (int i = 0; i < g_mirPassN && g_mirCur < 0; i++) if (sameMatrix(f, g_mirPass[i].m)) g_mirCur = i;
        if (g_mirCur < 0) {
            if (!isCameraBlock(f) || g_mirPassN >= 3 || g_mirSeenN == 0 || g_frame - g_mirSeenF > 2) return false;
            const double n[3] = {f[3], f[7], f[11]};
            int best = -1;
            double dot = 0.97;
            for (int i = 0; i < g_mirSeenN; i++) {
                const double v = n[0] * g_mirSeen[i].n[0] + n[1] * g_mirSeen[i].n[1] + n[2] * g_mirSeen[i].n[2];
                if (v > dot) { dot = v; best = i; }
            }
            double o[3];
            if (best < 0 || !mirrorOffset(o)) return false;
            const mirrors::Shear s = mirrors::shearFor(n, -f[15] / (1.0 + g_mirSeen[best].k), o);
            if (!s.valid) return false;
            g_mirCur = g_mirPassN++;
            MirrorPass &p = g_mirPass[g_mirCur];
            memcpy(p.m, f, sizeof p.m);
            mirrors::viewProj(f, s, p.mNew);
            p.s = s;
            static int nLog = 0;
            if (nLog < 10 && (nLog < 2 || (g_frame % 900) == 0)) {
                nLog++;
                logf("mirror: %d of %d, eye %.2f m from the glass, head %.2f %.2f %.2f m from the game camera, width factor %.2f", best + 1, g_mirSeenN,
                     f[15] / (1.0 + g_mirSeen[best].k) + o[0] * n[0] + o[1] * n[1] + o[2] * n[2], o[0], o[1], o[2], 1.0 / g_mirSeen[best].k);
            }
        }
        const MirrorPass &p = g_mirPass[g_mirCur];
        float inv[16];
        mirrors::invViewProj(f + 16, p.s, inv);
        memcpy(f, p.mNew, sizeof p.mNew);
        memcpy(f + 16, inv, sizeof inv);
        return true;
    }
    if (g_mirCur < 0) return false;
    const MirrorPass &p = g_mirPass[g_mirCur];
    if (len == 80) {
        if (!sameMatrix(f, p.m)) return false;
        memcpy(f, p.mNew, sizeof p.mNew);
        return true;
    }
    if (len != 240) return false;
    float out[16], err = 0.0f, mag = 0.0f;
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) {
            float was = 0.0f, now = 0.0f;
            for (int j = 0; j < 4; j++) { was += p.m[4 * j + r] * f[16 + 4 * c + j]; now += p.mNew[4 * j + r] * f[16 + 4 * c + j]; }
            err = std::fmax(err, std::fabs(was - f[4 * c + r]));
            mag = std::fmax(mag, std::fabs(f[4 * c + r]));
            out[4 * c + r] = now;
        }
    if (err > 1e-3f + 1e-4f * mag) return false;
    memcpy(f, out, sizeof out);
    return true;
}
// The block the mirror glass is drawn with, in the scene pass (both eyes): remembers the mirrors, and puts in the matrices the
// mirror passes were really rendered with.
static bool mirrorGlass(float *f, bool learn) {
    const float *c = f + 48, *n = f + 60;
    if (learn) {
        MirrorSeen seen[3];
        int k = 0;
        for (int i = 0; i < 3; i++) {
            const float *ni = n + 4 * i;
            if (c[4 * i + 3] < 0.5f || std::fabs(ni[0] * ni[0] + ni[1] * ni[1] + ni[2] * ni[2] - 1.0f) > 0.02f) continue;
            const double w = mirrors::widthFactor(f + 16 * i, c + 4 * i, ni);
            if (!(w > 0.02 && w < 1.5)) continue;
            memcpy(seen[k].n, ni, sizeof seen[k].n);
            seen[k++].k = w;
        }
        memcpy(g_mirSeen, seen, sizeof seen);
        g_mirSeenN = k;
        g_mirSeenF = g_frame;
    }
    if (g_mirPassF != g_frame) return false;
    bool any = false;
    for (int i = 0; i < 3; i++)
        for (int p = 0; p < g_mirPassN; p++)
            if (c[4 * i + 3] > 0.5f && sameMatrix(f + 16 * i, g_mirPass[p].m)) { memcpy(f + 16 * i, g_mirPass[p].mNew, 16 * sizeof(float)); any = true; break; }
    return any;
}

// ---------------------------------------------------------------------------------------------------------------------------
// v1.1.6-test1: the reverse / parking camera. The game draws its mirror picture in a small square pass with depth, then lights it
// in a pass without depth (both read the same camera block). When wanted, both are recorded like the scene passes and drawn
// again right after the game's own, into our own bigger textures, with a camera behind the vehicle looking back and down
// (rear_cam.h). The pass is one the game draws for our own entry in its mirror list, so it holds everything the camera sees;
// without that entry only what the game draws for its mirrors can show up.
// The picture is read back (two frames late, no waiting) and shown as a quad layer like the music card.
// ---------------------------------------------------------------------------------------------------------------------------
static void musCab(float R[9], float G[3]);
static bool musCabOk();
static int panelCurItem();
static bool rcTabOpen();
static void rcCabUpdate();
static bool g_rcWant = false;          // record this frame's mirror passes for the reverse camera
static bool g_rcSaveReq = false;       // save the picture (menu)
static Uint64 g_rcCapFrom = ~0ull;     // first frame whose pushes were captured (the replay restores them afterwards)
static std::unordered_map<SDL_GPUTexture *, SDL_GPUTexture *> g_rcClone;  // the game's mirror targets -> ours
static SDL_GPUTexture *g_rcOut = nullptr, *g_rcGameOut = nullptr;          // the finished picture: ours, the game's
static int g_rcDepthPass = -1;         // g_passes index of this frame's recorded mirror pass (its lighting pass comes right after)
static rearcam::Cam g_rcCam, g_rcCamF;  // the rear camera, and the same turned left-right (whichever keeps the game's winding)
static const rearcam::Cam *g_rcUse = &g_rcCam;
static Uint64 g_rcCamFrame = ~0ull;
static float g_rcCurM[16];
static bool g_rcHaveCur = false;
static rearcam::Reverse g_rcRev;
// v1.1.6-test2: the camera is also one of the game's own mirror views (gamedata/mirror_list), so the game picks everything it sees.
static int g_rcSlot = -1;              // our entry in this frame's mirror list, -1: none (then the first mirror's objects are replayed)
static int g_rcDepthSeen = 0;          // mirror passes begun this frame
static float g_rcInjVp[16];            // the view-projection the game got for it
static int g_rcFrameCur = -1;          // the player's vehicle's, with its pose now; -1: g_rcRear's estimate serves
static float g_rcFrameO[3], g_rcFrameF[3][3];
static float g_rcLow = -1e9f;           // the lowest the camera may be (cab's frame)
static float g_rcShift[3] = {0, 0, 0};  // from the camera's kept place to the cab part followed now
static rearcam::RearBody g_rcRear;     // the vehicle's rear section (articulated vehicles)
static std::vector<rearcam::RearPart> g_rcParts;
static bool g_rcReversing = false;
struct RcStats { unsigned frames = 0, own = 0, mirrorPasses = 0, replays = 0, draws = 0, cams = 0, d240 = 0, miss240 = 0, d80 = 0, pictures = 0, water = 0, cells = 0; };
static RcStats g_rcSt;
struct RcDl { SDL_GPUTransferBuffer *tb = nullptr; Uint64 frame = ~0ull; Uint32 w = 0, h = 0, pitch = 0; SDL_GPUTextureFormat fmt = SDL_GPU_TEXTUREFORMAT_INVALID; Uint32 size = 0; };
static RcDl g_rcDl[3];
static std::vector<uint8_t> g_rcPix;   // the picture shown (RGBA8)
static Uint32 g_rcPixW = 0, g_rcPixH = 0;
static Uint64 g_rcPixFrame = ~0ull;

static Uint32 rcBpp(SDL_GPUTextureFormat f) {
    switch (f) {
        case SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT: return 8;
        case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM: case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB:
        case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM: case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB: return 4;
        default: return 0;
    }
}
// The game's picture (half floats, see rearcam::Tone) -> bytes as the game would show them, with this vehicle's picture settings.
static void rcConvert(const Uint8 *px, Uint32 w, Uint32 h, Uint32 pitch, SDL_GPUTextureFormat f, bool flip, const RcSet &r, const rearcam::Tone &game, std::vector<uint8_t> &out) {
    static std::mutex mx;  // the tables inside: the picture thread and the menu's Save share them
    std::lock_guard<std::mutex> lk(mx);
    out.resize((size_t)w * h * 4);
    if (f == SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT) {
        rearcam::Tone t = game;
        t.bright = r.bright / 100.0f;
        t.gamma = r.gamma;
        t.contrast = r.contrast / 100.0f;
        t.sat = r.sat / 100.0f;
        rearcam::tonePicture(px, w, h, pitch, t, flip, out.data());
        return;
    }
    const bool bgra = f == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM || f == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
    for (Uint32 y = 0; y < h; y++) {
        const Uint8 *r = px + (size_t)y * pitch;
        for (Uint32 x = 0; x < w; x++, r += 4) {
            uint8_t *o = &out[((size_t)y * w + (flip ? w - 1 - x : x)) * 4];
            o[0] = bgra ? r[2] : r[0]; o[1] = r[1]; o[2] = bgra ? r[0] : r[2]; o[3] = 255;
        }
    }
}
// The conversion takes about a millisecond, so it has its own thread: the game thread copies the picture and takes the result a
// frame later.
struct RcJob {
    std::vector<uint8_t> raw, out;
    Uint32 w = 0, h = 0, pitch = 0;
    SDL_GPUTextureFormat fmt = SDL_GPU_TEXTUREFORMAT_INVALID;
    Uint64 frame = 0;
    RcSet set;
    rearcam::Tone tone;
    float show = 1.0f;  // 1 .. 0: fading out
};
static RcJob g_rcJob;                    // owned by the game thread in states 0 and 2, by the picture thread in state 1
static std::atomic<int> g_rcJobSt{0};    // 0 free, 1 to convert, 2 done
static HANDLE g_rcJobEv = nullptr;
static DWORD WINAPI rcPictureThread(LPVOID) {
    for (;;) {
        WaitForSingleObject(g_rcJobEv, INFINITE);
        if (g_rcJobSt.load(std::memory_order_acquire) != 1) continue;
        RcJob &j = g_rcJob;
        rcConvert(j.raw.data(), j.w, j.h, j.pitch, j.fmt, j.set.flip != 0, j.set, j.tone, j.out);
        if (g_rcFrameOn) {
            static rearcam::Bezel bezel;  // this thread only
            bezel.set(j.w, j.h, j.set.W, j.set.H);
            bezel.draw(j.out.data());
        }
        if (j.show < 1.0f) {
            const unsigned k = (unsigned)(j.show * 256.0f);
            for (size_t i = 3; i < j.out.size(); i += 4) j.out[i] = (uint8_t)(j.out[i] * k >> 8);
        }
        g_rcJobSt.store(2, std::memory_order_release);
    }
}
static SDL_GPUTexture *rcCloneOf(SDL_GPUTexture *t, bool create) {
    if (!t) return t;
    auto it = g_rcClone.find(t);
    if (it != g_rcClone.end()) return it->second;
    if (!create || !g_device) return t;
    auto ci = g_texCI.find(t);
    if (ci == g_texCI.end()) return t;
    SDL_GPUTextureCreateInfo info = ci->second;
    info.props = 0;
    if (info.width == info.height) info.width = info.height = (Uint32)g_rcRes;
    SDL_GPUTexture *c = g_real.SDL_CreateGPUTexture(g_device, &info);
    if (!c) { logf("reverse camera: creating a %ux%u texture failed", info.width, info.height); return t; }
    g_rcClone[t] = c;
    logf("reverse camera: texture %p (%ux%u fmt=%d) -> ours %ux%u", (void *)t, ci->second.width, ci->second.height, (int)info.format, info.width, info.height);
    return c;
}
// The rear camera as the cab stands now (camera relative), behind the vehicle's rear section. G: the cab part, bk: the way the
// camera looks back. False = not now.
static bool rcMake(float fov, rearcam::Cam &out, float G[3], float bk[3]) {
    if (!g_rcHaveP || !g_lockInit || !musCabOk()) return false;
    float R[9], Rv[9];
    musCab(R, G);
    m3mul(R, g_simC, Rv);  // world <- vehicle: columns right, up, back
    const RcSet &r = rcS();
    float p[3] = {r.side, r.up, r.back}, right[3], back[3], upA[3] = {0.0f, 1.0f, 0.0f};
    if (g_rcFrameCur >= 0 && g_rcFrameCur < (int)g_rcFrames.size()) {  // fixed to the rear frame: place, heading, tilt and roll
        g_rcFrames[g_rcFrameCur].carry(g_rcFrameO, g_rcFrameF, p);
        memcpy(right, g_rcFrameF[0], sizeof right);
        memcpy(upA, g_rcFrameF[1], sizeof upA);
        memcpy(back, g_rcFrameF[2], sizeof back);
    } else {
        for (int i = 0; i < 3; i++) p[i] += g_rcShift[i];
        g_rcRear.apply(p, right, back);
    }
    if (p[1] < g_rcLow) {
        static int nLog = 0;
        static Uint64 lastF = 0;
        if (g_frame - lastF > 900 && nLog < 10) { nLog++; logf("reverse camera: its place is %.2f m lower than the vehicle's lowest part allows, raised", g_rcLow - p[1]); }
        lastF = g_frame;
        p[1] = g_rcLow;
    }
    rearcam::turn(right, back, r.yaw);
    float rt[3], up[3], pos[3];
    for (int i = 0; i < 3; i++) {
        rt[i] = Rv[i * 3] * right[0] + Rv[i * 3 + 1] * right[1] + Rv[i * 3 + 2] * right[2];
        up[i] = Rv[i * 3] * upA[0] + Rv[i * 3 + 1] * upA[1] + Rv[i * 3 + 2] * upA[2];
        bk[i] = Rv[i * 3] * back[0] + Rv[i * 3 + 1] * back[1] + Rv[i * 3 + 2] * back[2];
        pos[i] = G[i] + Rv[i * 3] * p[0] + Rv[i * 3 + 1] * p[1] + Rv[i * 3 + 2] * p[2];
    }
    {   // never upside down; what the pose was made of goes to the log
        static float was[2][3] = {};
        static Uint64 wasF = 0;
        static int nLog = 0;
        const float upWas = up[1];
        const bool turned = g_frame - wasF <= 2 && (up[0] * was[0][0] + up[1] * was[0][1] + up[2] * was[0][2] < 0.0f || bk[0] * was[1][0] + bk[1] * was[1][1] + bk[2] * was[1][2] < 0.0f);
        memcpy(was[0], up, sizeof was[0]); memcpy(was[1], bk, sizeof was[1]); wasF = g_frame;
        const bool fixed = rearcam::keepUpright(rt, up, bk);
        if (fixed) for (int i = 0; i < 3; i++) pos[i] = G[i] + rt[i] * p[0] + up[i] * p[1] + bk[i] * p[2];
        if ((turned || fixed) && nLog < 40 && (nLog < 10 || g_frame % 90 == 0)) {
            nLog++;
            logf("reverse camera: %s (up %.2f; cab part axes %.2f %.2f %.2f / %.2f %.2f %.2f / %.2f %.2f %.2f; calibration %.2f %.2f %.2f / %.2f %.2f %.2f / %.2f %.2f %.2f; rear %.0f deg, rear frame %d, up in the cab %.2f %.2f %.2f, pitch %.0f, yaw %.0f)",
                 fixed ? "would be upside down, set upright" : "turned over in one frame", upWas, R[0], R[1], R[2], R[3], R[4], R[5], R[6], R[7], R[8], g_simC[0], g_simC[1], g_simC[2], g_simC[3], g_simC[4], g_simC[5],
                 g_simC[6], g_simC[7], g_simC[8], g_rcRear.angle * 57.2958f, g_rcFrameCur, upA[0], upA[1], upA[2], r.pitch, r.yaw);
        }
    }
    const float side = std::fmax(r.W, r.H);
    out = rearcam::build(pos, rt, up, bk, r.pitch, fov, g_rcPz, g_rcPw, 0.0, r.W / side, r.H / side);
    return out.valid;
}
// The vehicle's parts in the cab's frame: how far the rear section has turned.
static void rcRearSection(const gamedata::MirrorScene &sc) {
    static unsigned owner = 0;
    static Uint64 lastF = 0;
    static int nLog = 0, nDump = 0;
    static bool wasBent = false, dumped = false, said = false, said2 = false;
    static rearcam::RearFrameFinder finder;
    g_rcFrameCur = -1;
    g_rcLow = -1e9f;
    if (sc.owner != owner || g_frame - lastF > 90) { g_rcRear.reset(); finder.reset(); owner = sc.owner; dumped = false; wasBent = false; said = said2 = false; g_rcShift[0] = g_rcShift[1] = g_rcShift[2] = 0.0f; }
    lastF = g_frame;
    if (!sc.owner || !g_lockInit || !musCabOk() || vehEffective() == 4) { g_rcRear.reset(); return; }  // an excavator turns on its tracks
    float R[9], G[3], Rv[9];
    musCab(R, G);
    m3mul(R, g_simC, Rv);
    g_rcParts.clear();
    struct Raw { unsigned type, model, kind; };
    static std::vector<Raw> raw;
    raw.clear();
    for (size_t i = 0; i < sc.partCount; i++) {
        const unsigned char *q = sc.parts + i * gamedata::kPartBytes;
        uint16_t ow;
        memcpy(&ow, q + gamedata::kPartOwner, 2);
        if (ow != sc.owner) continue;
        float ax[12];
        double w[3];
        memcpy(ax, q, sizeof ax);
        memcpy(w, q + gamedata::kPartPosition, sizeof w);
        rearcam::RearPart rp;
        bool ok = true;
        for (int a = 0; a < 3 && ok; a++) {
            const float *v = ax + 4 * a, l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (!(l > 1e-3f && l < 1e3f)) { ok = false; break; }
            for (int k = 0; k < 3; k++) rp.axis[a][k] = (v[0] * Rv[k] + v[1] * Rv[3 + k] + v[2] * Rv[6 + k]) / l;
        }
        if (!ok) continue;
        const float d[3] = {(float)(w[0] - sc.camera[0]) - G[0], (float)(w[1] - sc.camera[1]) - G[1], (float)(w[2] - sc.camera[2]) - G[2]};
        for (int k = 0; k < 3; k++) rp.p[k] = d[0] * Rv[k] + d[1] * Rv[3 + k] + d[2] * Rv[6 + k];
        if (!(std::fabs(rp.p[0]) < 30.0f && std::fabs(rp.p[1]) < 30.0f && std::fabs(rp.p[2]) < 30.0f)) continue;
        uint32_t ty;
        uint16_t mo;
        memcpy(&ty, q + gamedata::kPartType, 4);
        memcpy(&mo, q + gamedata::kPartModel, 2);
        g_rcParts.push_back(rp);
        raw.push_back({ty, mo, q[gamedata::kPartKind]});
    }
    const bool known = g_rcRear.update(g_rcParts);
    g_rcLow = rearcam::lowestPlace(g_rcParts);
    if (!raw.empty()) {
        const int model = raw[0].model;
        int an = -1;
        for (size_t i = 0; i < g_rcAnchors.size(); i++) if (g_rcAnchors[i].model == model && g_rcAnchors[i].count == (int)g_rcParts.size()) an = (int)i;
        for (size_t i = 0; an < 0 && i < g_rcAnchors.size(); i++) if (g_rcAnchors[i].count == (int)g_rcParts.size()) an = (int)i;  // the model number depends on the world
        if (an < 0 && g_rcAnchors.size() < 16) {
            an = (int)g_rcAnchors.size();
            g_rcAnchors.push_back(rearcam::CabAnchor::learn(model, g_rcParts));
            saveSettings();
        }
        const bool placed = an >= 0 && g_rcAnchors[an].shift(g_rcParts, g_rcShift);
        if (!said2) {
            said2 = true;
            logf("reverse camera: vehicle model %d, the cab part followed now is %.2f right, %.2f up, %.2f back of where the camera's place was set%s", model, -g_rcShift[0], -g_rcShift[1], -g_rcShift[2], placed ? "" : " (NOT known)");
        }
        int at = -1;
        for (size_t i = 0; i < g_rcFrames.size(); i++) if (g_rcFrames[i].model == model && g_rcFrames[i].count == (int)g_rcParts.size()) at = (int)i;
        for (size_t i = 0; at < 0 && i < g_rcFrames.size(); i++) if (g_rcFrames[i].pose(g_rcParts, g_rcFrameO, g_rcFrameF)) at = (int)i;
        if (at < 0 && known && g_rcFrames.size() < 16) {
            rearcam::RearFrame f;
            f.model = model;
            if (finder.update(g_rcParts, g_rcRear.angle, f)) {
                for (int k = 0; k < 3; k++) f.ref[k] -= g_rcShift[k];
                at = (int)g_rcFrames.size();
                g_rcFrames.push_back(f);
                saveSettings();
                logf("reverse camera: found the rear frame of vehicle model %d: parts %d to %d of %d, origin %.2f right, %.2f up, %.2f back of the cab part", model, f.index, f.index + f.run - 1, f.count, f.ref[0], f.ref[1], f.ref[2]);
            }
        }
        const bool good = at >= 0 && g_rcFrames[at].pose(g_rcParts, g_rcFrameO, g_rcFrameF);
        if (good) g_rcFrameCur = at;
        if (at >= 0 && !said) {
            said = true;
            logf("reverse camera: %s (vehicle model %d, origin now %.2f right, %.2f up, %.2f back)", good ? "fixed to the rear frame" : "the rear frame is NOT where expected, the estimate serves", model, g_rcFrameO[0], g_rcFrameO[1], g_rcFrameO[2]);
        }
    }
    const bool bent = known && std::fabs(g_rcRear.angle) > (wasBent ? 0.05f : 0.12f);
    if (bent != wasBent && known && nLog++ < 40)
        logf("reverse camera: the rear section %s (%.0f deg to the cab, joint %.1f m behind the cab part%s, %d of %d parts)", bent ? "turns" : "is straight again",
             g_rcRear.angle * 57.2958f, g_rcRear.pivotZ, g_rcRear.pivotKnown ? "" : " (guess)", g_rcRear.parts, (int)g_rcParts.size());
    if (known) wasBent = bent;
    static Uint64 from = 0;
    if (!dumped && from + 600 < g_frame && nDump < 8) {  // one list per vehicle, for checking which parts are the rear section
        dumped = true; nDump++; from = g_frame;
        logf("reverse camera: vehicle %u has %d parts (of %u in the world), rear section %s, %d parts, %.1f deg", sc.owner, (int)g_rcParts.size(), (unsigned)sc.partCount,
             known ? "found" : "not found", g_rcRear.parts, g_rcRear.angle * 57.2958f);
        for (size_t i = 0; i < g_rcParts.size() && i < 60; i++) {
            float a = 0.0f;
            const bool h = rearcam::partHeading(g_rcParts[i], a);
            logf("  part: type %u kind %u model %u at %.2f right, %.2f up, %.2f back, heading %s%.1f", raw[i].type, raw[i].kind, raw[i].model, g_rcParts[i].p[0],
                 g_rcParts[i].p[1], g_rcParts[i].p[2], h ? "" : "none ", h ? a * 57.2958f : 0.0f);
        }
    }
}
// Game thread, while the game picks its mirrors: adds our camera as one more view. A little wider than shown, as the picture is
// drawn with the pose of a moment later.
static std::atomic<unsigned> g_machOwner{0};  // the drawn vehicle's number, for the log
static bool rcFillMirror(const gamedata::MirrorScene &sc, gamedata::ExtraMirror &m) {
    g_machOwner = sc.owner;
    if (!g_rcWant) return false;
    rcRearSection(sc);
    rearcam::Cam c;
    float G[3], bk[3];
    if (!rcMake(std::fmin(rcS().fov + 8.0f, 156.0f), c, G, bk)) return false;
    static double sign = 0.0;  // which way round the game's own mirror cameras are (its pipelines cull by winding)
    if (sc.gameViewProj) {
        sign = rearcam::facing(sc.gameViewProj);
        static int was = -1, nSign = 0;
        const int now = (sign < 0.0 ? 1 : 0) | (rearcam::det(sc.gameViewProj) < 0.0 ? 2 : 0) | (rearcam::facing(c.vp) < 0.0 ? 4 : 0) | (rearcam::det(c.vp) < 0.0 ? 8 : 0);
        if (now != was && nSign < 40) { nSign++; was = now; logf("reverse camera: the game's mirror faces %c (whole matrix %c), ours %c (%c)", now & 1 ? '-' : '+', now & 2 ? '-' : '+', now & 4 ? '-' : '+', now & 8 ? '-' : '+'); }
    }
    if (sign != 0.0 && rearcam::facing(c.vp) * sign < 0.0) for (int k = 0; k < 4; k++) c.vp[k * 4] = -c.vp[k * 4];
    memcpy(m.view, c.view, sizeof m.view);
    memcpy(m.viewProj, c.vp, sizeof m.viewProj);
    rearcam::projectionOf(c.vp, c.view, m.proj);
    memcpy(m.pos, c.pos, sizeof m.pos);
    memcpy(g_rcInjVp, c.vp, sizeof g_rcInjVp);
    static size_t lastN = 99;
    static int nLog = 0;
    if (sc.gameMirrors != lastN && nLog++ < 20) { lastN = sc.gameMirrors; logf("reverse camera: %u game mirrors in view, ours is %s", (unsigned)lastN, lastN < gamedata::kMaxMirrors ? "added" : "NOT added (the game's limit is 3)"); }
    return true;
}
static bool rcOwnView(const float *f) { return g_rcSlot >= 0 && sameMatrix(f, g_rcInjVp); }
static void rcPlaced(int slot) { g_rcSlot = slot; if (slot >= 0) g_rcSt.own++; }
// The rear camera for this frame, from the cab (camera relative, like the game's mirror camera block f). False = not now.
static bool rcBuild(const float *f) {
    if (g_rcCamFrame == g_frame) return g_rcCam.valid;
    g_rcCamFrame = g_frame;
    g_rcCam.valid = false;
    float G[3], bk[3];
    (void)f;
    if (!rcMake(rcS().fov, g_rcCam, G, bk)) return false;
    const float *pos = g_rcCam.pos;
    g_rcCamF = g_rcCam;
    for (int k = 0; k < 4; k++) g_rcCamF.vp[k * 4] = -g_rcCamF.vp[k * 4];
    g_rcCamF.flipped = true;
    g_rcCamF.valid = g_rcCam.valid && rearcam::invert(g_rcCamF.vp, g_rcCamF.inv);
    static int nLog = 0;
    if (nLog < 6 && (nLog < 2 || g_frame % 1800 == 0)) {
        nLog++;
        logf("reverse camera: at %.2f %.2f %.2f from the game camera (cab part at %.2f %.2f %.2f), back axis %.2f %.2f %.2f, %s picture%s",
             pos[0], pos[1], pos[2], G[0], G[1], G[2], bk[0], bk[1], bk[2], g_rcUse->flipped ? "mirror-like (turned left-right)" : "straight",
             g_rcCam.valid ? "" : ", matrices NOT valid");
    }
    return g_rcCam.valid;
}
static void rcPush(SDL_GPUCommandBuffer *cmd, const RecPass &rp, const RecOp &o) {
    float buf[kCamMax / 4];
    const unsigned char *src = rp.arena.data() + o.off;
    const void *use = src;
    const Uint32 n = o.n;
    if (isCamLen(n)) {
        memcpy(buf, src, n);
        if (isCameraBlock(buf) && rcBuild(buf)) {
            g_rcUse = rearcam::facing(g_rcCam.vp) * rearcam::facing(buf) < 0.0 ? &g_rcCamF : &g_rcCam;  // triangles face the way the game's pipelines cull
            memcpy(g_rcCurM, buf, sizeof g_rcCurM);
            g_rcHaveCur = true;
            float vi[16];  // where the game's mirror camera is (camera relative), to move the absolute position along
            rearcam::invertRigid(buf + 48, vi);
            for (int i = 0; i < 3; i++) buf[64 + i] += g_rcUse->pos[i] - vi[12 + i];
            memcpy(buf, g_rcUse->vp, 64);
            memcpy(buf + 16, g_rcUse->inv, 64);
            memcpy(buf + 48, g_rcUse->view, 64);
            use = buf;
            g_rcSt.cams++;
        }
    } else if (n == 240 && g_rcHaveCur) {
        memcpy(buf, src, n);
        float out[16], err = 0.0f, mag = 0.0f;
        for (int c = 0; c < 4; c++)
            for (int r = 0; r < 4; r++) {
                float was = 0.0f, now = 0.0f;
                for (int j = 0; j < 4; j++) { was += g_rcCurM[4 * j + r] * buf[16 + 4 * c + j]; now += g_rcUse->vp[4 * j + r] * buf[16 + 4 * c + j]; }
                err = std::fmax(err, std::fabs(was - buf[4 * c + r]));
                mag = std::fmax(mag, std::fabs(buf[4 * c + r]));
                out[4 * c + r] = now;
            }
        if (err <= 1e-3f + 1e-4f * mag) { memcpy(buf, out, sizeof out); use = buf; g_rcSt.d240++; }
        else g_rcSt.miss240++;
    } else if (n == 80 && o.op == OP_PUSH_V && g_rcHaveCur) {
        memcpy(buf, src, n);
        if (sameMatrix(buf, g_rcCurM)) { memcpy(buf, g_rcUse->vp, 64); use = buf; g_rcSt.d80++; }
    }
    if (o.op == OP_PUSH_V) g_real.SDL_PushGPUVertexUniformData(cmd, o.a, use, n);
    else g_real.SDL_PushGPUFragmentUniformData(cmd, o.a, use, n);
}
// Reads the finished picture back into the next free buffer (copied in the game's command buffer; read two frames later).
static void rcDownload(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *tex) {
    auto ci = g_texCI.find(tex);
    SDL_GPUTextureFormat f = SDL_GPU_TEXTUREFORMAT_INVALID;
    for (auto &kv : g_rcClone) if (kv.second == tex) { auto c2 = g_texCI.find(kv.first); if (c2 != g_texCI.end()) f = c2->second.format; }
    (void)ci;
    const Uint32 bpp = rcBpp(f), w = (Uint32)g_rcRes, h = (Uint32)g_rcRes;
    static bool loggedFmt = false;
    if (!bpp) { if (!loggedFmt) { loggedFmt = true; logf("reverse camera: picture format %d cannot be read back", (int)f); } return; }
    RcDl &d = g_rcDl[g_frame % 3];
    const Uint32 pitch = (w * bpp + 255u) & ~255u, size = pitch * h;
    if (d.tb && d.size != size) { g_real.SDL_ReleaseGPUTransferBuffer(g_device, d.tb); d.tb = nullptr; }
    if (!d.tb) {
        SDL_GPUTransferBufferCreateInfo tci;
        memset(&tci, 0, sizeof tci);
        tci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        tci.size = size;
        d.tb = g_real.SDL_CreateGPUTransferBuffer(g_device, &tci);
        if (!d.tb) return;
        d.size = size;
    }
    SDL_GPUCopyPass *cp = g_real.SDL_BeginGPUCopyPass(cmd);
    if (!cp) return;
    SDL_GPUTextureRegion src;
    memset(&src, 0, sizeof src);
    src.texture = tex;
    src.w = w;
    src.h = h;
    src.d = 1;
    SDL_GPUTextureTransferInfo dst;
    memset(&dst, 0, sizeof dst);
    dst.transfer_buffer = d.tb;
    dst.pixels_per_row = pitch / bpp;
    dst.rows_per_layer = h;
    g_real.SDL_DownloadFromGPUTexture(cp, &src, &dst);
    g_real.SDL_EndGPUCopyPass(cp);
    d.frame = g_frame;
    d.w = w; d.h = h; d.pitch = pitch; d.fmt = f;
}
// Water in the picture (v1.1.6-test4). The game never draws water in its mirrors, so what its scene pass last bound to draw water
// is remembered and used to draw the cells around our camera at the end of our mirror pass.
struct RcWater {
    SDL_GPUGraphicsPipeline *pipe = nullptr;
    SDL_GPUBuffer *vb[8]{}, *fb[8]{};
    SDL_GPUTextureSamplerBinding fs[8]{};
    int nv = 0, nf = 0, ns = 0;
};
static RcWater g_rcWater[2];                       // the plain one, the one for cells with culverts (it also draws plain water)
static SDL_GPUBuffer *g_rcWaterIdx = nullptr, *g_rcWaterList = nullptr;
static SDL_GPUTransferBuffer *g_rcWaterTb = nullptr;
static bool g_rcWaterBad = false;
static const Uint32 kRcCellIdx = 32 * 32 * 6;
static void rcWaterDrop(const void *res) {  // the game releases something: never use it again (lock held)
    if (!res) return;
    for (RcWater &w : g_rcWater) {
        bool hit = w.pipe == res;
        for (int i = 0; i < 8; i++) hit = hit || w.vb[i] == res || w.fb[i] == res || w.fs[i].texture == res;
        if (hit) w = RcWater();
    }
}
static void rcWaterTake(const RecPass &rp) {  // a recorded scene pass, before it is drawn for the right eye (lock held)
    if (g_rcMode <= 0 || !g_rcWaterOn || g_waterInfo.empty() || !rp.hasDepth) return;
    RcWater cur;
    int kind = -1;
    for (const RecOp &o : rp.ops) {
        const unsigned char *d = rp.arena.data() + o.off;
        switch (o.op) {
            case OP_PIPE: {
                cur.pipe = (SDL_GPUGraphicsPipeline *)o.p;
                auto it = g_waterInfo.find(cur.pipe);
                kind = it == g_waterInfo.end() ? -1 : it->second.kind;
                break;
            }
            case OP_SBUF_V: for (uint32_t i = 0; i < o.n && o.a + i < 8; i++) { memcpy(&cur.vb[o.a + i], d + i * sizeof(void *), sizeof(void *)); cur.nv = (std::max)(cur.nv, (int)(o.a + i + 1)); } break;
            case OP_SBUF_F: for (uint32_t i = 0; i < o.n && o.a + i < 8; i++) { memcpy(&cur.fb[o.a + i], d + i * sizeof(void *), sizeof(void *)); cur.nf = (std::max)(cur.nf, (int)(o.a + i + 1)); } break;
            case OP_SAMP_F: for (uint32_t i = 0; i < o.n && o.a + i < 8; i++) { memcpy(&cur.fs[o.a + i], d + i * sizeof cur.fs[0], sizeof cur.fs[0]); cur.ns = (std::max)(cur.ns, (int)(o.a + i + 1)); } break;
            case OP_DRAWI:
                if (kind == 1 || kind == 3) {
                    RcWater w = cur;
                    w.nv = 7; w.nf = kind == 3 ? 3 : 1; w.ns = 1;  // what the shaders use
                    bool ok = true;
                    for (int i = 0; i < w.nv; i++) ok = ok && w.vb[i];
                    for (int i = 0; i < w.nf; i++) ok = ok && w.fb[i];
                    ok = ok && w.fs[0].texture && w.fs[0].sampler;
                    for (int i = w.nv; i < 8; i++) w.vb[i] = nullptr;
                    for (int i = w.nf; i < 8; i++) w.fb[i] = nullptr;
                    for (int i = w.ns; i < 8; i++) w.fs[i] = SDL_GPUTextureSamplerBinding{};
                    if (ok) g_rcWater[kind == 3] = w;
                }
                break;
            default: break;
        }
    }
}
static bool rcWaterFits(const RcWater &w, const RecPass &rp) {  // the mirror pass has the targets the water pipeline was made for
    if (!w.pipe) return false;
    auto it = g_waterInfo.find(w.pipe);
    if (it == g_waterInfo.end()) return false;
    const WaterPipeInfo &wi = it->second;
    bool ok = wi.ncol == rp.ncol && wi.ncol <= 4 && rp.hasDepth;
    for (Uint32 i = 0; ok && i < wi.ncol; i++) { auto c = g_texCI.find(rp.col[i].texture); ok = c != g_texCI.end() && c->second.format == wi.col[i]; }
    if (ok) { auto c = g_texCI.find(rp.ds.texture); ok = c != g_texCI.end() && c->second.format == wi.depth; }
    static bool logged = false;
    if (!ok && !logged) { logged = true; logf("reverse camera: the game's water does not fit the mirror pass (%u targets against %u), left out", (unsigned)wi.ncol, (unsigned)rp.ncol); }
    return ok;
}
// Before our pass: the camera block for the water and the list of cells, uploaded. 0 = no water this time.
static Uint32 rcWaterPrepare(SDL_GPUCommandBuffer *cmd, const RecPass &rp, const RcWater *&use, std::vector<float> &blk) {
    use = nullptr;
    if (!g_rcWaterOn || g_rcWaterBad || rp.rear != 1) return 0;
    for (const RcWater &w : g_rcWater) if (!use && rcWaterFits(w, rp)) use = &w;
    if (!use) return 0;
    blk.clear();
    for (const RecOp &o : rp.ops) {
        if (o.op != OP_PUSH_V || !isCamLen(o.n) || o.n < 133 * 16) continue;
        blk.resize(o.n / 4);
        memcpy(blk.data(), rp.arena.data() + o.off, o.n);
        if (isCameraBlock(blk.data())) break;
        blk.clear();
    }
    if (blk.empty() || !rcBuild(blk.data())) return 0;
    const rearcam::Cam &c = rearcam::facing(g_rcCam.vp) * rearcam::facing(blk.data()) < 0.0 ? g_rcCamF : g_rcCam;  // as rcPush
    static std::vector<unsigned> cells;
    rearcam::waterCells(blk.data(), c.view, c.pos, 70.0f, cells);
    if (cells.empty() || !rearcam::rebase(blk.data(), c.vp, c.view, c.pos)) return 0;
    const Uint32 listMax = 1024 * 4, idxSize = kRcCellIdx * 2 * 2;
    const bool first = !g_rcWaterIdx;
    if (first) {
        SDL_GPUBufferCreateInfo bi;
        memset(&bi, 0, sizeof bi);
        bi.usage = SDL_GPU_BUFFERUSAGE_INDEX;
        bi.size = idxSize;
        g_rcWaterIdx = g_real.SDL_CreateGPUBuffer(g_device, &bi);
        bi.usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
        bi.size = listMax;
        g_rcWaterList = g_real.SDL_CreateGPUBuffer(g_device, &bi);
        SDL_GPUTransferBufferCreateInfo ti;
        memset(&ti, 0, sizeof ti);
        ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        ti.size = listMax + idxSize;
        g_rcWaterTb = g_real.SDL_CreateGPUTransferBuffer(g_device, &ti);
        if (!g_rcWaterIdx || !g_rcWaterList || !g_rcWaterTb) { g_rcWaterBad = true; logf("reverse camera: no buffers for the water"); return 0; }
    }
    unsigned char *m = (unsigned char *)g_real.SDL_MapGPUTransferBuffer(g_device, g_rcWaterTb, true);
    if (!m) { g_rcWaterBad = true; return 0; }
    memcpy(m, cells.data(), cells.size() * 4);
    if (first) {  // 32 x 32 squares, 33 points a row; once in each direction, so one of them faces us whatever the pipeline culls
        Uint16 *ix = (Uint16 *)(m + listMax), *rev = ix + kRcCellIdx;
        for (int z = 0; z < 32; z++)
            for (int x = 0; x < 32; x++) {
                const Uint16 v = (Uint16)(z * 33 + x), t[6] = {v, (Uint16)(v + 33), (Uint16)(v + 1), (Uint16)(v + 1), (Uint16)(v + 33), (Uint16)(v + 34)};
                for (int i = 0; i < 6; i++) { *ix++ = t[i]; *rev++ = t[i < 3 ? 2 - i : 8 - i]; }
            }
    }
    g_real.SDL_UnmapGPUTransferBuffer(g_device, g_rcWaterTb);
    SDL_GPUCopyPass *cp = g_real.SDL_BeginGPUCopyPass(cmd);
    if (!cp) { if (first) g_rcWaterBad = true; return 0; }
    SDL_GPUTransferBufferLocation src{g_rcWaterTb, 0};
    SDL_GPUBufferRegion dst{g_rcWaterList, 0, (Uint32)cells.size() * 4};
    g_real.SDL_UploadToGPUBuffer(cp, &src, &dst, true);
    if (first) {
        src.offset = listMax;
        dst = SDL_GPUBufferRegion{g_rcWaterIdx, 0, idxSize};
        g_real.SDL_UploadToGPUBuffer(cp, &src, &dst, false);
    }
    g_real.SDL_EndGPUCopyPass(cp);
    return (Uint32)cells.size();
}
static void rcWaterDraw(SDL_GPUCommandBuffer *cmd, SDL_GPURenderPass *p, const RcWater &w, const std::vector<float> &blk, Uint32 cells) {
    static const std::vector<unsigned char> noLamps(23568, 0);  // the game's mirrors have no lamps either
    static const Uint32 draw[4] = {0, 0, 0, 0};
    g_real.SDL_BindGPUGraphicsPipeline(p, w.pipe);
    g_real.SDL_PushGPUVertexUniformData(cmd, 0, blk.data(), (Uint32)(blk.size() * 4));
    g_real.SDL_PushGPUVertexUniformData(cmd, 1, draw, sizeof draw);
    g_real.SDL_PushGPUFragmentUniformData(cmd, 0, blk.data(), (Uint32)(blk.size() * 4));
    g_real.SDL_PushGPUFragmentUniformData(cmd, 1, noLamps.data(), (Uint32)noLamps.size());
    SDL_GPUBuffer *vb[8];
    memcpy(vb, w.vb, sizeof vb);
    vb[2] = g_rcWaterList;  // the shader's list of visible cells
    g_real.SDL_BindGPUVertexStorageBuffers(p, 0, vb, (Uint32)w.nv);
    g_real.SDL_BindGPUFragmentSamplers(p, 0, w.fs, (Uint32)w.ns);
    g_real.SDL_BindGPUFragmentStorageBuffers(p, 0, w.fb, (Uint32)w.nf);
    const SDL_GPUBufferBinding ib{g_rcWaterIdx, 0};
    g_real.SDL_BindGPUIndexBuffer(p, &ib, SDL_GPU_INDEXELEMENTSIZE_16BIT);
    g_real.SDL_DrawGPUIndexedPrimitives(p, g_waterInfo[w.pipe].cull ? kRcCellIdx * 2 : kRcCellIdx, cells, 0, 0, 0);
    static bool logged = false;
    if (!logged) { logged = true; logf("reverse camera: water drawn in the picture (%u cells, %s)", (unsigned)cells, &w == &g_rcWater[1] ? "culvert shader" : "plain shader"); }
    g_rcSt.water++;
    g_rcSt.cells += cells;
}
// Draws a recorded mirror pass again with the rear camera (lock held).
static void rcReplay(SDL_GPUCommandBuffer *cmd, RecPass &rp) {
    if (g_frame <= g_rcCapFrom || rp.ncol == 0) return;
    Uint32 srcW = 0;
    { auto ci = g_texCI.find(rp.col[0].texture); if (ci != g_texCI.end()) srcW = ci->second.width; }
    if (!srcW) return;
    const float k = (float)g_rcRes / (float)srcW;
    SDL_GPUColorTargetInfo ct[8];
    memcpy(ct, rp.col, sizeof ct);
    for (Uint32 i = 0; i < rp.ncol && i < 8; i++) {
        ct[i].cycle = false;
        ct[i].texture = rcCloneOf(ct[i].texture, true);
        if (ct[i].resolve_texture) ct[i].resolve_texture = rcCloneOf(ct[i].resolve_texture, true);
    }
    SDL_GPUDepthStencilTargetInfo ds = rp.ds;
    ds.cycle = false;
    if (rp.hasDepth) ds.texture = rcCloneOf(ds.texture, true);
    if (ct[0].texture == rp.col[0].texture) return;  // no texture of our own
    const RcWater *water = nullptr;
    static std::vector<float> waterBlk;
    const Uint32 waterN = rcWaterPrepare(cmd, rp, water, waterBlk);
    SDL_GPURenderPass *p = g_real.SDL_BeginGPURenderPass(cmd, ct, rp.ncol, rp.hasDepth ? &ds : nullptr);
    if (!p) return;
    g_rcHaveCur = false;
    const SDL_GPUViewport full{0.0f, 0.0f, (float)g_rcRes, (float)g_rcRes, 0.0f, 1.0f};
    g_real.SDL_SetGPUViewport(p, &full);
    const SDL_Rect fullR{0, 0, g_rcRes, g_rcRes};
    g_real.SDL_SetGPUScissor(p, &fullR);
    unsigned draws = 0;
    for (const RecOp &o : rp.ops) {
        const unsigned char *d = rp.arena.data() + o.off;
        switch (o.op) {
            case OP_PIPE: g_real.SDL_BindGPUGraphicsPipeline(p, (SDL_GPUGraphicsPipeline *)o.p); break;
            case OP_VP: {  // the game's mirrors may share the texture (one viewport each): our camera fills all of ours
                SDL_GPUViewport v;
                memcpy(&v, d, sizeof v);
                v.x = 0.0f; v.y = 0.0f; v.w = (float)g_rcRes; v.h = (float)g_rcRes;
                g_real.SDL_SetGPUViewport(p, &v);
                break;
            }
            case OP_SCISSOR: g_real.SDL_SetGPUScissor(p, &fullR); break;
            case OP_BLEND: { SDL_FColor c; memcpy(&c, d, sizeof c); g_real.SDL_SetGPUBlendConstants(p, c); break; }
            case OP_STENCIL: g_real.SDL_SetGPUStencilReference(p, (Uint8)o.a); break;
            case OP_VBUF: { SDL_GPUBufferBinding v[16]; memcpy(v, d, o.n * sizeof v[0]); g_real.SDL_BindGPUVertexBuffers(p, o.a, v, o.n); break; }
            case OP_IBUF: { SDL_GPUBufferBinding v; memcpy(&v, d, sizeof v); g_real.SDL_BindGPUIndexBuffer(p, &v, (SDL_GPUIndexElementSize)o.a); break; }
            case OP_SAMP_V:
            case OP_SAMP_F: {
                SDL_GPUTextureSamplerBinding v[16];
                memcpy(v, d, o.n * sizeof v[0]);
                for (uint32_t i = 0; i < o.n; i++) v[i].texture = rcCloneOf(v[i].texture, false);
                if (o.op == OP_SAMP_V) g_real.SDL_BindGPUVertexSamplers(p, o.a, v, o.n);
                else g_real.SDL_BindGPUFragmentSamplers(p, o.a, v, o.n);
                break;
            }
            case OP_STEX_V:
            case OP_STEX_F: {
                SDL_GPUTexture *v[16];
                memcpy(v, d, o.n * sizeof v[0]);
                for (uint32_t i = 0; i < o.n; i++) v[i] = rcCloneOf(v[i], false);
                if (o.op == OP_STEX_V) g_real.SDL_BindGPUVertexStorageTextures(p, o.a, v, o.n);
                else g_real.SDL_BindGPUFragmentStorageTextures(p, o.a, v, o.n);
                break;
            }
            case OP_SBUF_V: { SDL_GPUBuffer *v[16]; memcpy(v, d, o.n * sizeof v[0]); g_real.SDL_BindGPUVertexStorageBuffers(p, o.a, v, o.n); break; }
            case OP_SBUF_F: { SDL_GPUBuffer *v[16]; memcpy(v, d, o.n * sizeof v[0]); g_real.SDL_BindGPUFragmentStorageBuffers(p, o.a, v, o.n); break; }
            case OP_DRAW: g_real.SDL_DrawGPUPrimitives(p, o.a, o.b, o.c, o.d); draws++; break;
            case OP_DRAWI: g_real.SDL_DrawGPUIndexedPrimitives(p, o.a, o.b, o.c, (Sint32)o.d, o.e); draws++; break;
            case OP_DRAWIND: g_real.SDL_DrawGPUPrimitivesIndirect(p, (SDL_GPUBuffer *)o.p, o.a, o.b); draws++; break;
            case OP_DRAWIIND: g_real.SDL_DrawGPUIndexedPrimitivesIndirect(p, (SDL_GPUBuffer *)o.p, o.a, o.b); draws++; break;
            case OP_PUSH_V:
            case OP_PUSH_F: rcPush(cmd, rp, o); break;
            default: break;
        }
    }
    if (waterN && water) { rcWaterDraw(cmd, p, *water, waterBlk, waterN); draws++; }
    g_real.SDL_EndGPURenderPass(p);
    g_rcSt.replays++;
    g_rcSt.draws += draws;
    // the game's own uniform data again, as it sent it
    auto cs = g_cmd.find(cmd);
    if (cs != g_cmd.end())
        for (int st = 0; st < 2; st++)
            for (int sl = 0; sl < 4; sl++) {
                const std::vector<unsigned char> &v = cs->second.sent[st][sl];
                if (v.empty()) continue;
                if (st == 0) g_real.SDL_PushGPUVertexUniformData(cmd, sl, v.data(), (Uint32)v.size());
                else g_real.SDL_PushGPUFragmentUniformData(cmd, sl, v.data(), (Uint32)v.size());
            }
    g_rcOut = ct[0].texture;
    g_rcGameOut = rp.col[0].texture;
    if (rp.rear == 2) rcDownload(cmd, g_rcOut);
}
// Once per frame on the game thread: reversing, what to record next frame, and the newest picture read back.
static void rcFrame() {
    static Uint64 lastF = ~0ull;
    if (lastF == g_frame) return;
    lastF = g_frame;
    {   // reversing: the cab's speed along the vehicle's back axis
        static float prevW[3];
        static double prevT = 0.0;
        static bool havePrev = false;
        const double t = qpcSeconds();
        bool ok = false;
        if (g_lockInit && musCabOk() && havePrev && t - prevT > 0.004) {
            float R[9], G[3], Rv[9];
            musCab(R, G);
            m3mul(R, g_simC, Rv);
            const float v = ((g_refWorld[0] - prevW[0]) * Rv[2] + (g_refWorld[1] - prevW[1]) * Rv[5] + (g_refWorld[2] - prevW[2]) * Rv[8]) / (float)(t - prevT);
            if (std::fabs(v) < 60.0f) { const bool was = g_rcReversing; g_rcReversing = g_rcRev.on(t, v, g_rcStayS); ok = true; if (g_rcReversing != was) logf("reverse camera: %s (%.1f m/s backwards)", g_rcReversing ? "reversing" : "not reversing", g_rcRev.speed); }
        }
        if (!ok && !musCabOk()) { g_rcReversing = false; g_rcRev = rearcam::Reverse(); }
        if (t - prevT > 0.004) { memcpy(prevW, g_refWorld, sizeof prevW); prevT = t; havePrev = true; }
    }
    const bool adjusting = g_panelOpen && rcTabOpen();  // the picture shows while its tab is open
    rcCabUpdate();
    const bool can = g_rcMode > 0 && g_xrOk && !g_flat && g_dual && musCabOk();
    static rearcam::Fade fade;
    static double unknownFrom = -1.0;  // since when the vehicle is not recognised
    if (!musCabOk() || g_rcCabCur >= 0) unknownFrom = -1.0;
    else if (unknownFrom < 0.0) unknownFrom = qpcSeconds();
    bool here = rcS().on != 0;  // switched off in this vehicle: only placing the screen and saving a picture still show it
    if (here && unknownFrom >= 0.0 && qpcSeconds() - unknownFrom < 3.0)  // it may turn out to be one of those: no flash of the picture
        for (const RcCab &q : g_rcCabs) if (!q.s.on) here = false;
    const bool asked = g_rcPlacing || g_rcSaveReq;
    if (!can || (!here && !asked)) fade = rearcam::Fade();  // out of the vehicle or switched off: gone at once
    g_rcShow = fade.level(qpcSeconds(), can && (asked || (here && (g_rcMode == 2 || g_rcReversing || adjusting))), g_rcFadeS);
    const bool want = can && g_rcShow > 0.0f;
    if (g_rcMode > 0 && g_rcCapFrom == ~0ull) g_rcCapFrom = g_frame;
    if (g_rcMode == 0) g_rcCapFrom = ~0ull;
    if (want != g_rcWant) logf("reverse camera: %s", want ? "on" : "off");
    g_rcWant = want;
    if (want) g_rcSt.frames++;
    // newest finished read-back (at least two frames old)
    static Uint64 taken = ~0ull;  // the last picture handed to the picture thread
    if (g_rcJobSt.load(std::memory_order_acquire) == 2) {
        g_rcPix.swap(g_rcJob.out);
        g_rcPixW = g_rcJob.w; g_rcPixH = g_rcJob.h; g_rcPixFrame = g_rcJob.frame;
        g_rcSt.pictures++;
        g_rcJobSt.store(0, std::memory_order_relaxed);
    }
    int best = -1;
    if (g_rcJobSt.load(std::memory_order_acquire) == 0)
        for (int i = 0; i < 3; i++)
            if (g_rcDl[i].tb && g_rcDl[i].frame != ~0ull && g_rcDl[i].frame + 2 <= g_frame && (taken == ~0ull || g_rcDl[i].frame > taken) &&
                (best < 0 || g_rcDl[i].frame > g_rcDl[best].frame)) best = i;
    if (best >= 0 && g_device) {
        RcDl &d = g_rcDl[best];
        const Uint8 *px = (const Uint8 *)g_real.SDL_MapGPUTransferBuffer(g_device, d.tb, false);
        if (px) {
            RcJob &j = g_rcJob;
            j.raw.assign(px, px + (size_t)d.pitch * d.h);
            g_real.SDL_UnmapGPUTransferBuffer(g_device, d.tb);
            j.w = d.w; j.h = d.h; j.pitch = d.pitch; j.fmt = d.fmt; j.frame = taken = d.frame;
            j.set = rcS();
            j.tone = g_rcTone;
            j.show = g_rcShow;
            if (!g_rcJobEv) {
                g_rcJobEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                HANDLE th = CreateThread(nullptr, 0, rcPictureThread, nullptr, 0, nullptr);
                if (th) CloseHandle(th);
            }
            g_rcJobSt.store(1, std::memory_order_release);
            SetEvent(g_rcJobEv);
        }
    }
    if (g_rcPixFrame != ~0ull && g_frame - g_rcPixFrame > 30) g_rcPix.clear();  // no new picture for half a second: hide it
    if (g_rcMode > 0 && g_frame % 1800 == 0 && g_rcSt.frames) {
        logf("reverse camera: %u frames wanted, own view %u, mirror passes %u, replays %u, draws %u, camera blocks %u, objects moved %u (%u not matched), parts %u, pictures %u, water %u (%u cells)",
             g_rcSt.frames, g_rcSt.own, g_rcSt.mirrorPasses, g_rcSt.replays, g_rcSt.draws, g_rcSt.cams, g_rcSt.d240, g_rcSt.miss240, g_rcSt.d80, g_rcSt.pictures, g_rcSt.water, g_rcSt.cells);
        g_rcSt = RcStats();
    }
}
static bool savePng(const std::string &path, const Uint8 *bgra, Uint32 w, Uint32 h);
// Saves our picture and the game's own mirror picture next to the log (menu: Save camera picture).
static void rcSave() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char stamp[64];
    snprintf(stamp, sizeof stamp, "%04d%02d%02d-%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    const std::string base = std::string(g_dir) + "vrprobe_rearcam_" + stamp;
    bool okOurs = false, okGame = false;
    if (!g_rcPix.empty()) {
        std::vector<Uint8> b(g_rcPix.size());
        for (size_t i = 0; i < b.size(); i += 4) { b[i] = g_rcPix[i + 2]; b[i + 1] = g_rcPix[i + 1]; b[i + 2] = g_rcPix[i]; b[i + 3] = g_rcPix[i + 3]; }
        okOurs = savePng(base + ".png", b.data(), g_rcPixW, g_rcPixH);
    }
    SDL_GPUTexture *gt = g_rcGameOut;
    auto ci = gt ? g_texCI.find(gt) : g_texCI.end();
    if (ci != g_texCI.end() && rcBpp(ci->second.format) && g_device) {  // the game's own picture, waited for (one time)
        const Uint32 w = ci->second.width, h = ci->second.height, bpp = rcBpp(ci->second.format), pitch = (w * bpp + 255u) & ~255u;
        SDL_GPUTransferBufferCreateInfo tci;
        memset(&tci, 0, sizeof tci);
        tci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        tci.size = pitch * h;
        SDL_GPUTransferBuffer *tb = g_real.SDL_CreateGPUTransferBuffer(g_device, &tci);
        SDL_GPUCommandBuffer *cmd = tb ? g_real.SDL_AcquireGPUCommandBuffer(g_device) : nullptr;
        if (cmd) {
            SDL_GPUCopyPass *cp = g_real.SDL_BeginGPUCopyPass(cmd);
            SDL_GPUTextureRegion src;
            memset(&src, 0, sizeof src);
            src.texture = gt; src.w = w; src.h = h; src.d = 1;
            SDL_GPUTextureTransferInfo dst;
            memset(&dst, 0, sizeof dst);
            dst.transfer_buffer = tb; dst.pixels_per_row = pitch / bpp; dst.rows_per_layer = h;
            g_real.SDL_DownloadFromGPUTexture(cp, &src, &dst);
            g_real.SDL_EndGPUCopyPass(cp);
            SDL_GPUFence *f = g_real.SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
            if (f) {
                g_real.SDL_WaitForGPUFences(g_device, true, &f, 1);
                g_real.SDL_ReleaseGPUFence(g_device, f);
                const Uint8 *px = (const Uint8 *)g_real.SDL_MapGPUTransferBuffer(g_device, tb, false);
                if (px) {
                    std::vector<uint8_t> rgba;
                    rcConvert(px, w, h, pitch, ci->second.format, false, rcS(), g_rcTone, rgba);
                    g_real.SDL_UnmapGPUTransferBuffer(g_device, tb);
                    for (size_t i = 0; i < rgba.size(); i += 4) std::swap(rgba[i], rgba[i + 2]);
                    okGame = savePng(base + "_game_mirror.png", rgba.data(), w, h);
                }
            }
        }
        if (tb) g_real.SDL_ReleaseGPUTransferBuffer(g_device, tb);
    }
    logf("reverse camera: saved vrprobe_rearcam_%s (ours %s, the game's mirror picture %s); camera %.1f m back, %.1f m up, %.0f deg down, %.0f deg wide, brightness %.0f %%, gamma %.2f, contrast %.0f %%, saturation %.0f %% (cab %d)",
         stamp, okOurs ? "ok" : "none yet", okGame ? "ok" : "none", rcS().back, rcS().up, rcS().pitch, rcS().fov, rcS().bright, rcS().gamma, rcS().contrast, rcS().sat, g_rcCabCur + 1);
    logf("reverse camera: since the last report %u frames wanted, own view %u, mirror passes %u, replays %u, draws %u, camera blocks %u, objects moved %u (%u not matched), parts %u, pictures %u, water %u (%u cells)",
         g_rcSt.frames, g_rcSt.own, g_rcSt.mirrorPasses, g_rcSt.replays, g_rcSt.draws, g_rcSt.cams, g_rcSt.d240, g_rcSt.miss240, g_rcSt.d80, g_rcSt.pictures, g_rcSt.water, g_rcSt.cells);
}

static bool g_replayWater = false;  // the right-eye replay has a water pipeline bound
static void replayPush(SDL_GPUCommandBuffer *cmd, const RecPass &rp, const RecOp &o) {
    float buf[kCamMax / 4];
    const unsigned char *src = rp.arena.data() + o.off;
    const void *use = src;
    if (isCamLen(o.n) || o.n == 240 || (o.n == 80 && o.op == OP_PUSH_V)) {
        memcpy(buf, src, o.n);
        const bool ok = isCamLen(o.n) ? patchCameraBlockXR(buf, 1, !rp.hasDepth) : (o.n == 80 ? patchPartBlockXR(buf) : patchDrawBlockXR(buf));
        if (ok) use = buf;
        if (ok && isCamLen(o.n) && o.op == OP_PUSH_F && o.a == 0) {
            fragCamStore(1, buf, o.n);
            if (g_replayWater) waterBlock(g_fragCam[1].data(), o.n / 4, 1, buf);
            else if (g_replaySky) buf[kCloudCover] = 0.0f;
        }
    }
    if (o.n == 384 && o.op == OP_PUSH_V && o.a == 1 && g_mirHead) {  // the mirror glass
        memcpy(buf, src, o.n);
        if (mirrorGlass(buf, false)) use = buf;
    }
    if (o.op == OP_PUSH_V) g_real.SDL_PushGPUVertexUniformData(cmd, o.a, use, o.n);
    else g_real.SDL_PushGPUFragmentUniformData(cmd, o.a, use, o.n);
}

// Replays one recorded pass for the right eye on the same command buffer, right after the original pass ended (so
// every buffer still holds what the pass used). Lock held.
static void replayOne(SDL_GPUCommandBuffer *cmd, RecPass &rp) {
    const float savedM[16] = {g_M[0], g_M[1], g_M[2], g_M[3], g_M[4], g_M[5], g_M[6], g_M[7],
                              g_M[8], g_M[9], g_M[10], g_M[11], g_M[12], g_M[13], g_M[14], g_M[15]};
    float savedMnew[16];
    memcpy(savedMnew, g_Mnew, sizeof savedMnew);
    const bool savedHave = g_haveM;
    g_haveM = false;

    SDL_GPUColorTargetInfo ct[8];
    memcpy(ct, rp.col, sizeof ct);
    for (Uint32 i = 0; i < rp.ncol && i < 8; i++) {
        ct[i].cycle = false;
        ct[i].texture = cloneOf(ct[i].texture, true);
        if (ct[i].resolve_texture) ct[i].resolve_texture = cloneOf(ct[i].resolve_texture, true);
    }
    SDL_GPUDepthStencilTargetInfo ds = rp.ds;
    ds.cycle = false;
    if (rp.hasDepth) ds.texture = cloneOf(ds.texture, true);
    SDL_GPURenderPass *p = g_real.SDL_BeginGPURenderPass(cmd, ct, rp.ncol, rp.hasDepth ? &ds : nullptr);
    g_replayWater = g_replaySky = false;
    const bool vrsOn = p && rp.hasDepth && vrsActive() && vrxr::vrsImage(1) && g_vrsSet(cmd, vrxr::vrsImage(1)) != 0;
    if (p) {
        for (const RecOp &o : rp.ops) {
            const unsigned char *d = rp.arena.data() + o.off;
            switch (o.op) {
                case OP_PIPE: {
                    g_real.SDL_BindGPUGraphicsPipeline(p, (SDL_GPUGraphicsPipeline *)o.p);
                    if (const SDL_FColor *m = rp.hasDepth ? airMark(o.p) : nullptr) g_real.SDL_SetGPUBlendConstants(p, *m);
                    const bool w = g_waterPipe.count((SDL_GPUGraphicsPipeline *)o.p) != 0;
                    const bool sky = rp.hasDepth && airOwnClouds() && g_skyPipe.count(o.p) != 0;
                    const std::vector<float> &fc = g_fragCam[1];
                    if (!fc.empty() && (w || g_replayWater || sky || g_replaySky)) {
                        float wb[kCamMax / 4];
                        if (w) waterBlock(fc.data(), fc.size(), 1, wb); else memcpy(wb, fc.data(), fc.size() * sizeof(float));
                        if (sky) wb[kCloudCover] = 0.0f;
                        g_real.SDL_PushGPUFragmentUniformData(cmd, 0, wb, (Uint32)(fc.size() * sizeof(float)));
                    }
                    g_replayWater = w;
                    g_replaySky = sky;
                    break;
                }
                case OP_VP: { SDL_GPUViewport v; memcpy(&v, d, sizeof v); g_real.SDL_SetGPUViewport(p, &v); break; }
                case OP_SCISSOR: { SDL_Rect r; memcpy(&r, d, sizeof r); g_real.SDL_SetGPUScissor(p, &r); break; }
                case OP_BLEND: { SDL_FColor c; memcpy(&c, d, sizeof c); g_real.SDL_SetGPUBlendConstants(p, c); break; }
                case OP_STENCIL: g_real.SDL_SetGPUStencilReference(p, (Uint8)o.a); break;
                case OP_VBUF: { SDL_GPUBufferBinding v[16]; memcpy(v, d, o.n * sizeof v[0]); g_real.SDL_BindGPUVertexBuffers(p, o.a, v, o.n); break; }
                case OP_IBUF: { SDL_GPUBufferBinding v; memcpy(&v, d, sizeof v); g_real.SDL_BindGPUIndexBuffer(p, &v, (SDL_GPUIndexElementSize)o.a); break; }
                case OP_SAMP_V:
                case OP_SAMP_F: {
                    SDL_GPUTextureSamplerBinding v[16];
                    memcpy(v, d, o.n * sizeof v[0]);
                    for (uint32_t i = 0; i < o.n; i++) v[i].texture = cloneOf(v[i].texture, false);
                    if (o.op == OP_SAMP_V) g_real.SDL_BindGPUVertexSamplers(p, o.a, v, o.n);
                    else g_real.SDL_BindGPUFragmentSamplers(p, o.a, v, o.n);
                    break;
                }
                case OP_STEX_V:
                case OP_STEX_F: {
                    SDL_GPUTexture *v[16];
                    memcpy(v, d, o.n * sizeof v[0]);
                    for (uint32_t i = 0; i < o.n; i++) v[i] = cloneOf(v[i], false);
                    if (o.op == OP_STEX_V) g_real.SDL_BindGPUVertexStorageTextures(p, o.a, v, o.n);
                    else g_real.SDL_BindGPUFragmentStorageTextures(p, o.a, v, o.n);
                    break;
                }
                case OP_SBUF_V: { SDL_GPUBuffer *v[16]; memcpy(v, d, o.n * sizeof v[0]); g_real.SDL_BindGPUVertexStorageBuffers(p, o.a, v, o.n); break; }
                case OP_SBUF_F: { SDL_GPUBuffer *v[16]; memcpy(v, d, o.n * sizeof v[0]); g_real.SDL_BindGPUFragmentStorageBuffers(p, o.a, v, o.n); break; }
                case OP_DRAW: g_real.SDL_DrawGPUPrimitives(p, o.a, o.b, o.c, o.d); break;
                case OP_DRAWI: g_real.SDL_DrawGPUIndexedPrimitives(p, o.a, o.b, o.c, (Sint32)o.d, o.e); break;
                case OP_DRAWIND: g_real.SDL_DrawGPUPrimitivesIndirect(p, (SDL_GPUBuffer *)o.p, o.a, o.b); break;
                case OP_DRAWIIND: g_real.SDL_DrawGPUIndexedPrimitivesIndirect(p, (SDL_GPUBuffer *)o.p, o.a, o.b); break;
                case OP_PUSH_V:
                case OP_PUSH_F: replayPush(cmd, rp, o); break;
                default: break;
            }
        }
        g_real.SDL_EndGPURenderPass(p);
        if (vrsOn) g_vrsSet(cmd, nullptr);
        g_statPasses++;
        g_statOps += (unsigned)rp.ops.size();
    }

    // Leave the command buffer's uniform state and our matrices exactly as the left eye's stream expects them.
    memcpy(g_M, savedM, sizeof g_M);
    memcpy(g_Mnew, savedMnew, sizeof g_Mnew);
    g_haveM = savedHave;
    g_replayWater = g_replaySky = false;
    auto cs = g_cmd.find(cmd);
    if (cs != g_cmd.end()) cs->second.waterOn = cs->second.skyOn = false;  // slot data below is the plain block again
    if (cs != g_cmd.end())
        for (int st = 0; st < 2; st++)
            for (int sl = 0; sl < 4; sl++) {
                const std::vector<unsigned char> &last = cs->second.last[st][sl];
                if (last.empty()) continue;
                float buf[kCamMax / 4];
                const void *use = last.data();
                if (isCamLen((Uint32)last.size()) || last.size() == 240 || (last.size() == 80 && st == 0)) {
                    memcpy(buf, last.data(), last.size());
                    const bool ok = isCamLen((Uint32)last.size()) ? patchCameraBlockXR(buf, 0, !rp.hasDepth)
                                  : (last.size() == 80 ? patchPartBlockXR(buf) : (g_haveM && patchDrawBlockXR(buf)));
                    if (ok) use = buf;
                }
                if (use == buf && st == 1 && sl == 0 && isCamLen((Uint32)last.size())) fragCamStore(0, buf, (Uint32)last.size());
                if (st == 0) g_real.SDL_PushGPUVertexUniformData(cmd, sl, use, (Uint32)last.size());
                else g_real.SDL_PushGPUFragmentUniformData(cmd, sl, use, (Uint32)last.size());
            }
    memcpy(g_M, savedM, sizeof g_M);
    memcpy(g_Mnew, savedMnew, sizeof g_Mnew);
    g_haveM = savedHave;
    std::vector<unsigned char>().swap(rp.arena);
    std::vector<RecOp>().swap(rp.ops);
}

// v1.1.8-test3: volumetric clouds and water reflections. They go over each eye's picture right after the game's outline pass (before its glow and
// its final colours), from that pass's own inputs: the scene and its normal / distance texture.
struct AirPass { bool on = false; SDL_GPUTexture *target = nullptr, *nd = nullptr, *lit = nullptr; };
static AirPass airLook(const RecPass &rp) {  // before the pass is replayed (that empties it)
    AirPass a;
    if (!g_air.any() || g_airR.failed()) return a;
    if (rp.hasDepth) {  // the scene: which shadow map is bound (the only depth texture its shaders read)
        if (g_airShadowFrame == g_frame) return a;
        for (const RecOp &o : rp.ops) {
            if (o.op != OP_SAMP_F) continue;
            SDL_GPUTextureSamplerBinding v[16];
            memcpy(v, rp.arena.data() + o.off, o.n * sizeof v[0]);
            for (uint32_t i = 0; i < o.n; i++) {
                auto ci = g_texCI.find(v[i].texture);
                if (v[i].texture == rp.ds.texture || ci == g_texCI.end() || !(ci->second.usage & SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET) || !(ci->second.usage & SDL_GPU_TEXTUREUSAGE_SAMPLER)) continue;
                g_airShadow = v[i].texture;
                g_airShadowFrame = g_frame;
                return a;
            }
        }
        return a;
    }
    if (rp.ncol != 1 || g_airFrame == g_frame) return a;
    bool outline = false;
    for (const RecOp &o : rp.ops) {
        if (o.op == OP_PIPE && g_outlinePipe.count(o.p)) outline = true;
        if (o.op == OP_SAMP_F && o.a <= 1 && o.a + o.n > 1) {
            SDL_GPUTextureSamplerBinding v[16];
            memcpy(v, rp.arena.data() + o.off, o.n * sizeof v[0]);
            a.nd = v[1 - o.a].texture;
            if (o.a == 0) a.lit = v[0].texture;
        }
    }
    a.target = rp.col[0].texture;
    a.on = outline && a.nd && a.target && a.nd != a.target;
    return a;
}
static void airDraw(SDL_GPUCommandBuffer *cmd, const AirPass &a) {
    auto ci = g_texCI.find(a.target);
    if (ci == g_texCI.end() || g_fragCam[0].size() != 532 || g_fragCam[1].size() != 532) return;  // the full game's camera block
    static bool told = false;
    if (!g_airR.prepare(g_real, g_device, ci->second.format)) {
        if (g_airR.failed() && !told) { told = true; logf("clouds and water: off, %s (%s)", g_airR.error, g_real.SDL_GetError()); }
        return;
    }
    const float *gc = g_fragCam[0].data();
    static double rainT = 0.0;
    const double t = qpcNow();
    g_rain.frame(rainT > 0.0 ? (float)(qpcToMs(t - rainT) / 1000.0) : 0.0f);
    rainT = t;
    SDL_GPUTexture *shadow = g_airShadowFrame == g_frame ? g_airShadow : nullptr;
    const Uint32 w = ci->second.width, h = ci->second.height;
    const bool water = g_air.water && g_airWaterFrame == g_frame && (ci->second.usage & SDL_GPU_TEXTUREUSAGE_SAMPLER);
    for (int e = 0; e < 2; e++) {
        air::Params p = air::makeParams(g_fragCam[e].data(), g_vwOff[e], g_air, shadow != nullptr, g_cloudLit);
        p.look[1] *= g_rain.now;
        p.look2[1] = g_inVeh && g_cplMode == 2 ? 1.8f : 0.0f;  // from the seat: no sky mirrored in the cab
        // the eye's place in the world, whichever pass pushed the block last (those with depth keep the game camera's): waves and dirt must lie at
        // the same place for both eyes
        for (int i = 0; i < 3; i++) {
            const float at = g_fpCam[i] + g_vwOff[e][i];
            static bool toldAt[2] = {false, false};
            if (!toldAt[e] && std::fabs(at - p.cam[i]) > 0.002f) { toldAt[e] = true; logf("looks: eye %d, the block's position was %.3f m off on axis %d", e, p.cam[i] - at, i); }
            p.cam[i] = at;
        }
        g_airR.draw(g_real, g_device, cmd, e, p, g_air.quality, water, (ci->second.usage & SDL_GPU_TEXTUREUSAGE_SAMPLER) != 0, e ? cloneOf(a.target, false) : a.target, w, h, e ? cloneOf(a.nd, false) : a.nd, shadow, e && a.lit ? cloneOf(a.lit, false) : a.lit);
    }
    g_real.SDL_PushGPUFragmentUniformData(cmd, 0, gc, (Uint32)(g_fragCam[0].size() * sizeof(float)));  // the game's own data back
    g_airFrame = g_frame;
    static unsigned waterFrames = 0;
    if (water && waterFrames++ == 0) logf("water: reflections drawn (reflectivity %.2f, ripples %.2f, quality %d, haze %.5f)", g_air.mirror, g_air.ripples, g_air.quality, gc[80]);
    static bool lookTold = false;
    if (g_air.looks() && !lookTold) {
        lookTold = true;
        const air::Params p = air::makeParams(g_fragCam[0].data(), g_vwOff[0], g_air, shadow != nullptr, g_cloudLit);
        const air::Settings now = g_air.active();
        logf("looks: wet shores %.2f, ground detail %.2f, shine %.2f, light through leaves %.2f, patches %.2f; %s, %u ground, %u machine, %u tree and %u grass pipelines marked%s, shadow map texel %.3f m, depth %.0f m",
             now.shore, now.detail, now.shine, now.leaf, now.patches, g_airR.looksReady() ? "ready" : "NOT ready", (unsigned)g_groundPipe.size(), (unsigned)g_machPipe.size(), (unsigned)g_treePipe.size(), (unsigned)g_grassPipe.size(), a.lit ? "" : ", scene texture NOT found", p.look3[0], p.look2[3]);
    }
    if (g_airDrawn++ == 0 || g_airDrawn % 5400 == 0) {
        Uint32 lw, lh;
        air::lowSize(g_air.quality, w, h, lw, lh);
        logf("clouds and water: %u frames, water in %u; clouds %s at %ux%u for %ux%u (share %.2f, set %+.0f %%, %d layers, shadows %.2f, base %.0f m, %.0f m thick), reflections %s (%.2f, ripples %.2f), shadow map %s, eye at %.1f %.1f %.1f, sun %.2f %.2f %.2f",
             g_airDrawn, waterFrames, g_air.clouds ? "on" : "off", lw, lh, w, h, gc[kCloudCover], g_air.active().cloudAmount, g_air.active().cloudLayers, gc[air::kCloudDark], gc[128], g_air.cloudThick, g_air.water ? "on" : "off", g_air.mirror, g_air.ripples,
             shadow ? "yes" : "no", gc[64], gc[65], gc[66], gc[72], gc[73], gc[74]);
    }
}

// A 5120-byte vertex uniform in slot 1 is a skeleton (bone palette): the draw that follows is a skinned character.
// Called with the lock held. Finds the player's character (skinned draw nearest to where the chase camera looks, then tracked in
// world space) and hides it in the colour passes.
// Is this skinned draw (camera-relative model origin r) the driver? In the cockpit the character sits with the model origin about a
// metre below the game camera (0.1 to 0.2 m sideways in the log). From outside it is the skinned character nearest to the line the
// camera looks along (it circles the vehicle), followed from frame to frame; another person further away is left alone.
static struct { float rel[3], best[3], score; unsigned long long frame, seen; bool have; } g_drv = {{0, 0, 0}, {0, 0, 0}, 1e9f, 0, 0, false};
static bool driverDraw(const float *r, bool scene) {
    if (g_cplMode == 2) return r[0] * r[0] + r[2] * r[2] < 1.0f && r[1] > -2.2f && r[1] < 0.5f;
    if (g_drv.frame != g_frame) {  // adopt last frame's best
        if (g_drv.score < 1e8f) { memcpy(g_drv.rel, g_drv.best, sizeof g_drv.rel); g_drv.have = true; g_drv.seen = g_frame; }
        else if (g_frame - g_drv.seen > 30) g_drv.have = false;
        g_drv.score = 1e9f;
        g_drv.frame = g_frame;
    }
    if (scene) {
        float along = 0.0f, lat2 = 0.0f;
        for (int j = 0; j < 3; j++) along += r[j] * g_fpFw[j];
        for (int j = 0; j < 3; j++) { const float d = r[j] - along * g_fpFw[j]; lat2 += d * d; }
        if (along > 0.0f && along < 40.0f && lat2 < 36.0f && lat2 < g_drv.score) { g_drv.score = lat2; memcpy(g_drv.best, r, sizeof g_drv.best); }
    }
    if (!g_drv.have) return false;
    float d2 = 0.0f;
    for (int j = 0; j < 3; j++) { const float d = r[j] - g_drv.rel[j]; d2 += d * d; }
    return d2 < 2.25f;
}
static void fpOnSkinned(SDL_GPUCommandBuffer *cmd) {
    auto it = g_cmd.find(cmd);
    if (it == g_cmd.end() || it->second.curPass < 0 || it->second.curPass >= (int)g_passes.size()) return;
    const PassRec &pass = g_passes[it->second.curPass];
    if (g_hideDriver && g_inVeh && g_xrOk && driverDraw(g_last240Any, pass.ncolor > 0 && passIsSceneSized(pass))) {
        g_fpSkip = true;
        static unsigned long long lg = 0;
        static int nLog = 0;
        if (nLog < 12 && g_frame > lg + 600) { nLog++; lg = g_frame; logf("driver: hidden (camera mode %d, model origin %.2f %.2f %.2f m from the game camera, pass %ux%u)", g_cplMode, g_last240Any[0], g_last240Any[1], g_last240Any[2], (unsigned)pass.w, (unsigned)pass.h); }
    }
    if (pass.ncolor == 0 || !pass.hasDepth || !passIsSceneSized(pass)) return;
    const float *r = g_fpLast240;
    const float c[3] = {r[0], r[1] + 1.0f, r[2]};  // roughly chest height above the model origin: this is where a level camera looks
    float along = 0;
    for (int j = 0; j < 3; j++) along += c[j] * g_fpFw[j];
    float lat2 = 0;
    for (int j = 0; j < 3; j++) { const float d = c[j] - along * g_fpFw[j]; lat2 += d * d; }
    const float lat = std::sqrt(lat2);
    float score = 1e9f;
    bool hide = false;
    if (g_fpHave) {
        float d2 = 0;
        for (int j = 0; j < 3; j++) { const float d = r[j] - (g_fpWorld[j] - g_fpCam[j]); d2 += d * d; }
        if (d2 < 1.0f) { score = std::sqrt(d2); hide = true; }
    }
    if (!hide && !(g_inVeh && g_vehCount > 0) && along > 1.0f && along < 12.0f && lat < 3.0f) { score = (lat < 1.3f ? 0.5f : 3.0f) + lat + 0.1f * along; hide = true; }  // fallback: any skinned draw ahead
    if (score < g_fpCandScore) {
        g_fpCandScore = score; g_fpCandOk = true; g_fpCandAlong = along; g_fpCandLat = lat;
        for (int j = 0; j < 3; j++) g_fpCand[j] = r[j] + g_fpCam[j];  // world coordinates
        memcpy(g_rideCandAxes, g_ride240, sizeof g_rideCandAxes);
        g_rideDrawnF = g_frame;
    }
    g_fpCandN++;
    if (hide && g_fpAct) g_fpSkip = true;
}

// Once per frame: adopt last frame's best skinned candidate as the character position.
static const float *rideRow(int id) {  // a part row of this frame (or of the frame just finished)
    const int b = id >> 16, r = id & 0xFFFF;
    return b < g_pbN && (size_t)(r + 1) * 24 <= g_pb[b].rows.size() ? &g_pb[b].rows[(size_t)r * 24] : nullptr;
}
// The rider was drawn in the frame just finished: compares his place with where he was expected, and learns the bike's parts.
static void rideLearn() {
    static double eNew = 0.0, eOld = 0.0, eStep = 0.0;
    static float was[3] = {0, 0, 0}, wasStep = 0.0f, worst = 0.0f;
    static int nNew = 0, nAll = 0, nStep = 0;
    static unsigned long long wasF = ~0ull, logF = 0;
    const unsigned long long fr = g_rideDrawnF;
    const float *w = g_fpWorld;
    auto dist2 = [w](const float *p) { return (p[0] - w[0]) * (p[0] - w[0]) + (p[1] - w[1]) * (p[1] - w[1]) + (p[2] - w[2]) * (p[2] - w[2]); };
    if (wasF + 1 == fr) {
        nAll++;
        eOld += dist2(g_rideOld);
        if (g_ridePredF == fr) { const float d = dist2(g_ridePred); eNew += d; nNew++; worst = std::fmax(worst, std::sqrt(d)); }
        const float st = std::sqrt(dist2(was));
        if (wasStep > 0.0f) { eStep += (st - wasStep) * (st - wasStep); nStep++; }
        wasStep = st;
    } else wasStep = 0.0f;
    wasF = fr;
    memcpy(was, w, sizeof was);
    int nRow = 0;
    const float rel[3] = {w[0] - g_fpCam[0], w[1] - g_fpCam[1], w[2] - g_fpCam[2]};
    for (int b = 0; b < g_pbN; b++) {
        const PartBuf &pb = g_pb[b];
        if (pb.frame != fr) continue;
        for (size_t i = 0; (i + 1) * 24 <= pb.rows.size() && i < 65536; i++) {
            const float *r = &pb.rows[i * 24];
            const float x = r[3] - rel[0], y = r[7] - rel[1], z = r[11] - rel[2];
            if (x * x + y * y + z * z > 2.5f * 2.5f) continue;
            nRow++;
            g_rideRows.learn(b << 16 | (int)i, r, rel, g_rideUpAx, fr);
        }
    }
    if (g_ridePartsF == fr) for (const RidePart &p : g_ridePartsNow) g_rideParts.learn(p.id, p.row, w, g_rideUpAx, fr);
    if (fr - logF > 450) {
        if (nAll > 30)
            logf("riding: view held on the bike in %d of %d frames (%s); place off by %.2f cm rms, %.1f at most (from the speed alone: %.2f cm); the bike's own steps vary by %.2f cm; near: %d rows (steadiest %.1f mm per frame), %d parts%s (%.1f mm)",
                 nNew, nAll, g_rideSrc == 1 ? "rows" : g_rideSrc == 2 ? "parts" : "no part found", nNew ? std::sqrt(eNew / nNew) * 100.0 : 0.0, worst * 100.0f, std::sqrt(eOld / nAll) * 100.0,
                 nStep ? std::sqrt(eStep / nStep) * 100.0 : 0.0, nRow, g_rideRows.bestRate() * 1000.0f, (int)g_ridePartsNow.size(), g_ridePartsF == fr ? "" : " (list not seen this frame)", g_rideParts.bestRate() * 1000.0f);
        logF = fr; eNew = eOld = eStep = 0.0; nNew = nAll = nStep = 0; worst = 0.0f;
    }
}
// Where the rider will be drawn in this frame (world), from the bike. at: in = about where; both kept when the bike is not found.
static bool rideSolve(const float *f, float at[3], float up[3]) {
    float p[3], u[3];
    const float guess[3] = {at[0] - f[64], at[1] - f[65], at[2] - f[66]};
    int n = g_rideRows.solve([](int id) { return (id >> 16) < g_pbN && g_pb[id >> 16].frame == g_frame ? rideRow(id) : nullptr; }, guess, g_frame, p, u);
    g_rideSrc = n ? 1 : 0;
    if (n) for (int j = 0; j < 3; j++) p[j] += f[64 + j];
    else if (g_ridePartsF == g_frame) {
        n = g_rideParts.solve([](int id) -> const float * { for (const RidePart &q : g_ridePartsNow) if (q.id == id) return q.row; return nullptr; }, at, g_frame, p, u);
        if (n) g_rideSrc = 2;
    }
    if (!n) return false;
    memcpy(at, p, sizeof p);
    memcpy(up, u, sizeof u);
    return true;
}
// Game thread, before the frame is drawn: the game's parts around the rider.
// v1.1.8-test1: the game's own name for the vehicle you are in, in the log next to what the mod makes of it (once per change, after
// the mod's own detection had time to settle). Decides since v1.1.8-test16 (gameVehicle).
static int vehEffective();
static void machineLog() {
    static unsigned known = 0;
    static ULONGLONG due = 0;
    static int nLog = 0;
    static std::vector<std::string> listed;
    const ULONGLONG now = GetTickCount64();
    if (gamedata::seatChanged(known)) {
        const gamedata::SeatInfo s = gamedata::seatInfo();
        known = s.change;
        if (nLog < 300) { nLog++; logf("machine: the game says mode %d, number %d, name '%s'", s.mode, s.seat, s.name.c_str()); }
        if (s.all != listed && !s.all.empty()) {
            listed = s.all;
            std::string line;
            for (size_t i = 0; i < s.all.size(); i++) {
                line += " " + std::to_string(i) + "=" + (s.all[i].empty() ? "-" : s.all[i]);
                if (line.size() > 300 || i + 1 == s.all.size()) { if (nLog < 300) { nLog++; logf("machine: this world has%s", line.c_str()); } line.clear(); }
            }
        }
        due = now + 4000;
    }
    if (due && now >= due) {
        due = 0;
        const gamedata::SeatInfo s = gamedata::seatInfo();
        const int v = vehEffective();
        if (nLog < 300) {
            nLog++;
            logf("machine: '%s' (number %d, mode %d) is '%s' for the mod (in a cab %d, on a bike %d, drawn vehicle number %u, %u parts)", s.name.c_str(), s.seat, s.mode,
                 v >= 0 ? vehName(v) : "none", g_inVeh ? 1 : 0, g_riding ? 1 : 0, g_machOwner.load(), (unsigned)g_rcParts.size());
        }
    }
}
static void rideParts(const gamedata::MirrorScene &sc) {
    machineLog();
    if (!g_riding || !sc.parts) return;
    g_ridePartsF = g_frame;
    g_ridePartsNow.clear();
    for (size_t i = 0; i < sc.partCount && i < 200000 && g_ridePartsNow.size() < 96; i++) {
        const unsigned char *q = sc.parts + i * gamedata::kPartBytes;
        double p[3];
        memcpy(p, q + gamedata::kPartPosition, sizeof p);
        const double x = p[0] - g_fpWorld[0], y = p[1] - g_fpWorld[1], z = p[2] - g_fpWorld[2];
        if (!(x * x + y * y + z * z < 9.0)) continue;
        float ax[12];
        memcpy(ax, q, sizeof ax);
        RidePart r;
        r.id = (int)i;
        for (int c = 0; c < 3; c++) for (int k = 0; k < 3; k++) r.row[k * 4 + c] = ax[c * 4 + k];
        for (int k = 0; k < 3; k++) r.row[k * 4 + 3] = (float)p[k];
        g_ridePartsNow.push_back(r);
    }
}
static void fpCommit() {
    if (g_fpCandOk) {
        for (int j = 0; j < 3; j++) g_fpWorld[j] = g_fpCand[j];
        memcpy(g_rideAxes, g_rideCandAxes, sizeof g_rideAxes);
        float up[3];
        if (g_rideAxis.update(g_rideAxes, up)) memcpy(g_rideUpAx, up, sizeof up);
        if (g_riding) rideLearn();
        g_fpHave = true;
        g_fpSeen = true;
        g_fpLost = 0;
        g_fpMiss = 0;
    } else {
        if (g_fpMiss < 100000) g_fpMiss++;
        if (g_fpHave && ++g_fpLost > 60) g_fpHave = false;
    }
    if (g_fpOn && (g_frame % 120) == 0)
        logf("  fp detect: have=%d world=(%.2f %.2f %.2f) along=%.2f lat=%.2f skinned draws seen=%u", (int)g_fpHave, g_fpWorld[0], g_fpWorld[1],
             g_fpWorld[2], g_fpCandAlong, g_fpCandLat, g_fpCandN);
    g_fpCandOk = false; g_fpCandScore = 1e9f; g_fpCandN = 0;
}

static const void *maybePatch(SDL_GPUCommandBuffer *cmd, const void *data, Uint32 len, float *buf, int stage, Uint32 slot = 99) {
    if (observeOnly()) {  // flat edition / flat mode: read the camera, part and draw blocks as in VR (vehicle, cab parts), hand the game its own data
        if (!data || stage != 0 && !isCamLen(len)) return data;
        if (!isCamLen(len) && len != 240 && len != 80) return data;
        auto it = g_cmd.find(cmd);
        if (it == g_cmd.end() || it->second.curPass < 0 || it->second.curPass >= (int)g_passes.size()) return data;
        const PassRec &pass = g_passes[it->second.curPass];
        if (!passIsSceneSized(pass)) return data;
        memcpy(buf, data, len);
        if (len == 240) {
            if (pass.hasDepth) labSample(buf);
            if (slot == 0) { g_fpSkip = false; g_fpLast240[0] = buf[28]; g_fpLast240[1] = buf[29]; g_fpLast240[2] = buf[30]; }
        } else if (len == 80) patchPartBlockXR(buf);
        else {  // no head coupling on the monitor: read the camera as the game turned it (VR flat mode keeps its coupling state for the way back)
            const float ia[2] = {g_cplIa[0], g_cplIa[1]};
            g_cplIa[0] = g_cplIa[1] = 0.0f;
            camLenSeen(buf, len);
            patchCameraBlockXR(buf, 0, !pass.hasDepth);
            g_cplIa[0] = ia[0]; g_cplIa[1] = ia[1];
        }
        return data;
    }
    const bool glass = len == 384 && stage == 0 && slot == 1;
    if (!g_stereo || !data || !g_eyeTex[0] || (!isCamLen(len) && len != 240 && !(len == 80 && stage == 0) && !glass)) return data;
    auto it = g_cmd.find(cmd);
    if (it == g_cmd.end() || it->second.curPass < 0 || it->second.curPass >= (int)g_passes.size()) return data;
    const PassRec &pass = g_passes[it->second.curPass];
    if (!passIsSceneSized(pass)) {
        if (!g_mirHead || glass || !g_xrOk || !g_xrFrameValid || pass.ncolor == 0 || pass.w != pass.h || pass.w > 1024) return data;
        memcpy(buf, data, len);
        return mirrorBlock(buf, len) ? buf : data;
    }
    memcpy(buf, data, len);
    if (glass) return g_mirHead && g_xrOk && g_xrFrameValid && mirrorGlass(buf, true) ? buf : data;
    if (len == 240 && stage == 0 && g_xrOk && g_xrFrameValid && g_eye == 0 && pass.hasDepth) labSample(buf);
    if (len == 240 && stage == 0 && slot == 0) {  // remember the model origin; a skinned draw announces itself with a bone palette push next
        g_fpSkip = false;
        g_fpLast240[0] = buf[28]; g_fpLast240[1] = buf[29]; g_fpLast240[2] = buf[30];
    }
    if (len == 80) {  // part block (full game)
        if (!((g_xrOk && g_xrFrameValid) && patchPartBlockXR(buf))) return data;
        return buf;
    }
    if (isCamLen(len)) {
        camLenSeen(buf, len);
        const bool ok = (g_xrOk && g_xrFrameValid) ? patchCameraBlockXR(buf, g_eye, !pass.hasDepth)
                                                   : patchCameraBlock(buf, g_eye, !pass.hasDepth);
        if (!ok) return data;
        if (g_xrOk && g_xrFrameValid && g_eye == 0 && pass.hasDepth && pass.depthTex) aimCapture(pass.depthTex, pass.w, pass.h);
        g_patchedThisFrame++;
        g_patchedTotal++;
        if (stage == 1 && slot == 0 && g_xrOk && g_xrFrameValid) {
            fragCamStore(g_eye, buf, len);
            if (it->second.waterOn) waterBlock(g_fragCam[g_eye & 1].data(), len / 4, g_eye, buf);
            else if (it->second.skyOn) buf[kCloudCover] = 0.0f;
        }
        return buf;
    }
    if (!((g_xrOk && g_xrFrameValid) ? patchDrawBlockXR(buf) : patchDrawBlock(buf))) {
        g_fail240[stage]++;
        if (traceOn() && g_failDumps < 12) {  // show what the blocks that do NOT look like M*Model contain
            g_failDumps++;
            tracef("  UNPATCHED 240-byte block (%s, pass %d, scene-sized pass):", stage ? "FRAG" : "VERT", pass.index);
            dumpRaw(data, len);
        }
        return data;
    }
    g_ok240[stage]++;
    g_patchedDrawsThisFrame++;
    return buf;
}

static Uint32 scaledDim(Uint32 v) {
    if (g_scaleApplied == 100 || v == 0) return v;
    Uint32 r = (Uint32)((double)v * (double)g_scaleApplied / 100.0 + 0.5);
    r &= ~1u;
    return r < 64 ? 64 : r;
}

// The size the game is told, for a real size of w x h pixels.
static bool sizeChanged() { return g_fixW || g_scaleApplied != 100; }
static void reportSize(Uint32 *w, Uint32 *h) {
    if (w && *w) *w = g_fixW ? g_fixW : scaledDim(*w);
    if (h && *h) *h = g_fixW ? g_fixH : scaledDim(*h);
}
// Desktop mirror: the middle of the eye image in the shape of the place it goes to, so nothing is stretched.
static void mirrorCrop(SDL_GPUBlitInfo &bi) {
    if (!g_fixW || !bi.destination.w || !bi.destination.h) return;
    const double want = (double)bi.destination.w / (double)bi.destination.h, have = (double)g_swapW / (double)g_swapH;
    if (want > have) { bi.source.h = (std::max)(2u, (Uint32)(g_swapW / want)); bi.source.y = (g_swapH - bi.source.h) / 2; }
    else { bi.source.w = (std::max)(2u, (Uint32)(g_swapH * want)); bi.source.x = (g_swapW - bi.source.w) / 2; }
}

static void compositeSBS(SDL_GPUCommandBuffer *cmd) {
    if (!g_stereo || !g_eyeTex[0] || !g_eyeTex[1] || !g_swapTex || g_eyeW != g_swapW || g_eyeH != g_swapH) return;
    const int mode = (g_xrOk && g_xrFrameValid) ? g_mirror : 2;
    if (mode == 0) return;
    if (mode == 1) {  // cheap desktop mirror: just the eye that was rendered this frame
        SDL_GPUBlitInfo bi;
        memset(&bi, 0, sizeof bi);
        bi.source.texture = g_eyeTex[g_eye];
        bi.source.w = g_swapW;
        bi.source.h = g_swapH;
        bi.destination.texture = (SDL_GPUTexture *)g_swapTex;
        bi.destination.w = g_realSwapW ? g_realSwapW : g_swapW;
        bi.destination.h = g_realSwapH ? g_realSwapH : g_swapH;
        mirrorCrop(bi);
        bi.load_op = SDL_GPU_LOADOP_DONT_CARE;
        bi.flip_mode = SDL_FLIP_NONE;
        bi.filter = SDL_GPU_FILTER_LINEAR;
        g_real.SDL_BlitGPUTexture(cmd, &bi);
        return;
    }
    for (int e = 0; e < 2; e++) {
        SDL_GPUBlitInfo bi;
        memset(&bi, 0, sizeof bi);
        bi.source.texture = g_eyeTex[e];
        bi.source.w = g_swapW;
        bi.source.h = g_swapH;
        bi.destination.texture = (SDL_GPUTexture *)g_swapTex;
        const Uint32 dw = g_realSwapW ? g_realSwapW : g_swapW, dh = g_realSwapH ? g_realSwapH : g_swapH;
        bi.destination.x = e * (dw / 2);
        bi.destination.w = dw / 2;
        bi.destination.h = dh;
        mirrorCrop(bi);
        bi.load_op = (e == 0) ? SDL_GPU_LOADOP_DONT_CARE : SDL_GPU_LOADOP_LOAD;
        bi.flip_mode = SDL_FLIP_NONE;
        bi.filter = SDL_GPU_FILTER_LINEAR;
        g_real.SDL_BlitGPUTexture(cmd, &bi);
    }
}

static bool keyEdge(int vk, bool &state) {
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool edge = down && !state;
    state = down;
    return edge;
}

static ULONGLONG g_krNext[256];
static bool g_krDown[256];
static bool keyRep(int vk) {  // true on press, then auto-repeat while held
    const bool d = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const ULONGLONG now = GetTickCount64();
    if (!d) { g_krDown[vk & 255] = false; return false; }
    if (!g_krDown[vk & 255]) { g_krDown[vk & 255] = true; g_krNext[vk & 255] = now + 350; return true; }
    if (now >= g_krNext[vk & 255]) { g_krNext[vk & 255] = now + 70; return true; }
    return false;
}

// ---------------------------------------------------------------------------
// In-VR options panel (GDI text -> RGBA -> OpenXR quad). Open with F4 (panel_key). Numpad: 8/2 select, 4/6 change,
// 5 = action. (NumLock must be on.)
// ---------------------------------------------------------------------------
static const int PANEL_W = 780, PANEL_H = 700;
// Mouse in the VR menu: a virtual cursor (the real mouse is captured while the menu is open), clickable tabs, rows and arrows.
struct PanelHit { float x0, y0, x1, y1; int kind; int a; };  // kind: 0 tab, 1 row, 2 left arrow, 3 right arrow, 4 action, 5 toggle
static std::vector<PanelHit> g_panelHits;
static float g_mcx = 390.0f, g_mcy = 350.0f;
static int g_mcClick = 0, g_mcWheel = 0;
// v0.9.99: which binding / key a row of the Bindings and Buttons tabs is for
static int btnRowBind(int id) {  // button rows -> g_bind index
    if (id >= 45 && id <= 48) return id - 45;
    if (id == 65) return 4;
    if (id == 69) return 5;
    if (id == 108) return 6;
    if (id >= 138 && id <= 142) return id - 131;  // music: 7-11
    return -1;
}
static int holdRowBind(int id) {  // hold time rows -> g_bind index
    if (id >= 49 && id <= 52) return id - 49;
    if (id == 66) return 4;
    if (id == 109) return 6;
    return -1;
}
static int *keyRowPtr(int id) {  // key rows -> the key
    switch (id) {
        case 10: return &g_keyRecenter;
        case 12: return &g_keyFp;
        case 29: return &g_keyPanel;
        case 44: return &g_keyMouseBlk;
        case 78: return &g_keyShot;
        case 107: return &g_keyFlat;
        case 133: case 134: case 135: case 136: case 137: return &g_keyMus[id - 133];
        default: return nullptr;
    }
}
static const char *keyName(const int *k) {
    if (k == &g_keyFp) return "first person";
    if (k == &g_keyPanel) return "panel";
    if (k == &g_keyMouseBlk) return "mouse block";
    if (k == &g_keyShot) return "screenshot";
    if (k == &g_keyFlat) return "VR / flat switch";
    if (k >= g_keyMus && k < g_keyMus + 5) return kMusKeyName[k - g_keyMus];
    return "recenter";
}
static bool rowAdjustable(int id) {
    if (keyRowPtr(id) || btnRowBind(id) >= 0) return false;
    switch (id) { case 11: case 19: case 60: case 61: case 77: case 121: case 122: case 123: case 127: case 128: case 132: case 176: case 178: case 179: case 195: return false; default: return true; }
}
static std::vector<unsigned char> g_panelPix;
static unsigned g_panelVer = 0;  // counts redraws of g_panelPix
static HDC g_pdc = nullptr;
static HBITMAP g_pbmp = nullptr;
static void *g_pbits = nullptr;
static HFONT g_pfont = nullptr, g_pfontB = nullptr;
static bool g_panelDirty = true, g_rebind = false, g_keyPanelState = false;
static int *g_rebindPtr = nullptr;
static int g_panelSel = 0;  // row within the current tab
static int g_panelTab = 0;
static const int NTAB = 13;
static int g_panelSelTab[NTAB] = {};
static HFONT g_pfontS = nullptr, g_pfontBig = nullptr;
static const char *TAB_NAMES[NTAB] = {"View", "1st pers.", "Comfort", "UI/input", "SimHub", "FFB", "FFB fx", "Bindings", "Buttons", "Foveated", "Music", "Parking", "Graphics"};
static const char *TAB_I18N[NTAB] = {"tab.view", "tab.fp", "tab.comfort", "tab.ui", "tab.simhub", "tab.ffb", "tab.ffb_fx", "tab.bindings", "tab.buttons", "tab.foveated", "tab.music", "tab.parking", "tab.sky"};
static const int TAB_MAX = 30;  // v0.9.98: rows per tab (tabs with more rows than fit scroll)
static int g_panelScroll[NTAB] = {};  // first row shown, per tab
static int g_panelVis = 99;        // rows that fit on the current tab (set when the panel is drawn)
static int g_panelSelShown = -1, g_panelTabShown = -1;  // selection at the last draw: the list follows the selection only when it moves
static const int TAB_ITEMS[NTAB][TAB_MAX] = {
    {1, 4, 9, 26, 157, 160, 40, 62, 166, 167, 170, 106, -1},  // pitch offset, world scale, desktop mirror, loading screen, render scale, headset projection
    {3, 14, 15, 16, 199, 204, 200, 201, 202, 203, 158, 159, 2, 163, 162, 80, 168, 169, 64, 103, -1},     // first person toggle/eye height/forward/pitch, cab rotation lock, body sway, stay level, cockpit mouse lock, face cab forward on entering
    {17, 27, 19, 70, 71, 105, 104, 102, -1}, // head coupling on, axes, recalibrate, vignette mode / strength / turn threshold, steady game clock, performance overlay
    {5, 6, 7, 8, 11, 20, 21, 79, 164, 165, -1},         // UI width/distance, cursor, recenter now, auto-recenter, mouse smoothing
    {22, 23, 24, 42, 43, 74, 76, 77, -1, -1, -1},     // SimHub output on, port, smoothing, view switch smoothing, vehicle, motion strength, tilt limit, test sweep
    {81, 83, 82, 84, 89, 68, 87, 67, 88, -1, -1}, // force feedback on, third person, wheel device / strength, joystick device / strength, test pulse, debug overlay, status
    {100, 90, 91, 92, 93, 94, 95, 96, 97, 98, 99}, // which device, then its per-effect strengths (wheel: the first 6)
    {10, 29, 12, 44, 78, 107, 133, 134, 135, 136, 137, -1},  // recenter key, panel key, first person key, mouse block key, screenshot key, VR / flat switch key, music keys
    {45, 49, 46, 50, 47, 51, 48, 52, 65, 66, 69, 108, 109, 138, 139, 140, 141, 142, -1},  // button bindings and their hold times: VR menu, recenter, first person, mouse block, motion output on/off, bucket dump, VR / flat switch; music buttons
    {54, 55, 56, 57, 58, 59, 63, 60, -1, -1, -1},     // foveation: mode, sharp zone, blend zone, strength, centre X/Y, debug zones, status (with gaze)
    {120, 121, 122, 123, 125, 126, 129, 130, 131, 152, 143, 132, 144, 153, 146, 147, 148, 149, 150, 151, 145, 127, 128, -1},  // music: source, play/pause (now playing), next, previous, volume, shuffle, popup, popup time, autoplay, player in the cab, place it, its size, placing distance, folder, stations
    {171, 196, 197, 178, 198, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 172, 189, 173, 174, 190, 175, 194, 176, 195, -1},  // parking camera: on, whose settings, place / size / move the screen, the camera, the picture, save, reset
    {219, 216, 217, 218, 220, 221, 223, 225, 211, 208, 209, 210, 229, 205, 228, 206, 207, 226, 227, 213, -1},  // all of it on/off; wet shores, ground detail, vehicles; plants: light through leaves, patches, grass height, tree sway (grass sway, 224, only in the ini: the game has its own); water: murkiness, reflections, reflectivity, waves, rain; clouds: on, layers, amount, thickness, contrast, their shadows; quality
};
// v1.0.30: head coupling and its calibration do nothing while the camera hook drives the view; their rows show only without it.
static bool itemShown(int id) {
    if (id == 17 || id == 27 || id == 19) return !(g_camHook && gamecam::status() == 2);
    if (id == 225 && !g_treeVs) return false;  // another version of the game's shaders
    if ((id >= 205 && id <= 218) || (id >= 220 && id <= 229)) return g_air.graphics;  // everything under the master switch
    return true;
}
static int tabItem(int t, int k) {  // the k-th shown row of tab t (-1 past the end)
    for (int n = 0; n < TAB_MAX && TAB_ITEMS[t][n] > 0; n++)
        if (itemShown(TAB_ITEMS[t][n]) && k-- == 0) return TAB_ITEMS[t][n];
    return -1;
}
static int tabCount(int t) { int n = 0; while (tabItem(t, n) > 0) n++; return (t == 6 && g_fxDev == 0 && n > 7) ? 7 : n; }  // FFB fx: the wheel has no tool effects. Ends at -1 or 0 (unfilled slots of a row are 0; no item has id 0)
static int panelCurItem() { return tabItem(g_panelTab, g_panelSel); }
static float &lookValue(int id, air::Settings &s = g_air) { return id == 216 ? s.shore : id == 217 ? s.detail : id == 220 ? s.leaf : id == 221 ? s.patches : id == 223 ? s.grassTall : id == 224 ? s.grassSway : id == 225 ? s.treeSway : id == 226 ? s.cloudContrast : id == 227 ? s.cloudShadow : id == 209 ? s.mirror : id == 210 ? s.ripples : id == 211 ? s.murk : id == 229 ? s.rain : s.shine; }
static float lookDefault(int id) { air::Settings d; return lookValue(id, d); }
// "Off", or the number. Those that do nothing at 0 are off there too.
static bool gfxOff(int id) { const int sw = gfxSwitch(id); return !g_air.isOn(sw) || (id != 206 && id != 207 && id != 223 && id != 228 && lookValue(id) <= 0.0f); }
static void gfxToggle(int id) {
    const bool on = gfxOff(id);
    g_air.turn(gfxSwitch(id), on);
    if (on && gfxOff(id)) lookValue(id) = lookDefault(id);  // stood at 0
}
static bool rcTabOpen() { return g_panelTab == 11; }
// v1.0.24: on the monitor (flat edition, or flat mode of the VR edition) the menu is drawn over the game, with only the SimHub, FFB and
// FFB fx tabs.
static bool flatMenu() { return g_flatOnly || g_flat; }
static bool tabShown(int t) {
    if (flatMenu()) return t >= 4 && t <= 6;
    if (t == 4) return !g_hideTabSim;
    if (t == 5 || t == 6) return !g_hideTabFfb;
    return true;
}
static void selectTab(int t) {
    g_panelSelTab[g_panelTab] = g_panelSel;
    g_panelTab = t;
    const int cap = tabCount(g_panelTab) - 1;
    g_panelSel = g_panelSelTab[g_panelTab] < cap ? g_panelSelTab[g_panelTab] : cap;
    g_panelDirty = true;
}
static void stepTab(int dir) {
    int t = g_panelTab;
    for (int i = 0; i < NTAB; i++) { t = (t + NTAB + dir) % NTAB; if (tabShown(t)) break; }
    selectTab(t);
}
static bool arActive() { return g_autoRecenter && !g_arDone && g_arStartMs != 0; }
static bool g_rbHeld[256];
static float g_fps = 0.0f, g_waitAvg = 0.0f;

// Steps a device choice through Auto, each force feedback device found, None.
static void ffbCycle(char *sel, size_t n, int d) {
    std::vector<std::string> opt;
    opt.push_back("");
    { std::lock_guard<std::mutex> lk(g_ffbNameMx); for (auto &s : g_ffbNames) opt.push_back(s); }
    opt.push_back("none");
    int cur = 0;
    for (int i = 0; i < (int)opt.size(); i++) if (opt[i] == sel) { cur = i; break; }
    cur = (cur + (int)opt.size() + (d < 0 ? -1 : 1)) % (int)opt.size();
    snprintf(sel, n, "%s", opt[cur].c_str());
}
static void applyRenderScale();
static int musCabSlot();
static bool musCabOk();
static void musicPlaceStart();
static void rcPlaceStart();
static RcSet &rcEdit();
static void rcReset();
static void rcMoveScreen(int row, int d, bool fine);
static void rcUnplace();
static void panelItem(int i, char *name, size_t ns, char *val, size_t vs) {
    using i18n::tr;
    const char *sOn = tr("val.on", "On"), *sOff = tr("val.off", "Off");
    const char *cur[] = {tr("val.auto_hide", "Auto-hide"), tr("val.always", "Always"), tr("val.never", "Never")};
    const char *mir[] = {sOff, tr("val.current_eye", "Current eye"), tr("val.side_by_side", "Side by side")};
    val[0] = 0;
    switch (i) {
        case 1: snprintf(name, ns, "%s", tr("item.pitch_offset", "Pitch offset")); snprintf(val, vs, "%+.0f %s", g_pitchOff, tr("unit.deg", "deg")); break;
        case 102: snprintf(name, ns, "%s", tr("item.perf_overlay", "Performance overlay")); snprintf(val, vs, "%s", g_perfHud ? sOn : sOff); break;
        case 103: snprintf(name, ns, "%s", tr("item.face_cab_fwd", "Face cab forward on entering")); snprintf(val, vs, "%s", g_vehRecenter ? sOn : sOff); break;
        case 104: snprintf(name, ns, "%s", tr("item.steady_clock", "Steady game clock")); snprintf(val, vs, "%s", g_gameClock ? sOn : sOff); break;
        case 2: snprintf(name, ns, "%s", tr("item.cab_eye_all", "Cockpit eye height: all vehicles")); snprintf(val, vs, "%+.0f cm", g_heightOff * 100.0f); break;
        case 3: snprintf(name, ns, "%s  [5 = toggle]", tr("item.fp_on_foot", "First person on foot")); snprintf(val, vs, "%s", g_fpOn ? sOn : sOff); break;
        case 4: snprintf(name, ns, "%s", tr("item.world_scale", "World scale")); snprintf(val, vs, "%.2f x", g_xrScale); break;
        case 5: snprintf(name, ns, "%s", tr("item.ui_width", "UI panel width")); snprintf(val, vs, "%.1f m", g_uiWidth); break;
        case 6: snprintf(name, ns, "%s", tr("item.ui_dist", "UI panel distance")); snprintf(val, vs, "%.1f m", g_uiDist); break;
        case 7: snprintf(name, ns, "%s", tr("item.mouse_cursor", "Mouse cursor")); snprintf(val, vs, "%s", cur[g_cursorMode]); break;
        case 8: snprintf(name, ns, "%s", tr("item.cursor_delay", "Cursor hide delay")); snprintf(val, vs, "%.1f s", g_cursorHide); break;
        case 9: snprintf(name, ns, "%s", tr("item.desktop_mirror", "Desktop mirror")); snprintf(val, vs, "%s", mir[g_mirror]); break;
        case 10: snprintf(name, ns, "%s  [5 = rebind]", tr("item.recenter_key", "Recenter key")); snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyRecenter) ? tr("val.press_key", "press a key...") : vkDisplay(g_keyRecenter).c_str()); break;
        case 11: snprintf(name, ns, "%s  [5]", tr("item.recenter_now", "Recenter now")); break;
        case 12: snprintf(name, ns, "%s  [5 = rebind]", tr("item.fp_key", "First person key")); snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyFp) ? tr("val.press_key", "press a key...") : vkDisplay(g_keyFp).c_str()); break;
        case 199: snprintf(name, ns, "%s", tr("item.fp_smooth", "First person: smooth rough ground")); if (g_fpSmooth > 0.0f) snprintf(val, vs, "%.2f s", g_fpSmooth); else snprintf(val, vs, "%s", sOff); break;
        case 204: snprintf(name, ns, "%s", tr("item.fp_turn", "First person: smooth turning")); if (g_fpTurn > 0.0f) snprintf(val, vs, "%.2f s", g_fpTurn); else snprintf(val, vs, "%s", sOff); break;
        case 200: snprintf(name, ns, "%s  [5]", tr("item.ride_fp", "First person on the dirt bike")); snprintf(val, vs, "%s", g_rideOn ? sOn : sOff); break;
        case 201: snprintf(name, ns, "%s", tr("item.ride_up", "Dirt bike: eye height")); snprintf(val, vs, "%+.2f m", g_rideUp); break;
        case 202: snprintf(name, ns, "%s", tr("item.ride_fwd", "Dirt bike: eye forward")); snprintf(val, vs, "%+.2f m", g_rideFwd); break;
        case 203: snprintf(name, ns, "%s", tr("item.ride_smooth", "Dirt bike: smooth bumps")); if (g_rideSmooth > 0.0f) snprintf(val, vs, "%.2f s", g_rideSmooth); else snprintf(val, vs, "%s", sOff); break;
        case 14: snprintf(name, ns, "%s", tr("item.fp_eye_height", "First person: eye height")); snprintf(val, vs, "%+.2f m", g_fpUp); break;
        case 158: snprintf(name, ns, "%s", tr("item.cab_seat_all", "Cockpit seat: all vehicles")); snprintf(val, vs, "%+.0f cm", g_cabFwd * 100.0f); break;
        case 165: snprintf(name, ns, "%s  [5]", tr("item.hide_crosshair", "Hide the game's crosshair with the marker")); snprintf(val, vs, "%s", g_aimHideCross ? sOn : sOff); break;
        case 164: snprintf(name, ns, "%s  [5]", tr("item.aim_marker", "Spray can aim marker")); snprintf(val, vs, "%s", g_aimMode == 0 ? sOff : (g_aimMode == 1 ? tr("val.spray_can", "Spray can") : tr("val.always", "Always"))); break;
        case 162: snprintf(name, ns, "%s  [5]", tr("item.hide_driver", "Hide your character in vehicles")); snprintf(val, vs, "%s", g_hideDriver ? sOn : sOff); break;
        case 163: {
            const int v = seatVehicle();
            snprintf(name, ns, "%s %s", tr("item.cab_eye_prefix", "Cockpit eye height:"), v >= 0 ? trVehName(v) : tr("val.this_vehicle", "this vehicle"));
            if (v >= 0) snprintf(val, vs, "%+.0f cm", g_cabUpVeh[v] * 100.0f);
            else snprintf(val, vs, "%s", g_inVeh ? tr("val.not_recognised", "Not recognised") : tr("val.get_in_first", "Get in first"));
            break;
        }
        case 159: {
            const int v = seatVehicle();
            snprintf(name, ns, "%s %s", tr("item.cab_seat_prefix", "Cockpit seat:"), v >= 0 ? trVehName(v) : tr("val.this_vehicle", "this vehicle"));
            if (v >= 0) snprintf(val, vs, "%+.0f cm", g_cabFwdVeh[v] * 100.0f);
            else snprintf(val, vs, "%s", g_inVeh ? tr("val.not_recognised", "Not recognised") : tr("val.get_in_first", "Get in first"));
            break;
        }
        case 15: snprintf(name, ns, "%s", tr("item.fp_eye_fwd", "First person: eye forward")); snprintf(val, vs, "%+.2f m", g_fpFwd); break;
        case 19: snprintf(name, ns, "%s  [5]", tr("item.recal_mouse", "Recalibrate mouse sensitivity")); snprintf(val, vs, "%s", g_cplCal >= 0 ? tr("val.calibrating", "calibrating...") : (g_kY != 0.0f ? tr("val.calibrated", "calibrated") : tr("val.pending", "pending"))); break;
        case 20: snprintf(name, ns, "%s  [5]", tr("item.auto_recenter", "Auto-recenter at start")); snprintf(val, vs, "%s", g_autoRecenter ? sOn : sOff); break;
        case 21: snprintf(name, ns, "%s", tr("item.auto_recenter_s", "Auto-recenter countdown")); snprintf(val, vs, "%.0f s", g_arSecs); break;
        case 29: snprintf(name, ns, "%s  [5 = rebind]", tr("item.panel_key", "VR panel key")); snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyPanel) ? tr("val.press_key", "press a key...") : vkDisplay(g_keyPanel).c_str()); break;
        case 133: case 134: case 135: case 136: case 137: {
            const int m = i - 133;
            snprintf(name, ns, i18n::trFmt("item.mus_key_fmt", "%s key"), trMusKeyName(m));
            strncat(name, "  [5 = rebind, 4 = clear]", ns - strlen(name) - 1);
            snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyMus[m]) ? tr("val.press_key", "press a key...") : vkDisplay(g_keyMus[m]).c_str());
            break;
        }
        case 120: snprintf(name, ns, "%s", tr("item.mus_source", "Source")); snprintf(val, vs, "%s", g_musSource ? tr("val.internet_radio", "Internet radio") : tr("val.local_music", "Local music")); break;
        case 121: case 127: case 128: {
            const music::Info mi = g_musStarted ? music::info() : music::Info();
            auto u8 = [](const std::wstring &w) { char b[200]; const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, b, sizeof b, nullptr, nullptr); if (n <= 0) b[0] = 0; b[sizeof b - 1] = 0; return std::string(b); };
            if (i == 121) {
                snprintf(name, ns, "%s  [5]", tr("item.mus_play_pause", "Play / pause"));
                const char *st[] = {tr("mus.st_stopped", "Stopped"), tr("mus.st_playing", "Playing"), tr("mus.st_paused", "Paused"), tr("mus.st_connecting", "Connecting..."), tr("mus.st_error", "Error")};
                std::string what = mi.source == music::SRC_RADIO ? u8(mi.station) : u8(mi.title);
                if (mi.source == music::SRC_RADIO && !mi.title.empty()) what = u8(mi.title);
                if (!g_musStarted) what = tr("val.press_5_start", "press 5 to start");
                else if (mi.state == music::ST_ERROR) what = u8(mi.error);
                if (what.size() > 34) { size_t k = 31; while (k > 0 && ((unsigned char)what[k] & 0xC0) == 0x80) k--; what = what.substr(0, k) + "..."; }
                snprintf(val, vs, "%s%s%s", g_musStarted ? st[mi.state < 0 || mi.state > 4 ? 0 : mi.state] : sOff, what.empty() ? "" : ": ", what.c_str());
            } else if (i == 127) {
                snprintf(name, ns, "%s  [5 = rescan]", tr("item.mus_folder", "Music folder"));
                std::wstring f = musicFolder();
                while (!f.empty() && (f.back() == L'\\' || f.back() == L'/')) f.pop_back();
                const size_t sl = f.find_last_of(L"\\/");
                std::string v = u8(sl == std::wstring::npos ? f : f.substr(sl + 1));
                if (g_musStarted && mi.source == music::SRC_LOCAL) { char c[48]; snprintf(c, sizeof c, " (%d %s)", mi.count, tr("val.files", "files")); v += c; }
                snprintf(val, vs, "%s", v.c_str());
            } else {
                snprintf(name, ns, "%s  [5 = reload]", tr("item.mus_stations", "Radio stations"));
                if (g_musStarted && mi.source == music::SRC_RADIO) snprintf(val, vs, i18n::trFmt("val.in_radio_txt_fmt", "%d in radio.txt"), mi.count); else snprintf(val, vs, "radio.txt");
            }
            break;
        }
        case 122: snprintf(name, ns, "%s  [5]", tr("item.mus_next", "Next track / station")); break;
        case 143: { const char *m[] = {sOff, tr("val.on_changes", "On changes"), tr("val.always", "Always")}; snprintf(name, ns, "%s", tr("item.mus_in_cab", "Player in the cab")); snprintf(val, vs, "%s", m[g_musCab < 0 || g_musCab > 2 ? 0 : g_musCab]); break; }
        case 132: {
            snprintf(name, ns, "%s  [5, 4 = clear]", tr("item.mus_place_cab", "Place player in this cab"));
            if (g_musPlaceSlot >= 0) snprintf(val, vs, "%s", tr("val.look_at_spot", "look at the spot..."));
            else if (!musCabOk()) snprintf(val, vs, "%s", tr("val.get_in_veh_first", "get in a vehicle first"));
            else if (g_musSpotCur >= 0) snprintf(val, vs, i18n::trFmt("val.cab_placed_fmt", "cab %d of %d: placed"), g_musSpotCur + 1, (int)g_musSpots.size());
            else snprintf(val, vs, i18n::trFmt("val.cab_not_placed_fmt", "not placed (%d cabs saved)"), (int)g_musSpots.size());
            break;
        }
        case 144:
            if (g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size()) { snprintf(name, ns, "%s", tr("item.mus_size_this", "Cab player size (this cab)")); snprintf(val, vs, "%.1f cm", g_musSpots[g_musSpotCur].W * 100.0f); }
            else { snprintf(name, ns, "%s", tr("item.mus_size_new", "Cab player size (new spots)")); snprintf(val, vs, "%.1f cm", g_musCabW * 100.0f); }
            break;
        case 153:  // v1.0.6: height on its own, so the card can be made wider / narrower and taller / lower
            if (g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size()) { snprintf(name, ns, "  %s", tr("item.mus_height_this", "Height (this cab)")); snprintf(val, vs, "%.1f cm", g_musSpots[g_musSpotCur].H * 100.0f); }
            else { snprintf(name, ns, "  %s", tr("item.mus_height_new", "Height (new spots and popup)")); snprintf(val, vs, i18n::trFmt("val.pct_of_width_fmt", "%.1f %% of width"), g_musAsp * 100.0f); }
            break;
        case 146: case 147: case 148: case 149: case 150: case 151: {  // v0.10.4: fine adjustment of this cab's spot, in the card's own axes
            static const char *nmDef[] = {"Move left / right", "Move down / up", "Move away / nearer", "Turn left / right", "Tilt back / forward", "Roll left / right"};
            static const char *nmKey[] = {"item.mus_move_lr", "item.mus_move_du", "item.mus_move_fb", "item.mus_turn_lr", "item.mus_tilt_bf", "item.mus_roll_lr"};
            snprintf(name, ns, "  %s", tr(nmKey[i - 146], nmDef[i - 146]));
            if (g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size()) snprintf(val, vs, "%s", i <= 148 ? tr("val.step_cm", "0.5 cm, Shift 1 mm") : tr("val.step_deg", "1 deg, Shift 0.1 deg"));
            else snprintf(val, vs, "%s", tr("val.place_first", "place it first"));
            break;
        }
        case 145: snprintf(name, ns, "%s", tr("item.mus_place_dist", "Placing distance")); snprintf(val, vs, "%.0f cm", g_musPlaceD * 100.0f); break;
        case 123: snprintf(name, ns, "%s  [5]", tr("item.mus_prev", "Previous track / station")); break;
        case 125: snprintf(name, ns, "%s", tr("item.mus_volume", "Volume")); snprintf(val, vs, "%d %%", g_musVol); break;
        case 126: snprintf(name, ns, "%s  [5]", tr("item.mus_shuffle", "Shuffle")); snprintf(val, vs, "%s", g_musShuffle ? sOn : sOff); break;
        case 152: snprintf(name, ns, "%s", tr("item.mus_opacity", "Player opacity")); snprintf(val, vs, "%d %%", g_musAlpha); break;
        case 129: snprintf(name, ns, "%s  [5]", tr("item.mus_popup", "Player popup on changes")); snprintf(val, vs, "%s", g_musPopup ? sOn : sOff); break;
        case 130: snprintf(name, ns, "%s", tr("item.mus_popup_s", "Popup time")); snprintf(val, vs, "%d s", g_musPopupS); break;
        case 131: snprintf(name, ns, "%s  [5]", tr("item.mus_autoplay", "Play music when the game starts")); snprintf(val, vs, "%s", g_musAutoplay ? sOn : sOff); break;
        case 107: snprintf(name, ns, "%s  [5 = rebind]", tr("item.flat_key", "VR / flat switch key")); snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyFlat) ? tr("val.press_key", "press a key...") : vkDisplay(g_keyFlat).c_str()); break;
        case 78: snprintf(name, ns, "%s  [5 = rebind]", tr("item.shot_key", "Screenshot key")); snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyShot) ? tr("val.press_key", "press a key...") : vkDisplay(g_keyShot).c_str()); break;
        case 44: snprintf(name, ns, "%s  [5 = rebind]", tr("item.mouse_blk_key", "Mouse block while driving key")); snprintf(val, vs, "%s", (g_rebind && g_rebindPtr == &g_keyMouseBlk) ? tr("val.press_key", "press a key...") : vkDisplay(g_keyMouseBlk).c_str()); break;
        case 45: case 46: case 47: case 48: case 65: case 69: case 108: case 138: case 139: case 140: case 141: case 142: {
            const int a = btnRowBind(i);
            snprintf(name, ns, i18n::trFmt("item.btn_fmt", "%s button"), trBindName(a));
            strncat(name, "  [5 = set, 4 = clear]", ns - strlen(name) - 1);
            if (g_padCap == a) snprintf(val, vs, "%s", a == 5 ? tr("val.press_axis", "press it / move the axis...") : tr("val.press_btn", "press a button..."));
            else if (g_bind[a].ax > 0) {
                char d[20];
                snprintf(d, sizeof d, "%.17s", g_bind[a].dev);
                snprintf(val, vs, "%s %s %d %c", d, tr("val.axis", "axis"), g_bind[a].ax - 1, g_bind[a].axDir > 0 ? '+' : '-');
            } else if (g_bind[a].nb > 0) {
                char b[48] = "";
                for (int j = 0; j < g_bind[a].nb; j++) { char t[8]; snprintf(t, sizeof t, "%s%d", j ? "+" : "", g_bind[a].btn[j]); strncat(b, t, sizeof b - strlen(b) - 1); }
                char d[20];
                snprintf(d, sizeof d, "%.17s", g_bind[a].dev);
                snprintf(val, vs, "%s #%s", d, b);
            } else snprintf(val, vs, "%s", a == 0 ? tr("val.lbrb_def", "LB+RB (default)") : (a == 1 ? tr("val.lb_def", "LB (default)") : (a == 5 ? tr("val.none_soil", "None (guessed from the soil)") : tr("val.none", "None"))));
            break;
        }
        case 49: case 50: case 51: case 52: case 66: case 109: {
            const int a = holdRowBind(i);
            snprintf(name, ns, i18n::trFmt("item.hold_fmt", "%s hold time"), trBindName(a));
            if (g_bind[a].hold <= 0.0f) snprintf(val, vs, "%s", tr("val.instant", "Instant"));
            else snprintf(val, vs, "%.1f s", g_bind[a].hold);
            break;
        }
        case 168:
            snprintf(name, ns, "%s", tr("item.cab_sway", "Body sway and bounce in the cab"));
            snprintf(val, vs, "%d %%", g_cabSway);
            break;
        case 169:
            snprintf(name, ns, "%s", tr("item.cab_horizon", "Stay level on slopes"));
            if (g_cabHorizon > 0 && !g_rotLock) snprintf(val, vs, "%d %% (%s)", g_cabHorizon, tr("val.needs_rot_lock", "needs rotation lock"));
            else snprintf(val, vs, "%d %%", g_cabHorizon);
            break;
        case 166: snprintf(name, ns, "%s  [5 = apply size]", tr("item.fov_h", "Field of view: horizontal")); snprintf(val, vs, "%d %%%s", g_fovPctH, sizePending() ? " *" : ""); break;
        case 167: snprintf(name, ns, "%s  [5 = apply size]", tr("item.fov_v", "Field of view: vertical")); snprintf(val, vs, "%d %%%s", g_fovPctV, sizePending() ? " *" : ""); break;
        case 62: snprintf(name, ns, "%s  [5]", tr("item.match_fov", "Match headset projection")); snprintf(val, vs, "%s", g_matchFov ? sOn : tr("val.off_sym", "Off (symmetric)")); break;
        case 54: snprintf(name, ns, "%s  [5]", tr("item.fov_render", "Foveated rendering")); snprintf(val, vs, "%s", g_fovMode == 0 ? sOff : (g_fovMode == 1 ? tr("val.fixed", "Fixed") : tr("val.tracked_eyes", "Tracked (eyes)"))); break;
        case 55: snprintf(name, ns, "%s", tr("item.fov_sharp", "Sharp zone")); snprintf(val, vs, "%d %%", g_fovInner); break;
        case 56: snprintf(name, ns, "%s", tr("item.fov_blend", "Blend zone ends at")); snprintf(val, vs, "%d %%", g_fovOuter); break;
        case 57: { const char *st[] = {tr("val.mild", "Mild"), tr("val.balanced", "Balanced"), tr("val.aggressive", "Aggressive")}; snprintf(name, ns, "%s", tr("item.fov_strength", "Strength")); snprintf(val, vs, "%s", st[g_fovStrength]); break; }
        case 63: snprintf(name, ns, "%s  [5]", tr("item.fov_debug", "Show foveated zones (debug)")); snprintf(val, vs, "%s", g_fovDebug ? sOn : sOff); break;
        case 58: snprintf(name, ns, "%s", tr("item.fov_cx", "Sharp zone centre X")); snprintf(val, vs, "%+d %%", g_fovX); break;
        case 59: snprintf(name, ns, "%s", tr("item.fov_cy", "Sharp zone centre Y")); snprintf(val, vs, "%+d %%", g_fovY); break;
        case 60:
            snprintf(name, ns, "%s", tr("item.fov_status", "Foveated status"));
            if (!g_fovMode) snprintf(val, vs, "%s", tr("val.fov_off", "off"));
            else if (!g_xrOk) snprintf(val, vs, "%s", tr("val.fov_wait_hmd", "waiting for the headset"));
            else if (!g_vrsSet) snprintf(val, vs, "%s", tr("val.fov_old_sdl", "SDL3_real.dll is old, rebuild"));
            else if (g_vrsTier >= 0 && g_vrsTier < 2) snprintf(val, vs, "%s", tr("val.fov_no_vrs2", "GPU lacks VRS tier 2"));
            else if (g_vrsBuilt) snprintf(val, vs, "%s", g_fovMode == 2 ? (g_vrsTracking ? tr("val.fov_eyes", "following your eyes") : tr("val.fov_no_gaze", "no gaze data, fixed")) : tr("val.fov_active", "active"));
            if (g_vrsBuilt && g_fovMode == 2 && g_vrsTracking) snprintf(val, vs, "%s %+.0f / %+.0f %s", tr("val.eyes", "eyes"), g_gazeHeadYaw, g_gazeHeadPitch, tr("unit.deg", "deg"));
            else if (!val[0]) snprintf(val, vs, "%s", tr("val.starting", "starting..."));
            break;
        case 61: {
            snprintf(name, ns, "%s", tr("item.eye_tracking", "Eye tracking"));
            const int gs = vrxr::gazeStatus();
            if (gs == 2) snprintf(val, vs, "%s %+.0f / %+.0f %s", tr("val.live", "live"), g_gazeHeadYaw, g_gazeHeadPitch, tr("unit.deg", "deg"));
            else snprintf(val, vs, "%s", gs == 0 ? tr("val.not_offered", "not offered") : tr("val.no_data", "no data"));
            break;
        }
        case 40: snprintf(name, ns, "%s  [5 = apply now]", tr("item.render_scale", "Render scale")); snprintf(val, vs, "%d %%%s", g_renderScale, sizePending() ? " *" : ""); break;
        case 157: {
            Uint32 w = 0, h = 0;
            snprintf(name, ns, "%s  [5]", tr("item.res_from", "Resolution from"));
            if (!g_hmdRes) snprintf(val, vs, "%s (%u x %u)", tr("val.monitor", "Monitor"), (unsigned)g_eyeW, (unsigned)g_eyeH);
            else if (wantFix(w, h)) snprintf(val, vs, "%s (%u x %u)", tr("val.headset", "Headset"), (unsigned)w, (unsigned)h);
            else snprintf(val, vs, "%s", tr("val.headset", "Headset"));
            break;
        }
        case 171: {  // v1.1.6-test1: reverse camera
            const char *m[] = {sOff, tr("val.when_reversing", "When reversing"), tr("val.always", "Always")};
            snprintf(name, ns, "%s", tr("item.rear_cam", "Parking camera"));
            snprintf(val, vs, "%s", m[g_rcMode]);
            break;
        }
        case 196: snprintf(name, ns, "%s", tr("item.rear_cam_stay", "Stay on after moving forward")); snprintf(val, vs, "%.1f s", g_rcStayS); break;
        case 197: snprintf(name, ns, "%s", tr("item.rear_cam_fade", "Fade out")); if (g_rcFadeS > 0.0f) snprintf(val, vs, "%.1f s", g_rcFadeS); else snprintf(val, vs, "%s", sOff); break;
        case 172: snprintf(name, ns, "%s", tr("item.rear_cam_back", "Camera distance behind")); snprintf(val, vs, "%.2f m", rcS().back); break;
        case 189: snprintf(name, ns, "%s", tr("item.rear_cam_side", "Camera left / right")); snprintf(val, vs, "%+.2f m", rcS().side); break;
        case 173: snprintf(name, ns, "%s", tr("item.rear_cam_up", "Camera height")); snprintf(val, vs, "%.2f m", rcS().up); break;
        case 174: snprintf(name, ns, "%s", tr("item.rear_cam_pitch", "Camera tilt down")); snprintf(val, vs, "%.1f %s", rcS().pitch, tr("unit.deg", "deg")); break;
        case 190: snprintf(name, ns, "%s", tr("item.rear_cam_yaw", "Camera turn left / right")); snprintf(val, vs, "%+.1f %s", rcS().yaw, tr("unit.deg", "deg")); break;
        case 175: snprintf(name, ns, "%s", tr("item.rear_cam_fov", "Camera field of view")); snprintf(val, vs, "%.1f %s", rcS().fov, tr("unit.deg", "deg")); break;
        case 177: snprintf(name, ns, "%s", tr("item.rear_cam_bright", "Picture brightness")); snprintf(val, vs, "%.0f %%", rcS().bright); break;
        case 191: snprintf(name, ns, "%s", tr("item.rear_cam_gamma", "Picture gamma")); snprintf(val, vs, "%.2f", rcS().gamma); break;
        case 192: snprintf(name, ns, "%s", tr("item.rear_cam_contrast", "Picture contrast")); snprintf(val, vs, "%.0f %%", rcS().contrast); break;
        case 193: snprintf(name, ns, "%s", tr("item.rear_cam_sat", "Picture colour")); snprintf(val, vs, "%.0f %%", rcS().sat); break;
        case 205: snprintf(name, ns, "%s  [5]", tr("item.air_clouds", "Volumetric clouds")); snprintf(val, vs, "%s", g_air.clouds ? sOn : sOff); break;
        case 206: snprintf(name, ns, "%s  [5]", tr("item.air_amount", "Cloud amount")); if (gfxOff(206)) snprintf(val, vs, "%s", sOff); else if (g_air.cloudAmount != 0.0f) snprintf(val, vs, "%+.0f %%", g_air.cloudAmount); else snprintf(val, vs, "%s", tr("val.as_game", "As the game")); break;
        case 226: snprintf(name, ns, "%s  [5]", tr("item.air_contrast", "Cloud contrast")); if (gfxOff(226)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", lookValue(226) * 100.0f); break;
        case 207: snprintf(name, ns, "%s  [5]", tr("item.air_thick", "Cloud thickness")); if (gfxOff(207)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f m", g_air.cloudThick); break;
        case 208: snprintf(name, ns, "%s  [5]", tr("item.water_refl", "Water reflections")); snprintf(val, vs, "%s", g_air.water ? sOn : sOff); break;
        case 209: snprintf(name, ns, "%s  [5]", tr("item.water_mirror", "Water: reflectivity")); if (gfxOff(209)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", lookValue(209) * 100.0f); break;
        case 210: snprintf(name, ns, "%s  [5]", tr("item.water_ripples", "Water: waves")); if (gfxOff(210)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", lookValue(210) * 100.0f); break;
        case 211: snprintf(name, ns, "%s  [5]", tr("item.water_murk", "Water: murkiness")); if (gfxOff(211)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", lookValue(211) * 100.0f); break;
        case 229: snprintf(name, ns, "%s  [5]", tr("item.water_rain", "Water: rain ripples")); if (gfxOff(229)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", lookValue(229) * 100.0f); break;
        case 219: snprintf(name, ns, "%s  [5]", tr("item.graphics_all", "Graphics improvements")); snprintf(val, vs, "%s", g_air.graphics ? sOn : sOff); break;
        case 216: snprintf(name, ns, "%s  [5]", tr("item.look_wet_shores", "Wet shorelines")); if (gfxOff(216)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", lookValue(216) * 100.0f); break;
        case 217: snprintf(name, ns, "%s  [5]", tr("item.look_ground_detail", "Ground detail")); if (gfxOff(217)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", lookValue(217) * 100.0f); break;
        case 218: snprintf(name, ns, "%s  [5]", tr("item.look_shine", "Vehicle shader")); if (gfxOff(218)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", lookValue(218) * 100.0f); break;
        case 220: snprintf(name, ns, "%s  [5]", tr("item.look_leaf_light", "Light through leaves")); if (gfxOff(220)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", lookValue(220) * 100.0f); break;
        case 221: snprintf(name, ns, "%s  [5]", tr("item.look_plant_patches", "Grass and tree colour patches")); if (gfxOff(221)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", lookValue(221) * 100.0f); break;
        case 223: snprintf(name, ns, "%s  [5]", tr("item.grass_height", "Grass height")); if (gfxOff(223)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", lookValue(223) * 100.0f); break;
        case 224: snprintf(name, ns, "%s", tr("item.grass_sway", "Grass sway in the wind")); snprintf(val, vs, "%.0f %%", g_air.grassSway * 100.0f); break;
        case 227: snprintf(name, ns, "%s  [5]", tr("item.air_shadows", "Cloud shadows")); if (gfxOff(227)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", g_air.cloudShadow * 100.0f); break;
        case 228: snprintf(name, ns, "%s  [5]", tr("item.air_layers", "Cloud layers")); if (gfxOff(228)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%d", g_air.cloudLayers); break;
        case 225: snprintf(name, ns, "%s  [5]", tr("item.tree_sway", "Tree sway in the wind")); if (gfxOff(225)) snprintf(val, vs, "%s", sOff); else snprintf(val, vs, "%.0f %%", lookValue(225) * 100.0f); break;
        case 213: { const char *q[] = {tr("val.low", "Low"), tr("val.medium", "Medium"), tr("val.high", "High")}; snprintf(name, ns, "%s  [5]", tr("item.air_quality", "Graphics quality")); snprintf(val, vs, "%s", q[g_air.quality]); break; }
        case 198: snprintf(name, ns, "%s  [5]", tr("item.rear_cam_in_veh", "Camera in this vehicle")); snprintf(val, vs, "%s", rcS().on ? sOn : sOff); break;
        case 194: snprintf(name, ns, "%s  [5]", tr("item.rear_cam_flip", "Mirror the picture")); snprintf(val, vs, "%s", rcS().flip ? sOn : sOff); break;
        case 195: snprintf(name, ns, "%s", tr("item.rear_cam_reset", "Reset this vehicle's settings")); break;
        case 178: {
            snprintf(name, ns, "%s", tr("item.rear_cam_for", "Settings for"));
            const int v = musCabSlot();
            const char *vn = v >= 0 && v < kVehN ? trVehName(v) : tr("val.this_vehicle", "this vehicle");
            if (g_rcCabCur >= 0) snprintf(val, vs, "%s", vn);
            else if (musCabOk()) snprintf(val, vs, i18n::trFmt("val.veh_not_changed_fmt", "%s (not changed yet)"), vn);
            else snprintf(val, vs, "%s", tr("val.new_vehicles", "vehicles not set up yet"));
            break;
        }
        case 179:
            snprintf(name, ns, "%s  [5, 4 = clear]", tr("item.rear_cam_place", "Place screen in this cab"));
            if (g_rcPlacing) snprintf(val, vs, "%s", tr("val.look_at_spot", "look at the spot..."));
            else if (!musCabOk()) snprintf(val, vs, "%s", tr("val.get_in_veh_first", "get in a vehicle first"));
            else snprintf(val, vs, "%s", g_rcCabCur >= 0 && g_rcCabs[g_rcCabCur].placed ? tr("val.placed", "placed") : tr("val.not_placed", "not placed"));
            break;
        case 180: snprintf(name, ns, "  %s", tr("item.rear_cam_w", "Screen width")); snprintf(val, vs, "%.1f cm", rcS().W * 100.0f); break;
        case 181: snprintf(name, ns, "  %s", tr("item.rear_cam_h", "Screen height")); snprintf(val, vs, "%.1f cm", rcS().H * 100.0f); break;
        case 182: case 183: case 184: case 185: case 186: case 187: {  // like the music player's rows 146-151
            static const char *nmDef[] = {"Move left / right", "Move down / up", "Move away / nearer", "Turn left / right", "Tilt back / forward", "Roll left / right"};
            static const char *nmKey[] = {"item.mus_move_lr", "item.mus_move_du", "item.mus_move_fb", "item.mus_turn_lr", "item.mus_tilt_bf", "item.mus_roll_lr"};
            snprintf(name, ns, "  %s", tr(nmKey[i - 182], nmDef[i - 182]));
            if (g_rcCabCur >= 0 && g_rcCabs[g_rcCabCur].placed) snprintf(val, vs, "%s", i <= 184 ? tr("val.step_cm", "0.5 cm, Shift 1 mm") : tr("val.step_deg", "1 deg, Shift 0.1 deg"));
            else snprintf(val, vs, "%s", tr("val.place_first", "place it first"));
            break;
        }
        case 188: snprintf(name, ns, "  %s", tr("item.mus_place_dist", "Placing distance")); snprintf(val, vs, "%.0f cm", g_rcPlaceD * 100.0f); break;
        case 176:
            snprintf(name, ns, "%s", tr("item.rear_cam_save", "Save camera picture"));
            snprintf(val, vs, "%s", g_rcPix.empty() ? tr("val.no_picture", "no picture yet") : tr("val.press_to_save", "press to save"));
            break;
        case 170: {
            float a, c, sx, sy;
            frustumParams(0, a, c, sx, sy);
            snprintf(name, ns, "%s", tr("item.outline_width", "Outline width (100 = as on a monitor)"));
            if (outline::factor(c, g_outlinePct) >= 1.0f) snprintf(val, vs, "%s", tr("val.games_own", "The game's own"));
            else snprintf(val, vs, "%d %%", g_outlinePct);
            break;
        }
        case 160: snprintf(name, ns, "%s  [5]", tr("item.hud_shape", "Game HUD shape")); snprintf(val, vs, "%s", !g_hudW ? tr("val.same_3d_fixed", "Same as the 3D view (fixed)") : g_hudOwn ? tr("val.monitor", "Monitor") : tr("val.same_3d", "Same as the 3D view")); break;
        case 70: {
            const char *vm[] = {sOff, tr("val.dynamic", "Dynamic"), tr("val.always", "Always")};
            snprintf(name, ns, "%s", tr("item.vignette", "Comfort vignette"));
            snprintf(val, vs, "%s", vm[g_vigMode]);
            break;
        }
        case 79: snprintf(name, ns, "%s", tr("item.mouse_smooth", "Mouse smoothing")); if (g_msSmoothMs) snprintf(val, vs, "%d ms", g_msSmoothMs); else snprintf(val, vs, "%s", sOff); break;
        case 71: snprintf(name, ns, "%s", tr("item.vig_strength", "Vignette strength")); snprintf(val, vs, "%d %%", g_vigPct); break;
        case 105: snprintf(name, ns, "%s", tr("item.vig_turn", "Vignette turn threshold (dynamic)")); snprintf(val, vs, "%d %s", g_vigDeg, tr("unit.deg_s", "deg/s")); break;
        case 74: snprintf(name, ns, "%s", tr("item.sim_strength", "Motion strength")); snprintf(val, vs, "%d %%", g_simStrength); break;
        case 76: snprintf(name, ns, "%s", tr("item.sim_tilt", "Tilt limit")); snprintf(val, vs, "%d %s", g_simTiltMax, tr("unit.deg", "deg")); break;
        case 77:
            snprintf(name, ns, "%s", g_simTestMs ? tr("item.sim_test_run", "Rig test: RUNNING (5 = stop)") : tr("item.sim_test", "Rig test sweep, 12 s  [5]"));
            break;
        case 27: snprintf(name, ns, "%s  [5]", tr("item.couple_axes", "Head coupling axes")); snprintf(val, vs, "%s", g_cplAxes ? tr("val.horiz_only", "Horizontal only") : tr("val.both", "Both")); break;
        case 80: snprintf(name, ns, "%s  [5]", tr("item.cab_rot_lock", "Cockpit rotation lock")); snprintf(val, vs, "%s", g_rotLock ? (g_rotLockOn ? tr("val.on_active", "On (active)") : sOn) : sOff); break;
        case 106: snprintf(name, ns, "%s  [5]", tr("item.play_flat", "Play flat on the monitor")); snprintf(val, vs, i18n::trFmt("val.back_to_vr_fmt", "%s = back to VR"), vkDisplay(g_keyFlat).c_str()); break;
        case 26: snprintf(name, ns, "%s  [5]", tr("item.loading_scr", "Loading screen")); snprintf(val, vs, "%s", g_loadScr ? sOn : sOff); break;
        case 90: case 91: case 92: case 93: case 94: case 95: case 96: case 97: case 98: case 99:
            snprintf(name, ns, "%s", trFxName(i - 90)); snprintf(val, vs, "%d %%", g_fx[g_fxDev][i - 90]); break;
        case 100: snprintf(name, ns, "%s  [5 = switch]", tr("item.ffb_adjusting", "Adjusting")); snprintf(val, vs, "%s", g_fxDev ? tr("val.joystick", "Joystick") : tr("val.wheel", "Wheel")); break;
        case 68: snprintf(name, ns, "%s  [5]", tr("item.ffb_tp", "Force feedback in third person")); snprintf(val, vs, "%s", g_ffbTp ? tr("val.on_tool_fx", "On (tool effects)") : tr("val.off_light_ctr", "Off (light centring)")); break;
        case 67: { const char *dm[] = {sOff, tr("val.wheel", "Wheel"), tr("val.joystick", "Joystick"), tr("val.both", "Both")}; snprintf(name, ns, "%s", tr("item.ffb_debug", "Debug overlay")); snprintf(val, vs, "%s", dm[g_ffbDbgMode & 3]); break; }
        case 64: snprintf(name, ns, "%s  [5]", tr("item.cab_mouse_lock", "Lock mouse look in the cockpit")); snprintf(val, vs, "%s", g_mouseBlock ? sOn : sOff); break;
        case 81: snprintf(name, ns, "%s  [5]", tr("item.ffb_on", "Force feedback")); snprintf(val, vs, "%s", g_ffbOn ? sOn : sOff); break;
        case 82: snprintf(name, ns, "%s", tr("item.ffb_wheel_str", "Wheel strength")); snprintf(val, vs, "%d %%", g_ffbGain); break;
        case 89: snprintf(name, ns, "%s", tr("item.ffb_stick_str", "Joystick strength")); snprintf(val, vs, "%d %%", g_ffbStickPct); break;
        case 85: snprintf(name, ns, "%s", tr("item.ffb_spring", "Centring spring / damper")); snprintf(val, vs, "%d %%", g_ffbSpring); break;
        case 86: snprintf(name, ns, "%s", tr("item.ffb_effects", "Effects (slope, jolts, rumble)")); snprintf(val, vs, "%d %%", g_ffbFx); break;
        case 83: snprintf(name, ns, "%s", tr("val.wheel", "Wheel")); snprintf(val, vs, "%.40s", !g_ffbWheel[0] ? tr("val.auto", "Auto") : (!strcmp(g_ffbWheel, "none") ? tr("val.none", "None") : g_ffbWheel)); break;
        case 84: snprintf(name, ns, "%s", tr("item.ffb_stick_2ax", "Joystick (2 axes)")); snprintf(val, vs, "%.40s", !g_ffbStick[0] ? tr("val.auto", "Auto") : (!strcmp(g_ffbStick, "none") ? tr("val.none", "None") : g_ffbStick)); break;
        case 87: snprintf(name, ns, "%s", g_ffbTestMs ? tr("item.ffb_test_run", "Test: RUNNING (5 = stop)") : tr("item.ffb_test", "Test: push right, left, rumble  [5]")); break;
        case 88: snprintf(name, ns, "%s", tr("item.status", "Status")); snprintf(val, vs, "%.60s", !strcmp(g_ffbStatus, "Off") ? sOff : g_ffbStatus); break;
        case 22: snprintf(name, ns, "%s  [5]", tr("item.sim_on", "SimHub motion output")); snprintf(val, vs, "%s", g_simOn ? sOn : sOff); break;
        case 23: snprintf(name, ns, "%s", tr("item.sim_port", "SimHub UDP port")); snprintf(val, vs, "%d", g_simPort); break;
        case 43: {
            snprintf(name, ns, "%s", tr("item.sim_vehicle", "Vehicle for SimHub profile"));
            if (g_vehSel > 0) snprintf(val, vs, "%s", trVehName(g_vehSel - 1));
            else if (vehEffective() >= 0) snprintf(val, vs, "%s: %s", tr("val.auto", "Auto"), trVehName(vehEffective()));
            else snprintf(val, vs, "%s", tr("val.auto", "Auto"));
            break;
        }
        case 53: snprintf(name, ns, "%s  [5]", tr("item.sim_tp", "Third person motion (experimental)")); snprintf(val, vs, "%s", g_tpTrack ? sOn : tr("val.off_held", "Off (held)")); break;
        case 42: snprintf(name, ns, "%s", tr("item.sim_ramp", "View switch smoothing")); snprintf(val, vs, "%.1f s", g_simRampS); break;
        case 24: snprintf(name, ns, "%s", tr("item.sim_smooth", "Motion smoothing")); snprintf(val, vs, "%.0f ms", g_simSmoothMs); break;
        case 25: snprintf(name, ns, "%s", tr("item.status", "Status")); snprintf(val, vs, "%s", g_simStatus == 0 ? tr("val.disabled", "Disabled") : (g_simStatus == 1 ? tr("val.sim_idle", "Idle, not in a vehicle") : tr("val.sim_sending", "Sending motion"))); break;
        case 17: snprintf(name, ns, "%s  [5]", tr("item.couple_head", "Head-coupled camera (culling)")); snprintf(val, vs, "%s", g_couple ? (gamecam::directControl() ? tr("val.on_not_needed", "On (not needed: camera hook)") : sOn) : sOff); break;
        default: snprintf(name, ns, "%s", tr("item.fp_pitch", "First person: pitch")); snprintf(val, vs, "%+.0f %s", g_fpPitch, tr("unit.deg", "deg")); break;
    }
}
static bool g_adjFine = false;  // v1.0.7: Shift held (or Shift + numpad 4 / 6, which Windows turns into the arrow keys): finer music-card steps
static void panelAdjust(int i, int d) {
    if (gfxSwitch(i) >= 0) g_air.turn(gfxSwitch(i), true);  // a new number: on again
    const bool fine = g_adjFine || (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    switch (i) {
        case 1: g_pitchOff = clampf(g_pitchOff + 1.0f * d, -60.0f, 60.0f); break;
        case 2: g_heightOff = clampf(std::round((g_heightOff + 0.01f * d) * 100.0f) / 100.0f, -0.5f, 0.5f); break;
        case 162: g_hideDriver = !g_hideDriver; break;
        case 164: g_aimMode = (g_aimMode + 3 + (d > 0 ? 1 : -1)) % 3; break;
        case 165: g_aimHideCross = !g_aimHideCross; break;
        case 163: {
            const int v = seatVehicle();
            if (v >= 0) g_cabUpVeh[v] = clampf(std::round((g_cabUpVeh[v] + 0.01f * d) * 100.0f) / 100.0f, -0.5f, 0.5f);
            break;
        }
        case 3: g_fpOn = !g_fpOn; break;
        case 4: g_xrScale = clampf(std::round((g_xrScale + 0.05f * d) * 20.0f) / 20.0f, 0.1f, 10.0f); break;
        case 5: g_uiWidth = clampf(g_uiWidth + 0.1f * d, 0.5f, 6.0f); break;
        case 6: g_uiDist = clampf(g_uiDist + 0.1f * d, 0.4f, 6.0f); break;
        case 7: g_cursorMode = (g_cursorMode + 3 + d) % 3; break;
        case 8: g_cursorHide = clampf(g_cursorHide + 0.5f * d, 0.3f, 30.0f); break;
        case 9: g_mirror = (g_mirror + 3 + d) % 3; break;
        case 199: { const float g = fine ? 100.0f : 20.0f; g_fpSmooth = clampf(std::round(g_fpSmooth * g + d) / g, 0.0f, cabmotion::kWalkMost); break; }
        case 204: g_fpTurn = clampf(std::round(g_fpTurn * 100.0f + d) / 100.0f, 0.0f, cabmotion::kTurnMost); break;
        case 200: g_rideOn = !g_rideOn; break;
        case 201: { const float g = fine ? 100.0f : 20.0f; g_rideUp = clampf(std::round(g_rideUp * g + d) / g, -1.0f, 3.0f); break; }
        case 202: { const float g = fine ? 100.0f : 20.0f; g_rideFwd = clampf(std::round(g_rideFwd * g + d) / g, -2.0f, 2.0f); break; }
        case 203: { const float g = fine ? 100.0f : 20.0f; g_rideSmooth = clampf(std::round(g_rideSmooth * g + d) / g, 0.0f, 0.5f); break; }
        case 14: g_fpUp = clampf(g_fpUp + 0.05f * d, -2.0f, 3.0f); break;
        case 158: g_cabFwd = clampf(std::round((g_cabFwd + 0.01f * d) * 100.0f) / 100.0f, -0.5f, 0.5f); break;
        case 159: {
            const int v = seatVehicle();
            if (v >= 0) g_cabFwdVeh[v] = clampf(std::round((g_cabFwdVeh[v] + 0.01f * d) * 100.0f) / 100.0f, -0.5f, 0.5f);
            break;
        }
        case 15: g_fpFwd = clampf(g_fpFwd + 0.05f * d, -2.0f, 2.0f); break;
        case 16: g_fpPitch = clampf(g_fpPitch + 1.0f * d, -45.0f, 45.0f); break;
        case 17: g_couple = !g_couple; break;
        case 20: g_autoRecenter = !g_autoRecenter; break;
        case 21: g_arSecs = clampf(g_arSecs + 1.0f * d, 1.0f, 30.0f); break;
        case 22: g_simOn = !g_simOn; break;
        case 81: g_ffbOn = !g_ffbOn; break;
        case 90: case 91: case 92: case 93: case 94: case 95: case 96: case 97: case 98: case 99: g_fx[g_fxDev][i - 90] = (int)clampf((float)(g_fx[g_fxDev][i - 90] + 10 * d), 0.0f, 300.0f); break;
        case 100: g_fxDev = 1 - g_fxDev; if (g_panelSel >= tabCount(g_panelTab)) g_panelSel = tabCount(g_panelTab) - 1; break;
        case 67: g_ffbDbgMode = (g_ffbDbgMode + 4 + d) % 4; break;
        case 68: g_ffbTp = !g_ffbTp; break;
        case 102: g_perfHud = !g_perfHud; break;
        case 103: g_vehRecenter = !g_vehRecenter; break;
        case 104: g_gameClock = !g_gameClock; break;
        case 64: g_mouseBlock = !g_mouseBlock; g_cockpitMouseLock = g_mouseBlock; break;
        case 82: g_ffbGain = (int)clampf((float)(g_ffbGain + 10 * d), 0.0f, 200.0f); break;
        case 89: g_ffbStickPct = (int)clampf((float)(g_ffbStickPct + 10 * d), 0.0f, 200.0f); break;
        case 85: g_ffbSpring = (int)clampf((float)(g_ffbSpring + 10 * d), 0.0f, 200.0f); break;
        case 86: g_ffbFx = (int)clampf((float)(g_ffbFx + 10 * d), 0.0f, 200.0f); break;
        case 83: ffbCycle(g_ffbWheel, sizeof g_ffbWheel, d); break;
        case 84: ffbCycle(g_ffbStick, sizeof g_ffbStick, d); break;
        case 23: g_simPort = (int)clampf((float)(g_simPort + d), 1024.0f, 65535.0f); break;
        case 24: g_simSmoothMs = clampf(g_simSmoothMs + 10.0f * d, 20.0f, 500.0f); break;
        case 43: { const int n = g_vehicles.count() + 1; g_vehSel = (g_vehSel + n + d) % n; } break;
        case 53: g_tpTrack = !g_tpTrack; break;
        case 42: g_simRampS = clampf(g_simRampS + 0.1f * d, 0.1f, 3.0f); break;
        case 27: g_cplAxes = 1 - g_cplAxes; break;
        case 80: g_rotLock = !g_rotLock; break;
        case 45: case 46: case 47: case 48: case 65: case 69: case 108: case 138: case 139: case 140: case 141: case 142: if (d < 0) bindReset(btnRowBind(i)); break;
        case 49: case 50: case 51: case 52: case 66: case 109: { float &h = g_bind[holdRowBind(i)].hold; h = clampf(std::round((h + 0.5f * d) * 2.0f) / 2.0f, 0.0f, 10.0f); break; }
        case 133: case 134: case 135: case 136: case 137: if (d < 0) { g_keyMus[i - 133] = 0; logf("key %s cleared", kMusKeyName[i - 133]); } break;
        case 120: musicCmd(3); break;
        case 125: g_musVol = (int)clampf((float)(g_musVol + 5 * d), 0.0f, 100.0f); musicEnsure(); music::setVolume(g_musVol); musicShow(); break;
        case 126: g_musShuffle = !g_musShuffle; if (g_musStarted) music::setShuffle(g_musShuffle); break;
        case 129: g_musPopup = !g_musPopup; break;
        case 152: g_musAlpha = (int)clampf((float)(g_musAlpha + (fine ? 1 : 5) * d), 10.0f, 100.0f); break;
        case 143: g_musCab = (g_musCab + 3 + d) % 3; break;
        case 144:
            if (g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size()) {
                float &w = g_musSpots[g_musSpotCur].W;
                const float g = fine ? 1000.0f : 200.0f;  // 1 mm / 0.5 cm
                w = clampf(std::round(w * g + d) / g, 0.04f, 0.60f);
                saveSettings();
            } else { const float g = fine ? 200.0f : 50.0f; g_musCabW = clampf(std::round(g_musCabW * g + d) / g, 0.08f, 0.60f); }
            break;
        case 153:
            if (g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size()) {
                MusSpot &sp = g_musSpots[g_musSpotCur];
                const float g = fine ? 1000.0f : 200.0f;
                sp.H = clampf(std::round(sp.H * g + d) / g, std::fmax(0.01f, sp.W * 0.12f), std::fmin(0.60f, sp.W * 1.2f));
                saveSettings();
            } else g_musAsp = fine ? clampf(std::round(g_musAsp * 200.0f + d) / 200.0f, 0.12f, 1.20f) : clampf(std::round(g_musAsp * 100.0f + 2 * d) / 100.0f, 0.12f, 1.20f);
            break;
        case 146: case 147: case 148: case 149: case 150: case 151:
            if (g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size()) {
                MusSpot &sp = g_musSpots[g_musSpotCur];
                float Rl[9];
                quatToMat(sp.Q, Rl);  // card -> cab axes: card x right, y up, z out of its face (towards you)
                if (i <= 148) {
                    const int ax = i - 146;
                    const float st = (fine ? 0.001f : 0.005f) * g_xrScale * (float)d;  // 0.5 cm (Shift: 1 mm) in game units
                    for (int k = 0; k < 3; k++) sp.A[k] += Rl[k * 3 + ax] * st;
                } else {
                    const int ax = i == 149 ? 1 : (i == 150 ? 0 : 2);  // turn about the card's up axis, tilt about its right axis, roll about its face normal
                    const float ang = (i == 149 ? -1.0f : 1.0f) * (fine ? 0.00174533f : 0.0174533f) * (float)d, s2 = std::sin(ang * 0.5f);
                    float dq[4] = {0, 0, 0, std::cos(ang * 0.5f)}, nq[4];
                    dq[ax] = s2;
                    quatMul(sp.Q, dq, nq);
                    quatNormalize(nq);
                    memcpy(sp.Q, nq, sizeof nq);
                }
                g_musMatchNeed = true;  // the offset from the cab reference part is worked out again
                saveSettings();
            }
            break;
        case 145: { const float g = fine ? 100.0f : 20.0f; g_musPlaceD = clampf(std::round(g_musPlaceD * g + d) / g, 0.25f, 1.50f); break; }
        case 132:
            if (d < 0 && g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size()) {
                logf("music: cab %d spot cleared", g_musSpotCur + 1);
                g_musSpots.erase(g_musSpots.begin() + g_musSpotCur);
                g_musSpotCur = -1;
                saveSettings();
            }
            break;
        case 130: g_musPopupS = (int)clampf((float)(g_musPopupS + d), 1.0f, 30.0f); break;
        case 131: g_musAutoplay = !g_musAutoplay; break;
        case 40: g_renderScale = (int)clampf((float)(g_renderScale + 5 * d), 50.0f, 150.0f); break;
        case 168: g_cabSway = (int)clampf((float)(g_cabSway + 10 * d), 0.0f, 200.0f); break;
        case 169: g_cabHorizon = (int)clampf((float)(g_cabHorizon + 10 * d), 0.0f, 100.0f); break;
        case 166: g_fovPctH = (int)clampf((float)(g_fovPctH + 5 * d), 50.0f, 100.0f); vrxr::setFovScale(g_fovPctH / 100.0f, g_fovPctV / 100.0f); break;
        case 167: g_fovPctV = (int)clampf((float)(g_fovPctV + 5 * d), 50.0f, 100.0f); vrxr::setFovScale(g_fovPctH / 100.0f, g_fovPctV / 100.0f); break;
        case 170: g_outlinePct = (int)clampf((float)(g_outlinePct + 10 * d), 50.0f, 300.0f); break;
        case 171: g_rcMode = (g_rcMode + 3 + d) % 3; break;
        case 196: { const float g = fine ? 10.0f : 1.0f; g_rcStayS = clampf(std::round(g_rcStayS * g + d) / g, 0.0f, 60.0f); break; }
        case 197: { const float g = fine ? 10.0f : 2.0f; g_rcFadeS = clampf(std::round(g_rcFadeS * g + d) / g, 0.0f, 10.0f); break; }
        case 172: case 173: case 174: case 175: case 177: case 180: case 181: case 189: case 190: case 191: case 192: case 193: {  // Shift: a tenth of the step
            RcSet &r = rcEdit();
            const auto step = [&](float &v, float st) { const float g = (fine ? 10.0f : 1.0f) / st; v = std::round(v * g + (float)d) / g; };
            switch (i) {
                case 172: step(r.back, 0.1f); break;
                case 173: step(r.up, 0.1f); break;
                case 189: step(r.side, 0.1f); break;
                case 174: step(r.pitch, 1.0f); break;
                case 190: { const float s = r.flip ? -1.0f : 1.0f; r.yaw *= s; step(r.yaw, 1.0f); r.yaw *= s; break; }  // to the right in the picture
                case 175: step(r.fov, 1.0f); break;
                case 177: step(r.bright, 10.0f); break;
                case 191: step(r.gamma, 0.1f); break;
                case 192: step(r.contrast, 10.0f); break;
                case 193: step(r.sat, 10.0f); break;
                case 180: step(r.W, 0.01f); break;
                default: step(r.H, 0.01f); break;
            }
            rcClamp(r);
            break;
        }
        case 194: { RcSet &r = rcEdit(); r.flip = !r.flip; break; }
        case 219: g_air.graphics = !g_air.graphics; break;
        case 228: g_air.cloudLayers = (int)clampf((float)(g_air.cloudLayers + d), 1.0f, 3.0f); break;
        case 205: g_air.clouds = !g_air.clouds; break;
        case 206: g_air.cloudAmount = clampf(g_air.cloudAmount + (fine ? 1.0f : 5.0f) * d, -50.0f, 50.0f); break;
        case 207: g_air.cloudThick = clampf(g_air.cloudThick + (fine ? 5.0f : 25.0f) * d, 50.0f, 400.0f); break;
        case 208: g_air.water = !g_air.water; break;
        case 223: { float &v = lookValue(i); v = clampf(std::round(v * 100.0f + (fine ? 1.0f : 10.0f) * d) / 100.0f, 0.5f, 2.0f); break; }
        case 226: { float &v = lookValue(i); v = clampf(std::round(v * 100.0f + (fine ? 1.0f : 10.0f) * d) / 100.0f, 0.0f, 2.0f); break; }
        case 224: case 225: { float &v = lookValue(i); v = clampf(std::round(v * 100.0f + (fine ? 1.0f : 10.0f) * d) / 100.0f, 0.0f, 3.0f); break; }
        case 209: case 210: case 211: case 216: case 217: case 218: case 220: case 221: case 227: case 229: { float &v = lookValue(i); v = clampf(std::round(v * 100.0f + (fine ? 1.0f : 10.0f) * d) / 100.0f, 0.0f, 1.0f); break; }
        case 213: g_air.quality = (int)clampf((float)(g_air.quality + d), 0.0f, 2.0f); break;
        case 198: { RcSet &r = rcEdit(); r.on = !r.on; break; }
        case 182: case 183: case 184: case 185: case 186: case 187: rcMoveScreen(i, d, fine); break;
        case 188: { const float g = fine ? 100.0f : 20.0f; g_rcPlaceD = clampf(std::round(g_rcPlaceD * g + d) / g, 0.25f, 1.50f); break; }
        case 179: if (d < 0) rcUnplace(); break;
        case 62: g_matchFov = !g_matchFov; break;
        case 160: g_hudOwn = !g_hudOwn; break;
        case 157: g_hmdRes = !g_hmdRes; applyRenderScale(); break;
        case 70: g_vigMode = (g_vigMode + 3 + d) % 3; break;
        case 79: g_msSmoothMs = (int)clampf((float)(g_msSmoothMs + 5 * d), 0.0f, 100.0f); break;
        case 71: g_vigPct = (int)clampf((float)(g_vigPct + 10 * d), 10.0f, 300.0f); break;
        case 105: {  // 2 deg/s steps up to 20, then 5, then 10 above 100
            const int st = (d > 0 ? g_vigDeg >= 100 : g_vigDeg > 100) ? 10 : (d > 0 ? g_vigDeg >= 20 : g_vigDeg > 20) ? 5 : 2;
            g_vigDeg = (int)clampf((float)(g_vigDeg + st * d), 0.0f, 360.0f);
            break;
        }
        case 74: g_simStrength = (int)clampf((float)(g_simStrength + 10 * d), 0.0f, 200.0f); break;
        case 76: g_simTiltMax = (int)clampf((float)(g_simTiltMax + 5 * d), 10.0f, 90.0f); break;
        case 54: g_fovMode = (g_fovMode + 3 + d) % 3; break;
        case 55: g_fovInner = (int)clampf((float)(g_fovInner + 5 * d), 10.0f, 95.0f); if (g_fovOuter < g_fovInner + 5) g_fovOuter = g_fovInner + 5; break;
        case 56: g_fovOuter = (int)clampf((float)(g_fovOuter + 5 * d), (float)g_fovInner + 5.0f, 150.0f); break;
        case 57: g_fovStrength = (g_fovStrength + 3 + d) % 3; break;
        case 63: g_fovDebug = 1 - g_fovDebug; break;
        case 58: g_fovX = (int)clampf((float)(g_fovX + d), -40.0f, 40.0f); break;
        case 59: g_fovY = (int)clampf((float)(g_fovY + d), -40.0f, 40.0f); break;
        default: break;
    }
    g_panelDirty = true;
}
static void panelAction(int i) {
    if (btnRowBind(i) >= 0) {
        g_padCap = btnRowBind(i);
        g_padCapT0 = GetTickCount64();
        g_padCapArmed = false;
    } else if (keyRowPtr(i)) {
        g_rebindPtr = keyRowPtr(i);
        g_rebind = true;
        for (int k = 1; k < 255; k++) g_rbHeld[k] = (GetAsyncKeyState(k) & 0x8000) != 0;
    } else if (i == 11) g_recenter = true;
    else if (i == 120) musicCmd(3);
    else if (i == 121) musicCmd(0);
    else if (i == 122) musicCmd(1);
    else if (i == 123) musicCmd(2);
    else if (i == 126) { g_musShuffle = !g_musShuffle; if (g_musStarted) music::setShuffle(g_musShuffle); }
    else if (i == 127) { if (g_musStarted) music::rescan(musicFolder()); else musicEnsure(); }
    else if (i == 128) { if (g_musStarted) music::reloadStations(); else musicEnsure(); }
    else if (i == 129) g_musPopup = !g_musPopup;
    else if (i == 132) musicPlaceStart();
    else if (i == 143) g_musCab = (g_musCab + 1) % 3;
    else if (i == 131) g_musAutoplay = !g_musAutoplay;
    else if (i == 106) { if (g_xrOk) { g_flatReq = true; logf("flat mode: on requested (VR menu)"); } }
    else if (i == 3) g_fpOn = !g_fpOn;
    else if (i == 200) g_rideOn = !g_rideOn;
    else if (i == 17) g_couple = !g_couple;
    else if (i == 19) {  // recalibrate the mouse sensitivity (also forgets the adapted per-mode values)
        g_kY = g_kP = 0.0f;
        memset(g_modeK, 0, sizeof g_modeK);
        g_cplI[0] = g_cplI[1] = 0.0f;
        g_fpOver = 0.0f;
        g_cplRecal = true;
    } else if (i == 20) g_autoRecenter = !g_autoRecenter;
    else if (i == 22) g_simOn = !g_simOn;
    else if (i == 81) g_ffbOn = !g_ffbOn;
    else if (i == 100) { g_fxDev = 1 - g_fxDev; if (g_panelSel >= tabCount(g_panelTab)) g_panelSel = tabCount(g_panelTab) - 1; }
    else if (i == 67) g_ffbDbgMode = (g_ffbDbgMode + 1) % 4;
    else if (i == 68) g_ffbTp = !g_ffbTp;
    else if (i == 102) g_perfHud = !g_perfHud;
    else if (i == 103) g_vehRecenter = !g_vehRecenter;
    else if (i == 171) g_rcMode = (g_rcMode + 1) % 3;
    else if (i == 176) g_rcSaveReq = true;
    else if (i == 179) rcPlaceStart();
    else if (i == 194) { RcSet &r = rcEdit(); r.flip = !r.flip; }
    else if (i == 219) { g_air.graphics = !g_air.graphics; logf("graphics improvements: %s", g_air.graphics ? "on" : "off"); }
    else if (i == 205) { g_air.clouds = !g_air.clouds; logf("clouds: %s", g_air.clouds ? "on" : "off"); }
    else if (i == 208) { g_air.water = !g_air.water; logf("water reflections: %s", g_air.water ? "on" : "off"); }
    else if (gfxSwitch(i) >= 0) { gfxToggle(i); logf("graphics: item %d %s", i, gfxOff(i) ? "off" : "on"); }
    else if (i == 213) g_air.quality = (g_air.quality + 1) % 3;
    else if (i == 198) { RcSet &r = rcEdit(); r.on = !r.on; logf("reverse camera: %s in cab %d", r.on ? "used" : "not used", g_rcCabCur + 1); }
    else if (i == 195) rcReset();
    else if (i == 104) g_gameClock = !g_gameClock;
    else if (i == 64) { g_mouseBlock = !g_mouseBlock; g_cockpitMouseLock = g_mouseBlock; }
    else if (i == 87) g_ffbTestMs = g_ffbTestMs ? 0 : (g_ffbOn ? GetTickCount64() : 0);
    else if (i == 83) ffbCycle(g_ffbWheel, sizeof g_ffbWheel, 1);
    else if (i == 84) ffbCycle(g_ffbStick, sizeof g_ffbStick, 1);
    else if (i == 53) g_tpTrack = !g_tpTrack;
    else if (i == 27) g_cplAxes = 1 - g_cplAxes;
    else if (i == 40 || i == 166 || i == 167) applyRenderScale();
    else if (i == 70) g_vigMode = (g_vigMode + 1) % 3;
    else if (i == 164) g_aimMode = (g_aimMode + 1) % 3;
    else if (i == 165) g_aimHideCross = !g_aimHideCross;
    else if (i == 77) g_simTestMs = g_simTestMs ? 0 : (g_simOn ? GetTickCount64() : 0);
    else if (i == 54) g_fovMode = (g_fovMode + 1) % 3;
    else if (i == 63) g_fovDebug = 1 - g_fovDebug;
    else if (i == 62) g_matchFov = !g_matchFov;
    else if (i == 160) g_hudOwn = !g_hudOwn;
    else if (i == 162) g_hideDriver = !g_hideDriver;
    else if (i == 157) { g_hmdRes = !g_hmdRes; applyRenderScale(); }
    else if (i == 26) { g_loadScr = !g_loadScr; vrxr::setLoadingEnabled(g_loadScr || g_flat); }
    g_panelDirty = true;
}

// Paper-and-stationery look to match the game's own menus (cream sheets, ink rules, red stamps), drawn with GDI+.
static ULONG_PTR g_gdipTok = 0;
static float g_arFrac = 1.0f;
static std::wstring wide(const char *s) {  // v0.9.99: UTF-8 when the text is valid UTF-8 (song titles), else Latin-1
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, nullptr, 0);
    if (n > 1) { std::wstring w((size_t)n, L'\0'); MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, &w[0], n); w.resize((size_t)n - 1); return w; }
    std::wstring w;
    while (*s) w.push_back((wchar_t)(unsigned char)*s++);
    return w;
}

static void ensureGdip() {
    static std::mutex m;
    std::lock_guard<std::mutex> lk(m);
    if (g_gdipTok) return;
    Gdiplus::GdiplusStartupInput gin;
    Gdiplus::GdiplusStartup(&g_gdipTok, &gin, nullptr);
}

static const wchar_t *kLoadTips[] = {
    L"Packing the dirt, one lap at a time...", L"Watering the track. Mud is a feature.", L"Checking tyre pressure. Mostly guessing.",
    L"Sliding sideways is still a form of forward.", L"Tightening the roll cage...", L"Warming up the engine and your nerves.",
    L"Brake late, pray early.", L"Loading dust. Lots of dust.", L"Finding grip. Please hold...", L"Polishing the trophy. It'll get dirty anyway.",
    L"The flagger is still looking for the flag.", L"Mud on the visor, smile on the face.", L"Tearing down the wall... again.",
    L"Digging deeper...", L"Moving dirt from here to there. Mostly there.", L"The hole is always bigger than you planned.",
    L"Sharpening the bucket teeth.", L"Dirt is just earth with an attitude.", L"Checking the dig site for buried regrets.",
    L"Dig first, ask questions later.", L"Hydraulics warming up. So is the coffee.", L"Shovel-ready since forever.",
    L"Dumping the load. Gently. Okay, not gently.", L"Digging a hole. Filling a different hole. Nobody asked why.",
    L"Moving the pile from the left pile to the right pile. Productivity!", L"If it's not buried, was it ever lost?",
    L"Excavating the answers. Found a boot.", L"Gravity does the heavy lifting. We just supervise.",
    L"Dirt under the nails, dirt on the screen, dirt in the soul.", L"Building a mountain, one scoop at a time.",
    L"Please do not dig up the cables. Again.", L"Local worm files complaint about the construction noise.",
    L"Dirt: now loading at 100% organic.",
};
// Loading screen (drawn on the watchdog thread, 640 x 320): a job ticket with a turning ring, same paper-and-ink style.
static void loadingRender(double t, uint8_t *rgba, uint32_t W, uint32_t H) {
    using namespace Gdiplus;
    ensureGdip();
    static HDC dc = nullptr;
    static void *bits = nullptr;
    if (!dc) {
        HDC sdc = GetDC(nullptr);
        dc = CreateCompatibleDC(sdc);
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = (LONG)W;
        bi.bmiHeader.biHeight = -(LONG)H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        HBITMAP bm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, sdc);
        if (!bm || !bits) { dc = nullptr; return; }
        SelectObject(dc, bm);
    }
    {
        Graphics g(dc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        std::unique_ptr<FontFamily> famP(new FontFamily(L"Bahnschrift"));
        if (!famP->IsAvailable()) famP.reset(new FontFamily(L"Segoe UI"));
        std::unique_ptr<FontFamily> monoP(new FontFamily(L"Consolas"));
        if (!monoP->IsAvailable()) monoP.reset(new FontFamily(L"Courier New"));
        FontFamily &fam = *famP, &mono = *monoP;
        const Color cInk(255, 38, 34, 30), cGrey(255, 118, 110, 98), cRed(255, 188, 50, 44), cTicket(255, 241, 228, 162);
        g.Clear(Color(255, 24, 26, 24));
        g.TranslateTransform((float)W / 2, (float)H / 2);
        g.RotateTransform(-1.2f);
        g.TranslateTransform(-(float)W / 2, -(float)H / 2);
        SolidBrush sh(Color(90, 0, 0, 0)), tk(cTicket), ink(cInk);
        g.FillRectangle(&sh, 38.0f, 38.0f, 568.0f, 250.0f);
        g.FillRectangle(&tk, 32.0f, 30.0f, 568.0f, 250.0f);
        Pen edge(Color(255, 206, 190, 120), 2.0f);
        g.DrawRectangle(&edge, 32.0f, 30.0f, 568.0f, 250.0f);
        SolidBrush bInk(cInk), bGrey(cGrey), bRed(cRed);
        StringFormat nf(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
        Font fTop(&mono, 20.0f, FontStyleBold, UnitPixel), fBig(&fam, 68.0f, FontStyleBold, UnitPixel), fSub(&fam, 22.0f, FontStyleBold, UnitPixel);
        g.DrawString(L"DIRT TOWN VR", -1, &fTop, PointF(60.0f, 50.0f), &nf, &bGrey);
        g.FillRectangle(&ink, 60.0f, 80.0f, 512.0f, 3.0f);
        // turning ring: a red arc of 100 degrees chasing round a pale track
        const float cx = 130.0f, cy = 185.0f, R = 52.0f;
        Pen track(Color(255, 214, 198, 134), 13.0f), arc(cRed, 13.0f);
        arc.SetStartCap(LineCapRound);
        arc.SetEndCap(LineCapRound);
        g.DrawEllipse(&track, cx - R, cy - R, 2 * R, 2 * R);
        const float a0 = (float)std::fmod(t * 240.0, 360.0);
        g.DrawArc(&arc, cx - R, cy - R, 2 * R, 2 * R, a0 - 90.0f, 100.0f);
        if (g_flat) {  // v0.9.97: flat mode panel instead of the loading text
            const std::wstring ft = i18n::trWS("ov.flat_mode", L"FLAT MODE");
            Font fFlatBig(&fam, ft.size() > 9 ? 54.0f : 68.0f, FontStyleBold, UnitPixel);
            g.DrawString(ft.c_str(), -1, &fFlatBig, PointF(206.0f, ft.size() > 9 ? 122.0f : 116.0f), &nf, &bInk);
            Font fTip(&fam, 18.5f, FontStyleBold, UnitPixel);
            StringFormat wf;
            const std::string k8 = vkDisplay(g_keyFlat);
            const std::wstring msg = i18n::trFmtW("ov.flat_mode_msg", L"Playing on the monitor. Press {0} to return to VR. The VR menu key shows the SimHub / FFB menu on the monitor.", {wide(k8.c_str())});
            g.DrawString(msg.c_str(), -1, &fTip,
                         RectF(206.0f, 204.0f, 372.0f, 68.0f), &wf, &bGrey);
            goto done;
        }
        {
        const int dots = (int)(t * 2.5) % 4;
        std::wstring lt = i18n::trWS("ov.loading", L"LOADING");
        const size_t baseLen = lt.size();
        for (int i = 0; i < dots; i++) lt += L".";
        Font fLoadBig(&fam, baseLen > 7 ? 48.0f : 68.0f, FontStyleBold, UnitPixel);
        g.DrawString(lt.c_str(), -1, &fLoadBig, PointF(206.0f, baseLen > 7 ? 128.0f : 116.0f), &nf, &bInk);
        static double lastT = 1e9;
        static int tipBase = -1;
        const int nTips = (int)(sizeof kLoadTips / sizeof kLoadTips[0]);
        if (t < lastT || tipBase < 0) tipBase = (tipBase < 0 ? (int)(GetTickCount64() / 7 % (unsigned)nTips) : tipBase + 1 + (int)(t * 1000.0) % 3);  // a new loading started: begin on a different phrase
        lastT = t;
        const int tip = (tipBase + (int)(t / 5.0)) % nTips;  // then a new phrase every 5 s
        char tk[24];
        snprintf(tk, sizeof tk, "tip.%d", tip + 1);
        Font fTip(&fam, 19.0f, FontStyleBold, UnitPixel);
        StringFormat wf;
        g.DrawString(i18n::trW(tk, kLoadTips[tip]), -1, &fTip, RectF(206.0f, 208.0f, 372.0f, 64.0f), &wf, &bGrey);
        }
    done:;
    }
    GdiFlush();
    const uint8_t *src = (const uint8_t *)bits;
    for (size_t i = 0; i < (size_t)W * H; i++) {
        rgba[4 * i + 0] = src[4 * i + 2];
        rgba[4 * i + 1] = src[4 * i + 1];
        rgba[4 * i + 2] = src[4 * i + 0];
        rgba[4 * i + 3] = 255;
    }
}

static bool ffbOverlayOn() { return g_ffbOn && g_ffbDbgMode != 0; }
static void drawPanel() {
    using namespace Gdiplus;
    if (!g_pdc) {
        ensureGdip();
        HDC sdc = GetDC(nullptr);
        g_pdc = CreateCompatibleDC(sdc);
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = PANEL_W;
        bi.bmiHeader.biHeight = -PANEL_H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        g_pbmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &g_pbits, nullptr, 0);
        ReleaseDC(nullptr, sdc);
        if (!g_pbmp || !g_pbits) return;
        SelectObject(g_pdc, g_pbmp);
        g_panelPix.assign((size_t)PANEL_W * PANEL_H * 4, 255);
    }
    if (!g_pbits) return;
    if (!tabShown(g_panelTab)) { int t = flatMenu() ? 4 : 0; while (t < NTAB && !tabShown(t)) t++; selectTab(t < NTAB ? t : 0); }
    {
        Graphics g(g_pdc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);

        std::unique_ptr<FontFamily> fh(new FontFamily(L"Bahnschrift"));
        if (!fh->IsAvailable()) fh.reset(new FontFamily(L"Segoe UI"));
        std::unique_ptr<FontFamily> fm(new FontFamily(L"Consolas"));
        if (!fm->IsAvailable()) fm.reset(new FontFamily(L"Courier New"));
        std::vector<std::unique_ptr<Font>> fontPool;
        auto F = [&](bool mono, float px, bool bold) -> Font & {
            fontPool.emplace_back(new Font(mono ? fm.get() : fh.get(), px, bold ? FontStyleBold : FontStyleRegular, UnitPixel));
            return *fontPool.back();
        };
        const Color cPaper(255, 238, 231, 208), cInk(255, 38, 34, 30), cGrey(255, 118, 110, 98), cRed(255, 188, 50, 44), cDot(255, 160, 152, 136),
            cTable(255, 60, 66, 54), cTicket(255, 241, 228, 162);
        auto text = [&](const std::wstring &t, const Font &f, const Color &c, float x, float y, float w, StringAlignment al, float h = 80.0f) {
            StringFormat sf(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
            sf.SetAlignment(al);
            SolidBrush br(c);
            g.DrawString(t.c_str(), -1, &f, RectF(x, y, w, h), &sf, &br);
        };
        auto textW = [&](const std::wstring &t, const Font &f) {
            StringFormat sf(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
            RectF bb;
            g.MeasureString(t.c_str(), -1, &f, PointF(0, 0), &sf, &bb);
            return bb.Width;
        };
        auto rrect = [&](GraphicsPath &gp, float x, float y, float w, float h, float r) {
            gp.AddArc(x, y, 2 * r, 2 * r, 180, 90);
            gp.AddArc(x + w - 2 * r, y, 2 * r, 2 * r, 270, 90);
            gp.AddArc(x + w - 2 * r, y + h - 2 * r, 2 * r, 2 * r, 0, 90);
            gp.AddArc(x, y + h - 2 * r, 2 * r, 2 * r, 90, 90);
            gp.CloseFigure();
        };
        auto stamp = [&](float cx, float cy, float w, float h, float ang, const std::wstring &t, float fpx) {
            g.TranslateTransform(cx, cy);
            g.RotateTransform(ang);
            GraphicsPath o, i;
            rrect(o, -w / 2, -h / 2, w, h, 6);
            rrect(i, -w / 2 + 5, -h / 2 + 5, w - 10, h - 10, 3);
            SolidBrush tint(Color(255, 240, 218, 208));
            g.FillPath(&tint, &o);
            Pen p1(cRed, 3.0f), p2(cRed, 1.5f);
            g.DrawPath(&p1, &o);
            g.DrawPath(&p2, &i);
            Font &f = F(false, fpx, true);
            text(t, f, cRed, -w / 2, -h / 2 + (h - fpx * 1.25f) / 2, w, StringAlignmentCenter);
            g.ResetTransform();
        };

        g.Clear(cTable);
        const bool countdown = !g_panelOpen && arActive();
        if (countdown) {  // job ticket with a ring that empties
            g.TranslateTransform(390, 350);
            g.RotateTransform(-1.2f);
            g.TranslateTransform(-390, -350);
            SolidBrush sh(Color(90, 0, 0, 0)), tk(cTicket);
            g.FillRectangle(&sh, 78.0f, 82.0f, 640.0f, 560.0f);
            g.FillRectangle(&tk, 70.0f, 70.0f, 640.0f, 560.0f);
            Pen edge(Color(255, 206, 190, 120), 2.0f);
            g.DrawRectangle(&edge, 70.0f, 70.0f, 640.0f, 560.0f);
            Font &fHead = F(false, 32, true), &fSmall = F(true, 18, false);
            SolidBrush ink(cInk);
            g.FillRectangle(&ink, 100.0f, 150.0f, 580.0f, 4.0f);
            Pen ringBg(Color(255, 214, 198, 134), 16.0f), ring(cRed, 16.0f);
            ring.SetStartCap(LineCapRound);
            ring.SetEndCap(LineCapRound);
            g.DrawEllipse(&ringBg, 240.0f, 230.0f, 300.0f, 300.0f);
            const float frac = g_arFrac < 0 ? 0 : (g_arFrac > 1 ? 1 : g_arFrac);
            if (frac > 0.004f) g.DrawArc(&ring, 240.0f, 230.0f, 300.0f, 300.0f, -90.0f, 360.0f * frac);
            char num[16];
            snprintf(num, sizeof num, "%d", g_arShown > 0 ? g_arShown : 1);
            Font &fBig = F(false, 190, true);
            {   // outline the digits and centre their bounding box on the ring (390, 380)
                FontFamily fam;
                fBig.GetFamily(&fam);
                GraphicsPath np;
                StringFormat nsf(StringFormatFlagsNoWrap);
                np.AddString(wide(num).c_str(), -1, &fam, FontStyleBold, 190.0f, PointF(0.0f, 0.0f), &nsf);
                RectF bb;
                np.GetBounds(&bb);
                Matrix mv;
                mv.Translate(390.0f - (bb.X + bb.Width / 2.0f), 380.0f - (bb.Y + bb.Height / 2.0f));
                np.Transform(&mv);
                SolidBrush numInk(cInk);
                g.FillPath(&numInk, &np);
            }
            stamp(560, 214, 230, 46, -5.0f, i18n::trWS("ov.recentering", L"RECENTERING"), 24);
            Font &fTxt = F(true, 16, true);
            text(i18n::trWS("ov.recenter_sit", L"SIT IN YOUR DRIVING POSITION, LOOK STRAIGHT AHEAD."), fTxt, cInk, 70, 548, 640, StringAlignmentCenter);
            text(i18n::trWS("ov.recenter_skip", L"PRESS THE RECENTER KEY TO SKIP THE WAIT."), fTxt, cGrey, 70, 578, 640, StringAlignmentCenter);
            g.ResetTransform();
        } else if (!g_panelOpen && ffbOverlayOn()) {  // force feedback debug overlay (v0.9.70): live output per device
            SolidBrush bg(Color(235, 24, 26, 22));
            g.FillRectangle(&bg, 0.0f, 0.0f, (float)PANEL_W, (float)PANEL_H);
            Font &fH = F(false, 26, true), &fL = F(false, 19, false), &fV = F(true, 17, true), &fS = F(true, 15, false);
            const Color cTxt(255, 232, 226, 208), cDim(255, 150, 146, 132), cBar(255, 214, 160, 60), cTool(255, 120, 190, 120), cNeg(255, 110, 170, 230);
            text(i18n::trWS("ov.ffb_debug_title", L"FORCE FEEDBACK  DEBUG"), fH, cTxt, 20, 10, 740, StringAlignmentNear);
            int shown[2], ns = 0;
            if (g_ffbDbgMode & 1) shown[ns++] = 0;
            if (g_ffbDbgMode & 2) shown[ns++] = 1;
            const float colW = (float)(PANEL_W - 40) / (float)ns;
            for (int c = 0; c < ns; c++) {
                const int r = shown[c];
                const FfbDbg d = g_ffbDbg[r];
                const float x0 = 20.0f + c * colW, bx = x0 + 150.0f, bw = colW - 175.0f;
                std::wstring title = r ? i18n::trWS("ov.ffb_joystick", L"JOYSTICK") : i18n::trWS("ov.ffb_wheel", L"WHEEL");
                text(title, fH, r ? cTool : cBar, x0, 52, colW - 10, StringAlignmentNear);
                text(d.on ? wide(d.name) : i18n::trWS("ov.ffb_no_dev", L"(no device)"), fS, cDim, x0, 86, colW - 10, StringAlignmentNear);
                text(d.test ? i18n::trWS("ov.ffb_st_test", L"TEST") : (d.tp ? (g_ffbTp ? i18n::trWS("ov.ffb_st_tp_on", L"THIRD PERSON (tool effects)") : i18n::trWS("ov.ffb_st_tp_off", L"THIRD PERSON (off, light centring)")) : (d.live ? i18n::trWS("ov.ffb_st_driving", L"DRIVING") : i18n::trWS("ov.ffb_st_idle", L"IDLE (light centring)"))), fS, d.test ? cRed : cDim, x0, 106, colW - 10, StringAlignmentNear);
                float y = 138.0f;
                auto bar = [&](const wchar_t *lab, float v, bool sgn, const Color &col, const wchar_t *extra) {
                    text(lab, fL, cTxt, x0, y, 150, StringAlignmentNear);
                    SolidBrush back(Color(255, 52, 54, 48)), fill(col), neg(cNeg);
                    g.FillRectangle(&back, bx, y + 4.0f, bw, 18.0f);
                    if (sgn) {
                        const float m = bx + bw * 0.5f, w = clampf(v, -1.0f, 1.0f) * bw * 0.5f;
                        if (w >= 0) g.FillRectangle(&fill, m, y + 4.0f, w, 18.0f); else g.FillRectangle(&neg, m + w, y + 4.0f, -w, 18.0f);
                        Pen mid(cDim, 1.0f);
                        g.DrawLine(&mid, m, y + 2.0f, m, y + 24.0f);
                    } else g.FillRectangle(&fill, bx, y + 4.0f, clampf(v, 0.0f, 1.0f) * bw, 18.0f);
                    wchar_t num[48];
                    if (extra) swprintf(num, 48, L"%+.2f %s", v, extra); else swprintf(num, 48, sgn ? L"%+.2f" : L"%.2f", v);
                    text(num, fV, cTxt, bx + 4.0f, y + 3.0f, bw - 8.0f, StringAlignmentFar);
                    y += 34.0f;
                };
                if (!d.on) continue;
                bar(i18n::trW("ov.ffb_bar_centring", L"Centring"), d.spring, false, cBar, nullptr);
                bar(i18n::trW("ov.ffb_bar_damper", L"Damper"), d.damper, false, cBar, nullptr);
                bar(r ? i18n::trW("ov.ffb_bar_push_x", L"Push X") : i18n::trW("ov.ffb_bar_push", L"Push"), d.x, true, cBar, nullptr);
                if (r) bar(i18n::trW("ov.ffb_bar_push_y", L"Push Y"), d.y, true, cBar, nullptr);
                wchar_t hz[16];
                swprintf(hz, 16, L"%.0f Hz", d.hz);
                bar(i18n::trW("ov.ffb_bar_rumble", L"Rumble"), d.rumble, false, cBar, hz);
                bar(i18n::trW("ov.ffb_bar_slope", L"  slope"), d.slope, false, cDim, nullptr);
                bar(i18n::trW("ov.ffb_bar_load", L"  load"), d.load, false, cDim, nullptr);
                bar(i18n::trW("ov.ffb_bar_jolt", L"  jolt"), d.jolt, false, cDim, nullptr);
                if (r) {
                    wchar_t en[24];
                    swprintf(en, 24, L"%.0f ent.", d.entries);
                    bar(i18n::trW("ov.ffb_bar_tool", L"Tool"), d.tool, false, cTool, en);
                    bar(i18n::trW("ov.ffb_bar_grind", L"  grinding"), d.grind, false, cTool, nullptr);
                    bar(i18n::trW("ov.ffb_bar_thud", L"  thud"), d.thud, false, cTool, nullptr);
                    bar(i18n::trW("ov.ffb_bar_empty", L"  emptying"), d.dump, false, cTool, nullptr);
                }
            }
            text(i18n::trWS("ov.ffb_debug_off_hint", L"VR menu > FFB > Debug overlay to switch off"), fS, cDim, 20, (float)PANEL_H - 30.0f, 740, StringAlignmentNear);
        } else {
            SolidBrush sh(Color(90, 0, 0, 0)), paper(cPaper), ink(cInk);
            g.FillRectangle(&sh, 24.0f, 38.0f, 736.0f, 650.0f);
            g.FillRectangle(&paper, 16.0f, 28.0f, 736.0f, 650.0f);
            Pen edge(Color(255, 205, 197, 172), 2.0f);
            g.DrawRectangle(&edge, 16.0f, 28.0f, 736.0f, 650.0f);
            {   // clipboard clip
                GraphicsPath cp;
                rrect(cp, 318, 6, 132, 46, 8);
                SolidBrush metal(Color(255, 150, 152, 148)), slot(Color(255, 96, 98, 96));
                g.FillPath(&metal, &cp);
                g.FillRectangle(&slot, 340.0f, 24.0f, 88.0f, 9.0f);
            }
            Font &fTitle = F(false, 40, true), &fSmall = F(false, 16, true);
            text(flatMenu() ? i18n::trWS("panel.title_flat", L"SIMHUB / FFB") : i18n::trWS("panel.title_vr", L"VR OPTIONS"), fTitle, cInk, 48, 58, 420, StringAlignmentNear);
            text(L"DIRT TOWN", fSmall, cGrey, 500, 84, 232, StringAlignmentFar);
            if (!flatMenu()) text(g_menuDrag ? i18n::trWS("panel.moving", L"MOVING...") : i18n::trWS("panel.drag_hint", L"DRAG TITLE: MOVE   RIGHT CLICK: CENTRE"), F(false, 11, true), g_menuDrag ? cRed : cGrey, 260, 62, 472, StringAlignmentFar);
            g.FillRectangle(&ink, 48.0f, 116.0f, 684.0f, 4.0f);
            g_panelHits.clear();
            auto mcIn = [&](float x0, float y0, float x1, float y1) { return g_mcx >= x0 && g_mcx <= x1 && g_mcy >= y0 && g_mcy <= y1; };
            int nShown = 0;
            for (int t = 0; t < NTAB; t++) nShown += tabShown(t) ? 1 : 0;
            float tabPx = NTAB > 10 ? 11.0f : 12.0f;  // v1.1.6-test3: smaller when the longest name would run into its neighbour
            for (int t = 0; t < NTAB; t++)
                if (tabShown(t)) while (tabPx > 8.0f && textW(i18n::upperW(wide(i18n::tr(TAB_I18N[t], TAB_NAMES[t]))), F(false, tabPx + 0.5f, true)) > 684.0f / (float)nShown + 3.0f) tabPx -= 0.5f;
            Font &fTab = F(false, tabPx, true);
            for (int t = 0, k = 0; t < NTAB; t++) {
                if (!tabShown(t)) continue;
                std::wstring up = wide(i18n::tr(TAB_I18N[t], TAB_NAMES[t]));
                up = i18n::upperW(up);
                const float w = 684.0f / (float)nShown, x0 = 48.0f + (k++) * w;
                g_panelHits.push_back({x0, 134.0f, x0 + w, 182.0f, 0, t});
                if (t == g_panelTab) stamp(x0 + w / 2, 156, w - 4, 40, -2.0f, up, tabPx + 0.5f);
                else text(up, fTab, cGrey, x0, 144, w, StringAlignmentCenter);
            }
            Font &fLab = F(false, 24, false), &fLabSel = F(false, 24, true), &fVal = F(true, 22, true), &fHint = F(true, 14, true);
            const int n = tabCount(g_panelTab);
            if (g_panelSel >= n) g_panelSel = n > 0 ? n - 1 : 0;  // v1.0.30: rows can hide while the panel is open
            // SimHub tab: tighter rows, the info lines below need the room. Other tabs: 46 px, tighter when more than 8 rows (v0.9.89:
            // rows past 8 ran into the footer at y 598). v0.9.98: never below 34 px; a tab with more rows than fit scrolls.
            const float rowH = g_panelTab == 6 ? 34.0f : (g_panelTab == 8 ? 37.0f : ((g_panelTab == 4 || g_panelTab == 5) ? 40.0f : (n > 8 ? std::fmax(386.0f / (float)n, 34.0f) : 46.0f)));
            const int vis = (std::max)(1, (int)(394.0f / rowH));
            int &scr = g_panelScroll[g_panelTab];
            g_panelVis = vis;
            if (g_panelSel != g_panelSelShown || g_panelTab != g_panelTabShown) {  // the selection moved (keys / gamepad / click): keep it in view
                if (g_panelSel < scr) scr = g_panelSel;
                if (g_panelSel >= scr + vis) scr = g_panelSel - vis + 1;
                g_panelSelShown = g_panelSel;
                g_panelTabShown = g_panelTab;
            }
            if (scr > n - vis) scr = n - vis;
            if (scr < 0) scr = 0;
            if (n > vis) {
                const std::wstring sr = (scr > 0 ? std::wstring(L"\x25B2 ") : std::wstring()) +
                    i18n::trFmtW("panel.scroll_rows", L"ROWS {0}-{1} OF {2}", {std::to_wstring(scr + 1), std::to_wstring(scr + vis), std::to_wstring(n)}) +
                    (scr + vis < n ? std::wstring(L" \x25BC") : std::wstring()) + L"  \x00B7  " +
                    i18n::trWS("panel.scroll_wheel", L"MOUSE WHEEL SCROLLS");
                text(sr, fHint, cRed, 48, 184, 684, StringAlignmentFar);
            }
            for (int row = scr; row < n && row < scr + vis; row++) {
                const int id = tabItem(g_panelTab, row);
                char name[96], val[96];
                panelItem(id, name, sizeof name, val, sizeof val);
                char *br = strchr(name, '[');
                if (br) { *br = 0; for (char *q = br - 1; q >= name && *q == ' '; --q) *q = 0; }
                const float y = 204.0f + (row - scr) * rowH;
                g_panelHits.push_back({58.0f, y - 7.0f, 742.0f, y + std::fmin(35.0f, rowH - 8.0f), 1, row});
                const bool sel = row == g_panelSel;
                const std::wstring lab = wide(name);
                const Font &fl = sel ? fLabSel : fLab;
                text(lab, fl, sel ? cInk : Color(255, 72, 66, 58), 72, y, 400, StringAlignmentNear);
                const float labEnd = 72 + textW(lab, fl);
                float valStart = 724;
                const std::string v = val;
                const char *sOn = i18n::tr("val.on", "On"), *sOff = i18n::tr("val.off", "Off");
                const bool isToggle = id != 9 && id != 54 && id != 70 && (v == sOn || v == sOff || v.rfind(std::string(sOff) + " (", 0) == 0);  // "Off", "Off (held)"; not "Non reconnu"
                const bool withBox = gfxSwitch(id) >= 0 && !isToggle;  // switched on, and its number beside the box
                if (isToggle || withBox) {
                    const bool on = withBox || v == sOn;
                    Pen box(cInk, 2.5f);
                    g.DrawRectangle(&box, 702.0f, y + 1.0f, 26.0f, 26.0f);
                    if (on) {
                        Pen x(cRed, 3.6f);
                        x.SetStartCap(LineCapRound);
                        x.SetEndCap(LineCapRound);
                        g.DrawLine(&x, 705.0f, y + 5.0f, 727.0f, y + 25.0f);
                        g.DrawLine(&x, 727.0f, y + 3.0f, 706.0f, y + 26.0f);
                    }
                    g_panelHits.push_back({694.0f, y - 3.0f, 738.0f, y + 31.0f, 5, row});
                    valStart = 694;
                }
                if (isToggle) {
                    if (id == 3 && g_fpOn && g_inVeh) {
                        const std::wstring w = i18n::trWS("panel.paused_in_veh", L"PAUSED IN VEHICLE");
                        text(w, fHint, cRed, 694 - 240, y + 6, 240, StringAlignmentFar);
                        valStart = 694 - textW(w, fHint) - 6;
                    }
                } else if (v.empty()) {  // plain action: a button
                    GraphicsPath bp;
                    rrect(bp, 620, y - 1, 108, 30, 4);
                    SolidBrush dark(cInk);
                    g.FillPath(&dark, &bp);
                    text(i18n::trWS("panel.press_5", L"PRESS 5"), fHint, cPaper, 620, y + 6, 108, StringAlignmentCenter);
                    g_panelHits.push_back({620.0f, y - 1.0f, 728.0f, y + 29.0f, 4, row});
                    valStart = 610;
                } else if (keyRowPtr(id)) {  // key cap
                    const std::wstring kv = wide(val);
                    const float w = textW(kv, fVal) + 26;
                    GraphicsPath bp;
                    rrect(bp, 728 - w, y - 1, w, 30, 4);
                    SolidBrush cap(Color(255, 248, 243, 226));
                    Pen cp(cInk, 2.5f);
                    g.FillPath(&cap, &bp);
                    g.DrawPath(&cp, &bp);
                    text(kv, fVal, cInk, 728 - w, y + 1, w, StringAlignmentCenter);
                    g_panelHits.push_back({728.0f - w, y - 1.0f, 728.0f, y + 29.0f, 4, row});
                    valStart = 728 - w - 8;
                } else {
                    const std::wstring vv = wide(val);
                    const bool adj = rowAdjustable(id);
                    const float rx1 = withBox ? 648.0f : adj ? 690.0f : 728.0f;
                    text(vv, fVal, cInk, rx1 - 300, y + 1, 300, StringAlignmentFar);
                    const float tw = textW(vv, fVal);
                    valStart = rx1 - tw - 4;
                    if (adj) {
                        const float lx = valStart - 30.0f, rx = rx1 + 8.0f;
                        g_panelHits.push_back({lx, y - 3.0f, rx + 30.0f, y + 31.0f, 6, row});  // v0.9.98: the value control (wheel changes it here only)
                        auto arrowBtn = [&](float x0, bool left, int kind) {
                            const bool hot = mcIn(x0, y - 3.0f, x0 + 30.0f, y + 31.0f);
                            SolidBrush ab(hot ? cRed : cInk);
                            PointF tri[3];
                            if (left) { tri[0] = PointF(x0 + 19.0f, y + 3.0f); tri[1] = PointF(x0 + 6.0f, y + 14.0f); tri[2] = PointF(x0 + 19.0f, y + 25.0f); }
                            else { tri[0] = PointF(x0 + 11.0f, y + 3.0f); tri[1] = PointF(x0 + 24.0f, y + 14.0f); tri[2] = PointF(x0 + 11.0f, y + 25.0f); }
                            g.FillPolygon(&ab, tri, 3);
                            g_panelHits.push_back({x0, y - 3.0f, x0 + 30.0f, y + 31.0f, kind, row});
                        };
                        arrowBtn(lx, true, 2);
                        arrowBtn(rx, false, 3);
                        valStart = lx - 4;
                    }
                    if (id == 40 || btnRowBind(id) >= 0 || id == 121 || id == 127 || id == 128 || id == 132 || id == 176 || id == 179) g_panelHits.push_back({id == 40 ? rx1 - tw - 6.0f : 380.0f, y - 3.0f, id == 40 ? rx1 + 2.0f : 736.0f, y + 31.0f, 4, row});
                }
                Pen dots(cDot, 1.6f);
                dots.SetDashStyle(DashStyleDot);
                if (valStart - 10 > labEnd + 12) g.DrawLine(&dots, labEnd + 12, y + 27, valStart - 10, y + 27);
                if (sel) {  // hand-drawn red box around the whole row (padding clear of the text) plus a pencil arrow in the margin
                    const float bx0 = 58.0f, bx1 = 742.0f, by0 = y - 7.0f, by1 = y + 35.0f;
                    auto wob = [&](float seed, float amp) {
                        std::vector<PointF> pts;
                        auto add = [&](float px, float py, int k) {
                            pts.push_back(PointF(px + amp * std::sin(seed + k * 1.7f), py + amp * std::sin(seed * 1.3f + k * 2.3f)));
                        };
                        int k = 0;
                        const float c = 9.0f;
                        add(bx0 + c, by0, k++);
                        for (float px = bx0 + 140.0f; px < bx1 - 140.0f; px += 140.0f) add(px, by0, k++);
                        add(bx1 - c, by0, k++);
                        add(bx1, by0 + c, k++);
                        add(bx1, by1 - c, k++);
                        add(bx1 - c, by1, k++);
                        for (float px = bx1 - 140.0f; px > bx0 + 140.0f; px -= 140.0f) add(px, by1, k++);
                        add(bx0 + c, by1, k++);
                        add(bx0, by1 - c, k++);
                        add(bx0, by0 + c, k++);
                        return pts;
                    };
                    Pen red(cRed, 3.2f);
                    red.SetLineJoin(LineJoinRound);
                    std::vector<PointF> p1 = wob((float)row * 0.9f + 0.3f, 1.6f);
                    g.DrawClosedCurve(&red, p1.data(), (INT)p1.size(), 0.18f);
                    Pen red2(Color(140, 188, 50, 44), 1.7f);
                    std::vector<PointF> p2 = wob((float)row * 0.9f + 2.1f, 2.0f);
                    for (PointF &q : p2) { q.X += 1.0f; q.Y += 1.2f; }
                    g.DrawClosedCurve(&red2, p2.data(), (INT)p2.size(), 0.18f);
                    Pen arrow(cRed, 3.4f);
                    arrow.SetStartCap(LineCapRound);
                    AdjustableArrowCap cap(4.0f, 4.5f, true);
                    arrow.SetCustomEndCap(&cap);
                    g.DrawLine(&arrow, 22.0f, y + 13.0f, 46.0f, y + 14.5f);
                }
            }
            Pen dots(cDot, 1.6f);
            dots.SetDashStyle(DashStyleDot);
            g.DrawLine(&dots, 48.0f, 590.0f, 732.0f, 590.0f);
            if (g_panelTab == 4) {
                text(g_simStatus == 0 ? i18n::trWS("panel.sim_st_disabled", L"STATUS:  DISABLED") : (g_simStatus == 1 ? i18n::trWS("panel.sim_st_idle", L"STATUS:  IDLE, NOT IN A VEHICLE") : i18n::trWS("panel.sim_st_sending", L"STATUS:  SENDING MOTION")), fHint, cInk, 48, 524, 684, StringAlignmentNear);
                text(i18n::trWS("panel.sim_exp_warn", L"EXPERIMENTAL: data may be jumpy. Keep the rig safe to stop."), fHint, cRed, 48, 544, 684, StringAlignmentNear);
                {
                    char lv[160];
                    snprintf(lv, sizeof lv, i18n::trFmt("panel.sim_live_fmt", "LIVE   PITCH %+.1f   ROLL %+.1f   SPEED %.0f KM/H"), g_livePitch, g_liveRoll, g_liveSpeed);
                    text(wide(lv), fHint, cInk, 48, 564, 684, StringAlignmentNear);
                }
            }
            char st[200];
            if (flatMenu()) snprintf(st, sizeof st, i18n::trFmt("panel.fps_flat_fmt", "%.0f GAME FPS"), g_fps);
            else snprintf(st, sizeof st, i18n::trFmt("panel.fps_vr_fmt", "%.0f GAME FPS  |  HEADSET WAIT %.1f MS"), g_fps, g_waitAvg);
            std::wstring wst = wide(st);
            wst = i18n::upperW(wst);
            text(wst, fHint, Color(255, 70, 110, 70), 48, 598, 690, StringAlignmentNear);
            text(i18n::trWS("panel.footer_numpad", L"NUMPAD  7 / 9  TAB   \x00B7   8 / 2  SELECT   \x00B7   4 / 6  CHANGE   \x00B7   5  ACTION"), fHint, cGrey, 48, 626, 690, StringAlignmentNear);
            text(L"DIRT TOWN VR " VR_VERSION_W L"  \x00B7  " + i18n::trWS("panel.mod_by_laffer", L"MOD BY LAFFER"), fHint, cGrey, 48, 598, 684, StringAlignmentFar);
            text(i18n::trWS("panel.footer_close", L"F4  CLOSE + SAVE   \x00B7   MOUSE: CLICK / ARROWS / WHEEL   \x00B7   NUMLOCK ON"), fHint, cGrey, 48, 648, 690, StringAlignmentNear);
            {   // mouse cursor
                PointF cp[7] = {PointF(g_mcx, g_mcy), PointF(g_mcx, g_mcy + 24.0f), PointF(g_mcx + 6.0f, g_mcy + 18.5f), PointF(g_mcx + 11.0f, g_mcy + 29.0f),
                                PointF(g_mcx + 15.0f, g_mcy + 27.0f), PointF(g_mcx + 10.5f, g_mcy + 17.0f), PointF(g_mcx + 18.0f, g_mcy + 17.0f)};
                SolidBrush cf(Color(255, 255, 255, 255));
                Pen co(Color(255, 20, 18, 16), 2.2f);
                co.SetLineJoin(LineJoinRound);
                g.FillPolygon(&cf, cp, 7);
                g.DrawPolygon(&co, cp, 7);
            }
        }
    }
    GdiFlush();
    const unsigned char *src = (const unsigned char *)g_pbits;
    for (size_t i = 0; i < (size_t)PANEL_W * PANEL_H; i++) {
        g_panelPix[4 * i + 0] = src[4 * i + 2];
        g_panelPix[4 * i + 1] = src[4 * i + 1];
        g_panelPix[4 * i + 2] = src[4 * i + 0];
        g_panelPix[4 * i + 3] = 255;
    }
    g_panelDirty = false;
    g_panelVer++;
}

// ---------------------------------------------------------------------------------------------------------------------------
// Performance overlay (v0.9.74): game frame rate against the headset refresh, CPU / GPU load, and a frame time graph
// (green = the frame made the refresh, red = it missed). Its own compositor layer, so it can sit beside the menu / FFB card.
// ---------------------------------------------------------------------------------------------------------------------------
static const int HUD_W = 520, HUD_H = 270, HUD_N = 160;
static float g_hudFt[HUD_N];                 // game frame times in ms (ring)
static unsigned g_hudFtN = 0;
static float g_hudCpuMs = 0.0f, g_hudGpuMs = 0.0f;  // smoothed: game thread time per frame, GPU time per frame (timestamps)
static std::atomic<float> g_loadCpu{-1.0f}, g_loadCore{-1.0f}, g_loadGpu{-1.0f};  // percent, -1 = no reading yet
static std::vector<unsigned char> g_hudPix;
static bool g_hudThread = false;
static std::mutex g_hudMx;                    // v0.9.79: the overlay is drawn on its own thread; the game thread only swaps in the new image
static std::vector<unsigned char> g_hudNext;
static bool g_hudNew = false;
static void drawHud(double P, std::vector<unsigned char> &out);

static float g_hudLastDt = 0.0f;
static void hudFrame(double dtMs) {  // once per game frame
    g_hudFt[g_hudFtN % HUD_N] = (float)dtMs;
    g_hudFtN++;
    g_hudLastDt = (float)dtMs;
    // v0.9.78: a summary of exactly what the overlay graph shows, every 10 s while it is on
    static int n = 0, red = 0, amber = 0, hist[8] = {0};
    static float mx = 0.0f;
    static ULONGLONG t0 = 0;
    if (!g_perfHud) { n = red = amber = 0; mx = 0.0f; memset(hist, 0, sizeof hist); t0 = 0; return; }
    const double P = vrxr::displayPeriodMs();
    if (P <= 1.0) return;
    n++;
    if (dtMs > 1.25 * P) red++; else if (dtMs > 1.1 * P) amber++;
    if (dtMs > mx) mx = (float)dtMs;
    int b = (int)(dtMs / P * 4.0);  // quarter-period buckets: <0.25P .. >=1.75P
    hist[b < 0 ? 0 : (b > 7 ? 7 : b)]++;
    const ULONGLONG now = GetTickCount64();
    if (!t0) t0 = now;
    if (now - t0 >= 10000) {
        logf("perf overlay: last %.0f s %d frames, %d red (over %.1f ms), %d over 1.1x, longest %.1f ms | per quarter period: %d %d %d %d %d %d %d %d | "
             "cpu %.0f%% core %.0f%% gpu %.0f%%, game thread %.1f ms, gpu %.1f ms, menu %s, both eyes %s",
             (now - t0) / 1000.0, n, red, 1.25 * P, amber, mx, hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6], hist[7],
             g_loadCpu.load(), g_loadCore.load(), g_loadGpu.load(), g_hudCpuMs, g_hudGpuMs, g_panelOpen ? "open" : "closed", g_dual ? "yes" : "no");
        n = red = amber = 0; mx = 0.0f; memset(hist, 0, sizeof hist); t0 = now;
    }
}

// CPU (all cores and the busiest core) and GPU 3D engine load from the Windows performance counters, twice a second.
static DWORD WINAPI hudLoadThread(void *) {
    PDH_HQUERY q = nullptr;
    PDH_HCOUNTER cGpu = nullptr, cCpu = nullptr;
    ULONGLONG made = 0;
    std::vector<unsigned char> buf;
    auto arr = [&](PDH_HCOUNTER c, DWORD &count) -> PDH_FMT_COUNTERVALUE_ITEM_W * {
        DWORD size = 0;
        count = 0;
        if (!c) return nullptr;
        PDH_STATUS st = PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count, nullptr);
        if (st != PDH_MORE_DATA || !size) return nullptr;
        buf.resize(size);
        st = PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count, (PDH_FMT_COUNTERVALUE_ITEM_W *)buf.data());
        return st == ERROR_SUCCESS ? (PDH_FMT_COUNTERVALUE_ITEM_W *)buf.data() : nullptr;
    };
    std::vector<unsigned char> img;
    ULONGLONG lastSample = 0;
    for (;;) {
        if (!g_perfHud) {
            if (q) { PdhCloseQuery(q); q = nullptr; }
            Sleep(200);
            continue;
        }
        {   // draw the card (~15 times a second) off the game thread: GDI+ text took ~8 ms and made every 6th frame late
            drawHud(vrxr::displayPeriodMs(), img);
            std::lock_guard<std::mutex> lk(g_hudMx);
            g_hudNext.swap(img);
            g_hudNew = true;
        }
        Sleep(66);
        const ULONGLONG now = GetTickCount64();
        if (now - lastSample < 500) continue;
        lastSample = now;
        if (!q || now - made > 20000) {  // re-made now and then so new GPU engine instances (processes) are picked up
            if (q) PdhCloseQuery(q);
            q = nullptr;
            cGpu = cCpu = nullptr;
            if (PdhOpenQueryW(nullptr, 0, &q) == ERROR_SUCCESS) {
                if (PdhAddEnglishCounterW(q, L"\\GPU Engine(*)\\Utilization Percentage", 0, &cGpu) != ERROR_SUCCESS) cGpu = nullptr;
                if (PdhAddEnglishCounterW(q, L"\\Processor(*)\\% Processor Time", 0, &cCpu) != ERROR_SUCCESS) cCpu = nullptr;
                PdhCollectQueryData(q);
                static bool logged = false;
                if (!logged) { logged = true; logf("perf overlay: load counters gpu=%s cpu=%s", cGpu ? "ok" : "missing", cCpu ? "ok" : "missing"); }
            } else q = nullptr;
            made = now;
            continue;
        }
        if (PdhCollectQueryData(q) == ERROR_SUCCESS) {
            DWORD n = 0;
            if (PDH_FMT_COUNTERVALUE_ITEM_W *it = arr(cCpu, n)) {
                double tot = -1.0, mx = 0.0;
                for (DWORD i = 0; i < n; i++) {
                    if (it[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA && it[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) continue;
                    const double v = it[i].FmtValue.doubleValue;
                    if (wcsstr(it[i].szName, L"_Total")) tot = v;
                    else if (v > mx) mx = v;
                }
                if (tot >= 0.0) g_loadCpu = (float)(std::min)(tot, 100.0);
                g_loadCore = (float)(std::min)(mx, 100.0);
            }
            if (PDH_FMT_COUNTERVALUE_ITEM_W *it = arr(cGpu, n)) {
                // instance names: pid_<p>_luid_<hi>_<lo>_phys_<n>_eng_<e>_engtype_<type>. Sum each engine (adapter + engine) over the
                // processes and show the busiest engine, as Task Manager does (v0.9.79; 3D only read ~1 % here).
                std::vector<std::pair<std::wstring, double>> per;
                for (DWORD i = 0; i < n; i++) {
                    if (it[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA && it[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) continue;
                    const wchar_t *l = wcsstr(it[i].szName, L"luid_"), *e = l ? wcsstr(l, L"_engtype") : nullptr;
                    const std::wstring key = (l && e) ? std::wstring(l, e) : std::wstring(L"?");
                    bool found = false;
                    for (auto &pr : per) if (pr.first == key) { pr.second += it[i].FmtValue.doubleValue; found = true; break; }
                    if (!found) per.push_back({key, it[i].FmtValue.doubleValue});
                }
                double mx = 0.0;
                for (auto &pr : per) mx = (std::max)(mx, pr.second);
                g_loadGpu = (float)(std::min)(mx, 100.0);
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
        FontFamily fh(L"Bahnschrift"), fs(L"Segoe UI"), fmn(L"Consolas");
        FontFamily *ff = fh.IsAvailable() ? &fh : &fs;
        Font fBig(ff, 46.0f, FontStyleBold, UnitPixel), fMid(ff, 20.0f, FontStyleBold, UnitPixel), fSm(ff, 17.0f, FontStyleRegular, UnitPixel),
            fNum(fmn.IsAvailable() ? &fmn : ff, 18.0f, FontStyleBold, UnitPixel);
        const Color cTxt(255, 232, 226, 208), cDim(255, 150, 146, 132), cGood(255, 86, 196, 96), cBad(255, 226, 64, 52), cWarn(255, 230, 176, 60);
        auto text = [&](const std::wstring &t, const Font &f, const Color &c, float x, float y, float w, StringAlignment al) {
            StringFormat sf(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
            sf.SetAlignment(al);
            SolidBrush br(c);
            g.DrawString(t.c_str(), -1, &f, RectF(x, y, w, 60.0f), &sf, &br);
        };
        {   // card
            GraphicsPath gp;
            const float r = 14.0f, w = (float)HUD_W - 2, h = (float)HUD_H - 2;
            gp.AddArc(1.0f, 1.0f, 2 * r, 2 * r, 180, 90);
            gp.AddArc(1.0f + w - 2 * r, 1.0f, 2 * r, 2 * r, 270, 90);
            gp.AddArc(1.0f + w - 2 * r, 1.0f + h - 2 * r, 2 * r, 2 * r, 0, 90);
            gp.AddArc(1.0f, 1.0f + h - 2 * r, 2 * r, 2 * r, 90, 90);
            gp.CloseFigure();
            SolidBrush bg(Color(200, 14, 16, 14));
            g.FillPath(&bg, &gp);
        }
        const bool haveP = P > 1.0;
        const double hz = haveP ? 1000.0 / P : 0.0, limit = P * 1.25;  // a frame longer than 1.25 refresh periods missed the refresh
        const unsigned have = g_hudFtN < (unsigned)HUD_N ? g_hudFtN : (unsigned)HUD_N;
        // frame rate over the last ~half second of frames, misses over the whole graph
        double sum = 0.0;
        int k = 0, miss = 0;
        for (unsigned i = 0; i < have; i++) {
            const float ft = g_hudFt[(g_hudFtN - 1 - i) % HUD_N];
            if (i < 45) { sum += ft; k++; }
            if (haveP && ft > limit) miss++;
        }
        const double fps = (k && sum > 0.0) ? 1000.0 * k / sum : 0.0;
        const Color cFps = !haveP ? cTxt : (fps >= 0.95 * hz ? cGood : (fps >= 0.8 * hz ? cWarn : cBad));
        wchar_t s[96];
        swprintf(s, 96, L"%.0f", fps);
        text(s, fBig, cFps, 14, 4, 120, StringAlignmentFar);
        if (haveP) swprintf(s, 96, L"FPS  /  %.0f Hz", hz); else swprintf(s, 96, L"FPS");
        text(s, fMid, cTxt, 140, 14, 220, StringAlignmentNear);
        swprintf(s, 96, L"%.1f ms", k ? sum / k : 0.0);
        text(s, fSm, cDim, 140, 38, 220, StringAlignmentNear);
        const std::wstring ms = i18n::trFmtW("hud.missed_fmt", L"missed {0} / {1}", {std::to_wstring(miss), std::to_wstring(have)});
        text(ms, fMid, miss ? cBad : cGood, 300, 14, 206, StringAlignmentFar);
        text(g_dual ? i18n::trWS("hud.both_eyes", L"both eyes each frame") : i18n::trWS("hud.alt_eyes", L"eyes alternate"), fSm, cDim, 300, 38, 206, StringAlignmentFar);
        // load bars
        auto bar = [&](float y, const wchar_t *lab, float pct, const wchar_t *val) {
            text(lab, fMid, cTxt, 16, y - 2, 60, StringAlignmentNear);
            const float bx = 72.0f, bw = 170.0f;
            SolidBrush back(Color(255, 52, 54, 48));
            g.FillRectangle(&back, bx, y + 3.0f, bw, 16.0f);
            if (pct >= 0.0f) {
                SolidBrush fill(pct < 75.0f ? cGood : (pct < 92.0f ? cWarn : cBad));
                g.FillRectangle(&fill, bx, y + 3.0f, bw * clampf(pct, 0.0f, 100.0f) / 100.0f, 16.0f);
            }
            text(val, fNum, cTxt, 252, y, 254, StringAlignmentNear);
        };
        const float lc = g_loadCpu.load(), lk = g_loadCore.load(), lg = g_loadGpu.load();
        if (lc >= 0.0f) swprintf(s, 96, L"%3.0f%%  %ls %3.0f%%  %4.1f ms", lc, i18n::trW("hud.core", L"core"), lk, g_hudCpuMs); else swprintf(s, 96, L" --   %4.1f ms", g_hudCpuMs);
        bar(70, L"CPU", lc, s);
        if (lg >= 0.0f) swprintf(s, 96, L"%3.0f%%  %4.1f ms", lg, g_hudGpuMs); else swprintf(s, 96, L" --   %4.1f ms", g_hudGpuMs);
        bar(98, L"GPU", lg, s);
        // frame time graph: 0 .. 2 refresh periods, newest at the right
        const float gx = 16.0f, gy = 132.0f, gw = (float)HUD_W - 32.0f, gh = (float)HUD_H - gy - 14.0f;
        SolidBrush gbg(Color(255, 30, 32, 28));
        g.FillRectangle(&gbg, gx, gy, gw, gh);
        const double top = haveP ? 2.0 * P : 50.0;
        g.SetSmoothingMode(SmoothingModeNone);
        SolidBrush bGood(cGood), bBad(cBad);
        const float bw = gw / (float)HUD_N;
        for (unsigned i = 0; i < have; i++) {
            const float ft = g_hudFt[(g_hudFtN - 1 - i) % HUD_N];
            const float h = gh * (float)(std::min)((double)ft / top, 1.0);
            const float x = gx + gw - (i + 1) * bw;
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
    out.resize((size_t)HUD_W * HUD_H * 4);
    BitmapData bd;
    Rect rc(0, 0, HUD_W, HUD_H);
    if (bmp.LockBits(&rc, ImageLockModeRead, PixelFormat32bppARGB, &bd) == Ok) {
        for (int y = 0; y < HUD_H; y++) {
            const unsigned char *src = (const unsigned char *)bd.Scan0 + (size_t)y * bd.Stride;
            unsigned char *dst = out.data() + (size_t)y * HUD_W * 4;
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

// ---------------------------------------------------------------------------------------------------------------------------
// Music player popup (v0.9.99): a card under the view with the track / station, progress and volume. Drawn on its own thread
// like the performance overlay; shown for a few seconds when something changes, or until hidden with the show-player key.
// ---------------------------------------------------------------------------------------------------------------------------
static const int MUS_W = 640, MUS_H = 196;  // the card's base layout; v1.0.6: it grows wider or taller with the shape chosen
static std::atomic<bool> g_musVisible{false};
static std::atomic<int> g_musShape{306};       // height / width x 1000 wanted by the game thread
static int g_musPixW = MUS_W, g_musPixH = MUS_H, g_musNextW = MUS_W, g_musNextH = MUS_H;
static bool g_musThreadOn = false;
static std::mutex g_musMx;
static std::vector<unsigned char> g_musPix, g_musNext;
static bool g_musNew = false;
static std::wstring musTime(double s) {
    wchar_t b[32];
    const long t = (long)(s < 0 ? 0 : s);
    if (t >= 3600) swprintf(b, 32, L"%ld:%02ld:%02ld", t / 3600, (t / 60) % 60, t % 60);
    else swprintf(b, 32, L"%ld:%02ld", t / 60, t % 60);
    return b;
}
static void drawMusic(const music::Info &mi, std::vector<unsigned char> &out, int &outW, int &outH) {
    using namespace Gdiplus;
    // v1.0.6: lay the card out for the shape wanted. Wider than the base: the text lines get longer. Taller: the room below the
    // base layout shows a large clock. Text is never stretched.
    const double asp = g_musShape.load() / 1000.0;
    int MUS_W = 640, MUS_H = 196;
    if (asp >= 196.0 / 640.0) MUS_H = (int)std::lround(640.0 * asp);
    else MUS_W = (int)std::lround(196.0 / asp);
    if (MUS_W > 2048) MUS_W = 2048;
    if (MUS_H > 1024) MUS_H = 1024;
    outW = MUS_W;
    outH = MUS_H;
    Bitmap bmp(MUS_W, MUS_H, PixelFormat32bppARGB);
    {
        Graphics g(&bmp);
        g.Clear(Color(0, 0, 0, 0));
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        FontFamily fh(L"Bahnschrift"), fs(L"Segoe UI");
        FontFamily *ff = fh.IsAvailable() ? &fh : &fs;
        Font fTitle(ff, 34.0f, FontStyleBold, UnitPixel), fSub(ff, 22.0f, FontStyleRegular, UnitPixel), fSm(ff, 16.0f, FontStyleBold, UnitPixel);
        const Color cTxt(255, 240, 234, 216), cDim(255, 160, 154, 138), cGood(255, 96, 200, 104), cBad(255, 232, 76, 60), cWarn(255, 232, 180, 64),
            cAcc(255, 214, 64, 46);
        auto text = [&](const std::wstring &t, const Font &f, const Color &c, float x, float y, float w, StringAlignment al) {
            StringFormat sf(StringFormatFlagsNoWrap);
            sf.SetAlignment(al);
            sf.SetTrimming(StringTrimmingEllipsisCharacter);
            SolidBrush br(c);
            g.DrawString(t.c_str(), -1, &f, RectF(x, y, w, f.GetHeight(&g) + 6.0f), &sf, &br);
        };
        {   // card with a red edge on the left
            GraphicsPath gp;
            const float r = 16.0f, w = (float)MUS_W - 2, h = (float)MUS_H - 2;
            gp.AddArc(1.0f, 1.0f, 2 * r, 2 * r, 180, 90);
            gp.AddArc(1.0f + w - 2 * r, 1.0f, 2 * r, 2 * r, 270, 90);
            gp.AddArc(1.0f + w - 2 * r, 1.0f + h - 2 * r, 2 * r, 2 * r, 0, 90);
            gp.AddArc(1.0f, 1.0f + h - 2 * r, 2 * r, 2 * r, 90, 90);
            gp.CloseFigure();
            SolidBrush bg(Color(255, 14, 16, 14));  // v0.10.6: solid; "Player opacity" makes it see-through
            g.FillPath(&bg, &gp);
            g.SetClip(&gp);
            SolidBrush edge(cAcc);
            g.FillRectangle(&edge, 0.0f, 0.0f, 8.0f, (float)MUS_H);
            g.ResetClip();
        }
        const bool radio = mi.source == music::SRC_RADIO;
        wchar_t s[160];
        // line 1: source, position in the list / station, state
        if (radio) swprintf(s, 160, L"%ls  \x00B7  %d / %d", i18n::trW("mus.card_radio", L"INTERNET RADIO"), mi.index + 1, mi.count);
        else if (mi.count > 0) swprintf(s, 160, L"%ls  \x00B7  %d / %d%ls%ls", i18n::trW("mus.card_local", L"LOCAL MUSIC"), mi.index + 1, mi.count, mi.shuffle ? L"  \x00B7  " : L"", mi.shuffle ? i18n::trW("mus.card_shuffle", L"SHUFFLE") : L"");
        else swprintf(s, 160, L"%ls", i18n::trW("mus.card_local", L"LOCAL MUSIC"));
        text(s, fSm, cDim, 26, 14, 420, StringAlignmentNear);
        const wchar_t *stName[] = {i18n::trW("mus.card_stopped", L"STOPPED"), i18n::trW("mus.card_playing", L"\x25B6  PLAYING"), i18n::trW("mus.card_paused", L"\x275A\x275A  PAUSED"), i18n::trW("mus.card_connecting", L"CONNECTING..."), i18n::trW("mus.card_error", L"ERROR")};
        const int st = mi.state < 0 || mi.state > 4 ? 0 : mi.state;
        const Color stCol[] = {cDim, cGood, cWarn, cWarn, cBad};
        if (const int ps = g_musPlaceSec.load()) {  // v0.10.0: placing in the cab
            const std::wstring pl = i18n::trFmtW("mus.card_placing_fmt", L"PLACING IN THE CAB  {0}", {std::to_wstring(ps)});
            text(pl, fSm, cWarn, MUS_W - 330.0f, 14, 306, StringAlignmentFar);
        } else text(stName[st], fSm, stCol[st], MUS_W - 230.0f, 14, 206, StringAlignmentFar);
        // lines 2-3: title and artist / album, or for radio the song ("Artist - Title" in the stream) and the station
        std::wstring title = mi.title, sub;
        if (radio) {
            const size_t dash = title.find(L" - ");
            std::wstring artist;
            if (dash != std::wstring::npos) { artist = title.substr(0, dash); title = title.substr(dash + 3); }
            if (title.empty()) title = mi.station;
            sub = artist.empty() ? mi.station : artist + L"  \x00B7  " + mi.station;
            if (title == mi.station && artist.empty()) sub.clear();
        } else {
            sub = mi.artist;
            if (!mi.album.empty()) sub += (sub.empty() ? L"" : L"  \x00B7  ") + mi.album;
        }
        if (title.empty()) title = radio ? i18n::trWS("mus.card_no_station", L"No station") : i18n::trWS("mus.card_no_track", L"No track");
        text(title, fTitle, cTxt, 24, 38, MUS_W - 48.0f, StringAlignmentNear);
        if (st == music::ST_ERROR && !mi.error.empty()) text(mi.error, fSub, cBad, 26, 86, MUS_W - 52.0f, StringAlignmentNear);
        else text(sub, fSub, cDim, 26, 86, MUS_W - 52.0f, StringAlignmentNear);
        // line 4: progress (local) or LIVE and the listening time (radio)
        const float bx = 26.0f, by = 134.0f, bw = 440.0f + (float)(MUS_W - 640);
        SolidBrush back(Color(255, 58, 58, 52)), fill(cAcc);
        if (radio && st != music::ST_ERROR) {
            const std::wstring lvTxt = i18n::trWS("mus.card_live", L"LIVE");
            GraphicsPath lp;
            const float lx = bx, lw = lvTxt.size() > 4 ? 72.0f : 58.0f;
            lp.AddRectangle(RectF(lx, by - 9.0f, lw, 24.0f));
            SolidBrush live(st == music::ST_PLAYING ? cAcc : Color(255, 90, 88, 80));
            g.FillPath(&live, &lp);
            text(lvTxt, fSm, cTxt, lx, by - 7.0f, lw, StringAlignmentCenter);
            if (st == music::ST_PLAYING) text(musTime(mi.pos), fSm, cDim, lx + lw + 12.0f, by - 7.0f, 200, StringAlignmentNear);
        } else if (!radio) {
            g.FillRectangle(&back, bx, by, bw, 8.0f);
            const float f = mi.dur > 0.0 ? (float)std::fmin(1.0, mi.pos / mi.dur) : 0.0f;
            g.FillRectangle(&fill, bx, by, bw * f, 8.0f);
            const std::wstring tt = musTime(mi.pos) + (mi.dur > 0.0 ? L" / " + musTime(mi.dur) : L"");
            text(tt, fSm, cDim, bx + bw + 8.0f, by - 7.0f, MUS_W - (bx + bw + 8.0f) - 24.0f, StringAlignmentFar);
        }
        // line 5: volume
        text(i18n::trWS("mus.card_volume", L"VOLUME"), fSm, cDim, 26, 160, 90, StringAlignmentNear);
        g.FillRectangle(&back, 108.0f, 167.0f, 180.0f, 6.0f);
        SolidBrush vf(cTxt);
        g.FillRectangle(&vf, 108.0f, 167.0f, 1.8f * (float)mi.volume, 6.0f);
        swprintf(s, 160, L"%d %%", mi.volume);
        text(s, fSm, cDim, 296, 160, 80, StringAlignmentNear);
        {   // v1.0.6: clock (24 h, the PC's local time). Bottom right of the card, or large in the room below on a tall card
            SYSTEMTIME lt;
            GetLocalTime(&lt);
            swprintf(s, 160, L"%02d:%02d", lt.wHour, lt.wMinute);
            const float room = (float)MUS_H - 196.0f;
            if (room >= 48.0f) {
                const float px = std::fmin(room * 0.72f, (float)MUS_W * 0.30f);
                Font fClk(ff, px, FontStyleBold, UnitPixel);
                const float fh = fClk.GetHeight(&g);
                text(s, fClk, cTxt, 24.0f, 190.0f + (room - fh) * 0.5f, (float)MUS_W - 48.0f, StringAlignmentCenter);
            } else {
                Font fClk(ff, 26.0f, FontStyleBold, UnitPixel);
                text(s, fClk, cTxt, (float)MUS_W - 200.0f, 154.0f, 176.0f, StringAlignmentFar);
            }
        }
    }
    out.resize((size_t)MUS_W * MUS_H * 4);
    BitmapData bd;
    Rect rc(0, 0, MUS_W, MUS_H);
    if (bmp.LockBits(&rc, ImageLockModeRead, PixelFormat32bppARGB, &bd) == Ok) {
        for (int y = 0; y < MUS_H; y++) {
            const unsigned char *src = (const unsigned char *)bd.Scan0 + (size_t)y * bd.Stride;
            unsigned char *dst = out.data() + (size_t)y * MUS_W * 4;
            for (int x = 0; x < MUS_W; x++) {
                dst[4 * x + 0] = src[4 * x + 2];
                dst[4 * x + 1] = src[4 * x + 1];
                dst[4 * x + 2] = src[4 * x + 0];
                dst[4 * x + 3] = src[4 * x + 3];
            }
        }
        bmp.UnlockBits(&bd);
    }
}
static DWORD WINAPI musThread(void *) {
    std::vector<unsigned char> img;
    for (;;) {
        if (!g_musVisible) { Sleep(50); continue; }
        int iw = MUS_W, ih = MUS_H;
        drawMusic(music::info(), img, iw, ih);
        if (g_musAlpha < 100) {  // straight (unpremultiplied) alpha: scale the alpha byte only
            const unsigned a = (unsigned)(g_musAlpha * 256 / 100);
            for (size_t i = 3; i < img.size(); i += 4) img[i] = (unsigned char)((img[i] * a) >> 8);
        }
        {
            std::lock_guard<std::mutex> lk(g_musMx);
            g_musNext.swap(img);
            g_musNextW = iw;
            g_musNextH = ih;
            g_musNew = true;
        }
        Sleep(150);
    }
}
// Game thread, once per headset frame: whether the popup shows (a change in the player shows it for the popup time).
static bool musicPopupWanted() {
    if (!g_musStarted) return false;
    const music::Info mi = music::info();
    if (mi.source == music::SRC_RADIO && mi.index >= 0) g_musLastStation = mi.index;
    if (mi.change != g_musSeen) { g_musSeen = mi.change; musicShow(); }
    return !g_panelOpen && (g_musPinned || GetTickCount64() < g_musShowUntil);
}

static void fpToggle(const char *by) {  // on the bike the key and the button switch the bike's first person
    bool &on = g_riding ? g_rideOn : g_fpOn;
    on = !on;
    g_panelDirty = true;
    logf("first person %s: %s (%s)", g_riding ? "on the bike" : "on foot", on ? "ON" : "OFF", by);
}
static void panelKeys() {
    if (!g_flatOnly) {  // not in the flat edition: these keys belong to VR (and the music player)
    {   // Shift + the physical key left of "1" (tilde on US layouts, section sign on Finnish): dump the eye images for the log
        const int vk = (int)MapVirtualKeyW(0x29, MAPVK_VSC_TO_VK_EX);
        const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        if (vk && keyEdge(vk, g_dumpKeyState) && shift) g_dumpReq = true;
        if (vk && shift && vk == g_keyFp) g_keyFpState = true;  // the same key is the default first-person key: do not toggle it with Shift held
    }
    if (g_keyFp && !g_rebind && keyEdge(g_keyFp, g_keyFpState)) {
        fpToggle("key");
    }
    if (g_keyMouseBlk && !g_rebind && keyEdge(g_keyMouseBlk, g_keyMouseBlkState)) {
        g_mouseBlock = !g_mouseBlock;
        logf("mouse motion block: %s (key)", g_mouseBlock ? "ON" : "OFF");
    }
    {   // v0.9.99: music player keys (work in VR and flat); autoplay starts the player with the first frame
        static bool once = false;
        if (!once) { once = true; if (g_musAutoplay) musicEnsure(); }
        for (int m = 0; m < 5; m++)
            if (g_keyMus[m] && !g_rebind && keyEdge(g_keyMus[m], g_keyMusState[m])) { logf("music: key %s", kMusKeyName[m]); musicCmd(m); g_panelDirty = true; }
    }
    }
    const bool panelEdge = g_keyPanel && keyEdge(g_keyPanel, g_keyPanelState) && !g_rebind;
    if (panelEdge) {  // v1.0.24: in flat mode too (the menu is drawn on the monitor); the VR / flat key returns to VR
        g_panelOpen = !g_panelOpen;
        g_panelDirty = true;
        if (!g_panelOpen) { saveSettings(); logf("settings saved"); }
    }
    if (g_rebind) {
        for (int k = 8; k < 255; k++) {
            if (k == VK_LBUTTON || k == VK_RBUTTON || k == VK_MBUTTON || k == VK_XBUTTON1 || k == VK_XBUTTON2) continue;
            const bool d = (GetAsyncKeyState(k) & 0x8000) != 0;
            if (d && !g_rbHeld[k]) {
                const bool musKey = g_rebindPtr >= g_keyMus && g_rebindPtr < g_keyMus + 5;
                if (k == VK_BACK && musKey) { *g_rebindPtr = 0; logf("key %s cleared", keyName(g_rebindPtr)); }  // music keys may be left unbound
                else if (k != VK_ESCAPE && g_rebindPtr) { *g_rebindPtr = k; logf("key %s -> %s", keyName(g_rebindPtr), vkToText(k).c_str()); }
                g_rebind = false;
                g_panelDirty = true;
                break;
            }
            g_rbHeld[k] = d;
        }
        return;
    }
    if (!g_panelOpen) { g_mcClick = 0; g_mcWheel = 0; }
    if (g_panelOpen && (g_mcClick || g_mcWheel)) {
        const int click = g_mcClick, wheel = g_mcWheel;
        bool wheelUsed = false;
        g_mcClick = 0;
        g_mcWheel = 0;
        const PanelHit *h = nullptr;
        for (size_t i = g_panelHits.size(); i-- > 0;) {
            const PanelHit &c = g_panelHits[i];
            if (g_mcx >= c.x0 && g_mcx <= c.x1 && g_mcy >= c.y0 && g_mcy <= c.y1) { h = &c; break; }
        }
        if (h) {
            const int hk = h->kind, ha = h->a;
            if (click) {
                if (hk == 0) selectTab(ha);
                else if (ha >= 0 && ha < tabCount(g_panelTab)) {
                    g_panelSel = ha;
                    const int id = tabItem(g_panelTab, ha);
                    if (hk == 2) panelAdjust(id, -1);
                    else if (hk == 3) panelAdjust(id, +1);
                    else if (hk == 4) panelAction(id);
                    else if (hk == 5) {
                        char n1[96], v1[96], n2[96], v2[96];
                        panelItem(id, n1, sizeof n1, v1, sizeof v1);
                        panelAction(id);
                        panelItem(id, n2, sizeof n2, v2, sizeof v2);
                        if (!strcmp(v1, v2)) panelAdjust(id, +1);
                    }
                }
                g_panelDirty = true;
            } else if (wheel && (h->kind == 2 || h->kind == 3 || h->kind == 5 || h->kind == 6)) {  // wheel over a value control: change it
                const int row = h->a;
                if (row >= 0 && row < tabCount(g_panelTab)) {
                    const int id = tabItem(g_panelTab, row);
                    if (rowAdjustable(id)) { g_panelSel = row; panelAdjust(id, wheel > 0 ? 1 : -1); g_panelDirty = true; wheelUsed = true; }
                }
            }
        }
        if (wheel && !wheelUsed) {  // v0.9.98: elsewhere the wheel scrolls the list, if it does not fit on one page
            const int n = tabCount(g_panelTab), maxScr = n - g_panelVis;
            if (maxScr > 0) {
                int &scr = g_panelScroll[g_panelTab];
                scr = (std::min)((std::max)(scr - wheel, 0), maxScr);
                g_panelDirty = true;
            }
        }
    }
    if (!g_panelOpen) return;
    const bool k1 = keyRep(VK_NUMPAD7), k3 = keyRep(VK_NUMPAD9);
    if (k1 || k3) stepTab(k3 ? 1 : -1);
    { const int n = tabCount(g_panelTab);
      if (keyRep(VK_NUMPAD8)) { g_panelSel = (g_panelSel + n - 1) % n; g_panelDirty = true; }
      if (keyRep(VK_NUMPAD2)) { g_panelSel = (g_panelSel + 1) % n; g_panelDirty = true; } }
    if (keyRep(VK_NUMPAD4)) panelAdjust(panelCurItem(), -1);
    if (keyRep(VK_NUMPAD6)) panelAdjust(panelCurItem(), +1);
    g_adjFine = true;  // Shift + numpad 4 / 6 arrive as the arrow keys while NumLock is on
    if (keyRep(VK_LEFT)) panelAdjust(panelCurItem(), -1);
    if (keyRep(VK_RIGHT)) panelAdjust(panelCurItem(), +1);
    g_adjFine = false;
    { static bool k5 = false; if (keyEdge(VK_NUMPAD5, k5)) panelAction(panelCurItem()); }
    if (g_frame % 45 == 0 || (g_panelOpen && (g_panelTab == 4 || g_panelTab == 5 || g_panelTab == 6 || g_panelTab == 10 || g_panelTab == 11) && g_frame % 6 == 0)) g_panelDirty = true;  // live stats
}

// ---------------------------------------------------------------------------
// Gamepad: hold gestures (LB + RB = VR menu, LB = recenter) and VR menu navigation.
// While the menu is open the game gets no gamepad input (reads return 0, axis events are zeroed, presses are dropped).
// ---------------------------------------------------------------------------
static SDL_Gamepad *g_physPad[4] = {nullptr, nullptr, nullptr, nullptr};
static int g_nPhys = 0;
static ULONGLONG g_physNext = 0;
static ULONGLONG g_gestT0[2] = {0, 0};
static bool g_gestFired[2] = {false, false};
static ULONGLONG g_navNext = 0;
static bool g_navPrev[4] = {false, false, false, false};  // A, B, LB, RB

static void applyRenderScale() {
    if (!sizePending()) return;
    g_scaleApplied = effScale();
    wantFix(g_fixW, g_fixH);
    g_scaleMiss = 0;
    if (!g_window || !g_realSwapW || !g_realSwapH || !g_real.SDL_PushEvent) {
        logf("render scale: %d %% will apply on the next start", effScale());
        return;
    }
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
    ev.window.windowID = g_real.SDL_GetWindowID(g_window);
    Uint32 rw = g_realSwapW, rh = g_realSwapH;
    reportSize(&rw, &rh);
    ev.window.data1 = (Sint32)rw;
    ev.window.data2 = (Sint32)rh;
    g_real.SDL_PushEvent(&ev);
    logf("render scale: %d %% of the %s -> %d x %d (window %u x %u; resize event sent; if the game does not react the scale is dropped)", effScale(),
         g_fixW ? "headset's size" : "monitor's size", ev.window.data1, ev.window.data2, (unsigned)g_realSwapW, (unsigned)g_realSwapH);
}

static void togglePanelFromPad() {
    g_panelOpen = !g_panelOpen;
    g_panelDirty = true;
    if (!g_panelOpen) { saveSettings(); logf("settings saved"); }
    logf("vr menu %s (gamepad)", g_panelOpen ? "opened" : "closed");
}

struct JoyDev { SDL_Joystick *j; char name[64]; };
static JoyDev g_joy[8];
static int g_nJoy = 0;
struct BMask {  // up to 128 buttons
    ULONGLONG w[2];
    BMask() { w[0] = w[1] = 0; }
    void set(int b) { w[b >> 6] |= 1ULL << (b & 63); }
    bool get(int b) const { return (w[b >> 6] >> (b & 63)) & 1ULL; }
    bool any() const { return w[0] || w[1]; }
    BMask operator&(const BMask &o) const { BMask r; r.w[0] = w[0] & o.w[0]; r.w[1] = w[1] & o.w[1]; return r; }
    BMask operator|(const BMask &o) const { BMask r; r.w[0] = w[0] | o.w[0]; r.w[1] = w[1] | o.w[1]; return r; }
    BMask minus(const BMask &o) const { BMask r; r.w[0] = w[0] & ~o.w[0]; r.w[1] = w[1] & ~o.w[1]; return r; }
};
static ULONGLONG g_joyNext = 0;
static BMask g_joyMask[8];
static ULONGLONG g_bT0[kBindN];
static bool g_bFired[kBindN];
static char g_capName[64];
static BMask g_capMask;
static void fireBind(int a) {
    switch (a) {
        case 0: togglePanelFromPad(); break;
        case 1: g_recenter = true; g_arDone = true; g_panelDirty = true; logf("recenter (button binding)"); break;
        case 2: fpToggle("button binding"); break;
        case 3: g_mouseBlock = !g_mouseBlock; g_panelDirty = true; logf("mouse motion block: %s (button binding)", g_mouseBlock ? "ON" : "OFF"); break;
        case 7: case 8: case 9: case 10: case 11: logf("music: %s (button binding)", kBindName[a]); musicCmd(a - 7); g_panelDirty = true; break;
        case 6: if (g_xrOk) { g_flatReq = !g_flat; logf("flat mode: %s requested (button binding)", g_flatReq ? "on" : "off"); } break;
        default: g_simOn = !g_simOn; g_panelDirty = true; saveSettings(); logf("SimHub motion output: %s (button binding)", g_simOn ? "ON" : "OFF"); break;
    }
}
// Raw buttons of every joystick (gamepads, wheels, button boxes): user bindings and the capture for the Buttons tab.
static void joysticksStep(ULONGLONG now) {
    if (!(g_real.SDL_WasInit && g_real.SDL_GetJoysticks && g_real.SDL_OpenJoystick && g_real.SDL_GetJoystickButton && g_real.SDL_GetNumJoystickButtons)) return;
    static bool inited = false;
    if (!inited) {  // the game may not use joysticks at all: start the subsystem ourselves, and keep reading while the VR window is not focused
        inited = true;
        if (g_real.SDL_SetHint) g_real.SDL_SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
        if (!(g_real.SDL_WasInit(SDL_INIT_JOYSTICK) & SDL_INIT_JOYSTICK) && g_real.SDL_InitSubSystem) {
            const bool ok = g_real.SDL_InitSubSystem(SDL_INIT_JOYSTICK);
            logf("joystick subsystem started by the mod: %s", ok ? "ok" : "failed");
        }
    }
    if (!(g_real.SDL_WasInit(SDL_INIT_JOYSTICK) & SDL_INIT_JOYSTICK)) return;
    if (g_ffbOn && !g_ffbHapReady) {  // force feedback: start SDL's haptic subsystem here (game thread); the FFB thread does the rest
        static bool tried = false;
        if (!tried) {
            tried = true;
            if (!(g_real.SDL_WasInit(SDL_INIT_HAPTIC) & SDL_INIT_HAPTIC)) {
                const bool ok = g_real.SDL_InitSubSystem(SDL_INIT_HAPTIC);
                logf("ffb: haptic subsystem started by the mod: %s%s", ok ? "ok" : "failed: ", ok ? "" : g_real.SDL_GetError());
            }
            g_ffbHapReady = (g_real.SDL_WasInit(SDL_INIT_HAPTIC) & SDL_INIT_HAPTIC) != 0;
        }
    }
    if (g_real.SDL_UpdateJoysticks) g_real.SDL_UpdateJoysticks();
    if (now >= g_joyNext) {
        g_joyNext = now + 1500;
        for (int i = 0; i < g_nJoy; i++) if (g_joy[i].j && g_real.SDL_CloseJoystick) g_real.SDL_CloseJoystick(g_joy[i].j);
        g_nJoy = 0;
        int n = 0;
        SDL_JoystickID *ids = g_real.SDL_GetJoysticks(&n);
        if (ids) {
            for (int i = 0; i < n && g_nJoy < 8; i++) {
                SDL_Joystick *j = g_real.SDL_OpenJoystick(ids[i]);
                if (!j) continue;
                JoyDev &d = g_joy[g_nJoy++];
                d.j = j;
                const char *nm = g_real.SDL_GetJoystickName ? g_real.SDL_GetJoystickName(j) : nullptr;
                snprintf(d.name, sizeof d.name, "%s", nm ? nm : "Joystick");
            }
            if (g_real.SDL_free) g_real.SDL_free(ids);
        }
        static int lastN = -1;
        if (g_nJoy != lastN) {
            lastN = g_nJoy;
            logf("joysticks found: %d", g_nJoy);
            for (int i = 0; i < g_nJoy; i++) {
                logf("  joystick %d: %s, %d buttons", i, g_joy[i].name, g_real.SDL_GetNumJoystickButtons(g_joy[i].j));
                if (g_real.SDL_GetNumJoystickAxes && g_real.SDL_GetNumJoystickHats && g_real.SDL_GetJoystickVendor && g_real.SDL_GetJoystickProduct && g_real.SDL_IsJoystickHaptic)
                    logf("    usb %04x:%04x, %d axes, %d hats, force feedback (haptic) %s", (unsigned)g_real.SDL_GetJoystickVendor(g_joy[i].j), (unsigned)g_real.SDL_GetJoystickProduct(g_joy[i].j),
                         g_real.SDL_GetNumJoystickAxes(g_joy[i].j), g_real.SDL_GetNumJoystickHats(g_joy[i].j), g_real.SDL_IsJoystickHaptic(g_joy[i].j) ? "YES" : "no");
            }
        }
    }
    for (int i = 0; i < g_nJoy; i++) {
        BMask m;
        int nb = g_real.SDL_GetNumJoystickButtons(g_joy[i].j);
        if (nb > 128) nb = 128;
        for (int b = 0; b < nb; b++) if (g_real.SDL_GetJoystickButton(g_joy[i].j, b)) m.set(b);
        g_joyMask[i] = m;
    }
    if (g_diagJoy && g_diag && g_real.SDL_GetNumJoystickAxes && g_real.SDL_GetJoystickAxis) {  // v1.0.32: only with diagnostics on
        // Axis log for working out how stick input relates to digging: a line whenever an axis moved by more than 1500 (of 32767),
        // at most 4 per second per stick and 3000 lines per session. t = seconds, v = speed in the cab (km/h), veh = in a vehicle.
        static Sint16 last[8][16];
        static ULONGLONG lastT[8];
        static unsigned lines = 0;
        for (int i = 0; i < g_nJoy && i < 8; i++) {
            int na = g_real.SDL_GetNumJoystickAxes(g_joy[i].j);
            if (na > 16) na = 16;
            bool moved = false;
            Sint16 cur[16];
            for (int a = 0; a < na; a++) {
                cur[a] = g_real.SDL_GetJoystickAxis(g_joy[i].j, a);
                if (std::abs((int)cur[a] - (int)last[i][a]) > 1500) moved = true;
            }
            if (moved && now - lastT[i] >= 250 && lines < 3000) {
                lastT[i] = now;
                lines++;
                char b[320];
                int n = snprintf(b, sizeof b, "joyaxis t=%.2f j%d:", (double)now / 1000.0, i);
                for (int a = 0; a < na && n < (int)sizeof b - 12; a++) n += snprintf(b + n, sizeof b - n, " %d", (int)cur[a]);
                logf("%s | veh=%d v=%.1f game_axis_calls=%u", b, g_inVeh ? 1 : 0, g_liveSpeed, g_diagGameAxisCalls);
                for (int a = 0; a < na; a++) last[i][a] = cur[a];
            }
        }
    }
    if (g_padCap >= 0) {
        // Buttons already down when the capture starts (latching switches, stuck buttons) are ignored until they are released.
        static BMask base[8];
        static Sint16 axBase[8][16];
        if (!g_padCapArmed) {
            for (int i = 0; i < 8; i++) base[i] = i < g_nJoy ? g_joyMask[i] : BMask();
            for (int i = 0; i < g_nJoy; i++) {
                const int na = g_real.SDL_GetNumJoystickAxes ? (std::min)(16, g_real.SDL_GetNumJoystickAxes(g_joy[i].j)) : 0;
                for (int a = 0; a < na; a++) axBase[i][a] = g_real.SDL_GetJoystickAxis(g_joy[i].j, a);
            }
            g_padCapArmed = true; g_capMask = BMask(); g_capName[0] = 0;
        }
        if (g_padCap == 5 && !g_capMask.any() && g_real.SDL_GetNumJoystickAxes) {  // the bucket dump control may also be an axis: half its range away from where it rested
            for (int i = 0; i < g_nJoy; i++) {
                const int na = (std::min)(16, g_real.SDL_GetNumJoystickAxes(g_joy[i].j));
                for (int a = 0; a < na; a++) {
                    const int v = g_real.SDL_GetJoystickAxis(g_joy[i].j, a), dv = v - axBase[i][a];
                    if (dv > 16000 || dv < -16000) {
                        PadBind &b = g_bind[5];
                        memset(&b, 0, sizeof b);
                        snprintf(b.dev, sizeof b.dev, "%s", g_joy[i].name);
                        b.ax = a + 1; b.axDir = dv > 0 ? 1 : -1; b.axRest = axBase[i][a];
                        logf("button binding: %s = %s axis %d %s (rests at %d)", kBindName[5], b.dev, a, b.axDir > 0 ? "+" : "-", b.axRest);
                        g_padCap = -1;
                        g_panelDirty = true;
                        saveSettings();
                        return;
                    }
                }
            }
        }
        BMask fresh[8];
        bool any = false;
        for (int i = 0; i < g_nJoy; i++) { base[i] = base[i] & g_joyMask[i]; fresh[i] = g_joyMask[i].minus(base[i]); any = any || fresh[i].any(); }
        if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) || now - g_padCapT0 > 20000) { g_padCap = -1; g_panelDirty = true; logf("button binding cancelled"); return; }
        if (any) {
            for (int i = 0; i < g_nJoy; i++) {
                if (!fresh[i].any()) continue;
                if (!g_capName[0]) snprintf(g_capName, sizeof g_capName, "%s", g_joy[i].name);
                if (!strcmp(g_capName, g_joy[i].name)) g_capMask = g_capMask | fresh[i];
            }
        } else if (g_capMask.any()) {
            PadBind &b = g_bind[g_padCap];
            memset(&b, 0, sizeof b);
            snprintf(b.dev, sizeof b.dev, "%s", g_capName);
            for (int k = 0; k < 128 && b.nb < 3; k++) if (g_capMask.get(k)) b.btn[b.nb++] = k;
            b.hold = 0.0f;
            logf("button binding: %s = %s, %d button(s) (hold instant)", kBindName[g_padCap], b.dev, b.nb);
            g_padCap = -1;
            g_panelDirty = true;
            saveSettings();
        }
        return;
    }
    for (int a = 0; a < kBindN; a++) {
        const PadBind &b = g_bind[a];
        bool down = false;
        if (b.ax > 0) {  // axis binding (bucket dump): a third of its travel from rest, in the captured direction
            for (int i = 0; i < g_nJoy && !down; i++) {
                if (strcmp(g_joy[i].name, b.dev) || !g_real.SDL_GetNumJoystickAxes || b.ax > g_real.SDL_GetNumJoystickAxes(g_joy[i].j)) continue;
                const int v = g_real.SDL_GetJoystickAxis(g_joy[i].j, b.ax - 1);
                const int travel = b.axDir > 0 ? 32767 - b.axRest : b.axRest + 32768;
                down = (v - b.axRest) * b.axDir > (travel > 6000 ? travel : 6000) / 3;
            }
        }
        if (b.nb > 0) {
            for (int i = 0; i < g_nJoy && !down; i++) {
                if (strcmp(g_joy[i].name, b.dev)) continue;
                bool all = true;
                for (int k = 0; k < b.nb; k++) if (b.btn[k] > 127 || !g_joyMask[i].get(b.btn[k])) all = false;
                down = all;
            }
        }
        if (a == 5) {  // bucket dump: a held state for the force feedback, not an action
            if (down != g_dumpCtl) { g_dumpCtl = down; if (g_diag) logf("bucket dump control %s", down ? "held" : "released"); }
            continue;
        }
        if (!down) { g_bT0[a] = 0; g_bFired[a] = false; continue; }
        if (!g_bT0[a]) g_bT0[a] = now;
        if (!g_bFired[a] && (double)(now - g_bT0[a]) >= (double)b.hold * 1000.0) {
            g_bFired[a] = true;
            if (!g_panelOpen || a == 0) fireBind(a);
        }
    }
}

static void controllersStep() {
    const ULONGLONG now = GetTickCount64();
    joysticksStep(now);
    if (!(g_real.SDL_WasInit && (g_real.SDL_WasInit(SDL_INIT_GAMEPAD) & SDL_INIT_GAMEPAD) && g_real.SDL_GetGamepads && g_real.SDL_OpenGamepad)) return;
    if (now >= g_physNext) {  // (re)open the connected gamepads
        g_physNext = now + 1500;
        for (int i = 0; i < g_nPhys; i++) if (g_physPad[i] && g_real.SDL_CloseGamepad) g_real.SDL_CloseGamepad(g_physPad[i]);
        g_nPhys = 0;
        int n = 0;
        SDL_JoystickID *ids = g_real.SDL_GetGamepads(&n);
        if (ids) {
            for (int i = 0; i < n && g_nPhys < 4; i++) {
                SDL_Gamepad *gp = g_real.SDL_OpenGamepad(ids[i]);
                if (gp) g_physPad[g_nPhys++] = gp;
            }
            if (g_real.SDL_free) g_real.SDL_free(ids);
        }
    }
    bool up = false, dn = false, lf = false, rt = false, bA = false, bB = false, bL = false, bR = false;
    for (int i = 0; i < g_nPhys; i++) {
        SDL_Gamepad *p = g_physPad[i];
        auto B = [&](SDL_GamepadButton b) { return g_real.SDL_GetGamepadButton(p, b); };
        up |= B(SDL_GAMEPAD_BUTTON_DPAD_UP);
        dn |= B(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
        lf |= B(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
        rt |= B(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
        bA |= B(SDL_GAMEPAD_BUTTON_SOUTH);
        bB |= B(SDL_GAMEPAD_BUTTON_EAST);
        bL |= B(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
        bR |= B(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        const Sint16 ax = g_real.SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTX), ay = g_real.SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTY);
        if (ay < -20000) up = true;
        if (ay > 20000) dn = true;
        if (ax < -20000) lf = true;
        if (ax > 20000) rt = true;
    }
    if (g_padCap >= 0) up = dn = lf = rt = bA = bB = bL = bR = false;  // capturing a button: the menu pad controls stand still

    // hold gestures: LB + RB = VR menu, LB alone = recenter (not while the menu is open)
    {
        const bool both = bL && bR && g_bind[0].nb == 0, left = bL && !bR && !g_panelOpen && g_bind[1].nb == 0;
        if (both) {
            if (!g_gestT0[0]) g_gestT0[0] = now;
            if (!g_gestFired[0] && (double)(now - g_gestT0[0]) >= (double)g_bind[0].hold * 1000.0) { g_gestFired[0] = true; togglePanelFromPad(); }
        } else { g_gestT0[0] = 0; g_gestFired[0] = false; }
        if (left) {
            if (!g_gestT0[1]) g_gestT0[1] = now;
            if (!g_gestFired[1] && (double)(now - g_gestT0[1]) >= (double)g_bind[1].hold * 1000.0) {
                g_gestFired[1] = true;
                g_recenter = true;
                g_arDone = true;
                g_panelDirty = true;
                logf("recenter (gamepad gesture)");
            }
        } else { g_gestT0[1] = 0; g_gestFired[1] = false; }
    }

    if (!g_panelOpen) { g_navPrev[0] = bA; g_navPrev[1] = bB; g_navPrev[2] = bL; g_navPrev[3] = bR; g_navNext = 0; return; }
    // menu navigation: D-pad / left stick = select + change, A = action, B = close + save, LB / RB = previous / next tab
    const bool anyDir = up || dn || lf || rt;
    if (!anyDir) g_navNext = 0;
    else if (now >= g_navNext) {
        g_navNext = now + 260;
        const int n = tabCount(g_panelTab);
        if (up) g_panelSel = (g_panelSel + n - 1) % n, g_panelDirty = true;
        else if (dn) g_panelSel = (g_panelSel + 1) % n, g_panelDirty = true;
        else if (lf) panelAdjust(panelCurItem(), -1);
        else if (rt) panelAdjust(panelCurItem(), +1);
    }
    if (bA && !g_navPrev[0]) panelAction(panelCurItem());
    if (bB && !g_navPrev[1]) togglePanelFromPad();
    for (int k = 0; k < 2; k++) {
        const bool d = k ? bR : bL;
        if (d && !g_navPrev[2 + k] && g_panelOpen) stepTab(k ? 1 : -1);
    }
    g_navPrev[0] = bA; g_navPrev[1] = bB; g_navPrev[2] = bL; g_navPrev[3] = bR;
}

// mouse cursor: shown in menus (mouse moving, game not capturing the mouse), hidden while driving
static POINT g_lastPt = {-1, -1};
static ULONGLONG g_lastMove = 0;
// True while the game uses the mouse as a menu cursor (cursor visible, no relative camera-look mode): head coupling must not inject then.
static bool menuCursorNow() {
    if (!g_real.SDL_CursorVisible()) return false;
    if (g_window && g_real.SDL_GetWindowRelativeMouseMode(g_window)) return false;
    return true;
}
static bool cursorWanted(const POINT &pt) {
    const ULONGLONG now = GetTickCount64();
    if (pt.x != g_lastPt.x || pt.y != g_lastPt.y) { g_lastPt = pt; g_lastMove = now; }
    if (g_cursorMode == 2) return false;
    if (g_cursorMode == 1) return true;
    if (!g_real.SDL_CursorVisible()) return false;
    if (g_window && g_real.SDL_GetWindowRelativeMouseMode(g_window)) return false;
    return (double)(now - g_lastMove) < (double)g_cursorHide * 1000.0;
}

// ---------------------------------------------------------------------------
// Frame boundary
// ---------------------------------------------------------------------------
static int cabVehicle();
// v1.0.15: the layout of the cab's own parts decides (cabVehicle); the HUD panel is the fallback. The game update of 14 Dec 2026
// (build 27366926) changed the panel sizes, and they depend on the game's HUD settings too.
// Vehicle from the HUD panel in the bottom-left corner (sizes at 3840 x 2160, scaled to the render size): dozer 627x167,
// loaders 400x167, hauler 385x133, excavator 374x165 (full game), no panel = truck. The result must hold for about a second.
static void vehDetect() {
    const ULONGLONG now = GetTickCount64();
    static bool hudLogged = false;
    if (!g_inVeh) { g_vehDet = -1; g_vehSure = false; g_vehCand = -2; g_vehCandT = 0; g_vehEnterT = 0; hudLogged = false; return; }
    if (!g_vehEnterT) { g_vehEnterT = now; g_vehGoneT = 0; }
    std::string said;
    const int byGame = gameVehicle(&said);
    if (byGame != -1) g_vehGoneT = 0;
    if (byGame >= 0) {
        if (!g_vehSure || g_vehDet != byGame) {
            g_vehSure = true;
            g_vehDet = byGame;
            logf("vehicle detected: %s (the game's name: %s)", vehName(byGame), said.c_str());
            g_panelDirty = true;
        }
        static ULONGLONG checked = 0;  // the old way beside it, for the log
        const int cab = cabVehicle();
        if (cab >= 0 && cab != byGame && checked != g_vehEnterT) { checked = g_vehEnterT; logf("vehicle: the cab parts look like %s, the game says %s", vehName(cab), said.c_str()); }
        return;
    }
    if (!hudLogged && now - g_vehEnterT > 2500) {  // full game: learn its HUD panel sizes (the demo's sizes do not show up there)
        hudLogged = true;
        char b[1024]; int o = 0, k = 0;
        for (int i = 0; i < g_hudN && o < 960 && k < 24; i++) {
            const SDL_Rect &r = g_hud[i].r;
            if (r.w <= 0 || r.h <= 0) continue;
            bool dup = false;
            for (int j = 0; j < i && !dup; j++) dup = g_hud[j].r.x == r.x && g_hud[j].r.y == r.y && g_hud[j].r.w == r.w && g_hud[j].r.h == r.h;
            if (dup) continue;
            o += snprintf(b + o, sizeof b - o, " %dx%d@%d,%d", r.w, r.h, r.x, r.y); k++;
        }
        b[o] = 0;
        logf("vehicle: HUD rects this frame (%d draws, HUD %dx%d):%s", g_hudN, (int)hudW(), (int)hudH(), o ? b : " none");
    }
    const int cabV = cabVehicle();
    if (cabV >= 0) {
        if (!g_vehSure) g_panelDirty = true;
        g_vehSure = true;
        if (g_vehDet != cabV) { g_vehDet = cabV; logf("vehicle detected: %s (cab parts)", vehName(cabV)); g_panelDirty = true; }
        return;
    }
    if (byGame == -1) {  // the game knows of no vehicle: a menu or a loading screen, no guess from the HUD
        // getting out: the camera follows a moment later, the seat must not jump before that
        if (g_vehDet >= 0 && vehicles::onFoot(said)) {
            if (!g_vehGoneT) g_vehGoneT = now;
            if (now - g_vehGoneT > 1500) { g_vehDet = -1; g_vehSure = false; g_panelDirty = true; }
        }
        return;
    }
    const int hudHgt = (int)hudH();
    if (g_hudN <= 0 || hudHgt == 0) return;
    // Bottom-left HUD panel size at 3840 x 2160 -> vehicle. Demo: dozer 627x167, loaders 400x167, hauler 385x133. Full game
    // (v0.9.61 drive-through): excavator 374x165, large loader 371x165, hauler 277x141, dozer 456x117, truck 281x75. The loader
    // and excavator differ by 3 px, so the closest size wins, not the first within the tolerance.
    static const int sz[][3] = {{627, 167, 3}, {400, 167, 1}, {385, 133, 2}, {374, 165, 4}, {371, 165, 1}, {277, 141, 2}, {456, 117, 3}, {281, 75, 0},
                               {227, 196, 2}, {273, 196, 1}, {273, 136, 3}, {219, 114, 0}, {277, 196, 4},  // game build 27366926 (v1.0.17: all five)
                               {335, 244, 1}, {335, 170, 3}, {339, 244, 4}, {412, 355, 5}};  // December 2026 update (hauler and pickup not seen yet)
    const int nSz = (int)(sizeof sz / sizeof sz[0]);
    const double sc = (double)(g_hudOwn && g_hudH ? g_hudH : g_fixW && g_realSwapH ? g_realSwapH : g_swapH) / 2160.0;  // the HUD keeps the size it got for the window
    const int tol = (int)std::fmax(2.0, 6.0 * sc + 0.5);
    int cand = -1, cw = 0, ch = 0, bestE = 1 << 30;
    for (int i = 0; i < g_hudN; i++) {
        const SDL_Rect &r = g_hud[i].r;
        if (r.x > (int)(60.0 * sc) || r.y < hudHgt / 2) continue;  // bottom-left corner only
        for (int k = 0; k < nSz; k++) {
            const int ew = std::abs(r.w - (int)std::lround(sz[k][0] * sc)), eh = std::abs(r.h - (int)std::lround(sz[k][1] * sc));
            if (ew <= tol && eh <= tol && ew + eh < bestE) { bestE = ew + eh; cand = sz[k][2]; cw = r.w; ch = r.h; }
        }
    }
    {   // an unknown bottom-left panel: log it once per vehicle entry, to learn the remaining machines
        static ULONGLONG loggedEnter = 0;
        if (cand < 0 && loggedEnter != g_vehEnterT && now - g_vehEnterT > 2500)
            for (int i = 0; i < g_hudN; i++) {
                const SDL_Rect &r = g_hud[i].r;
                if (r.x > (int)(60.0 * sc) || r.y < hudHgt / 2) continue;
                loggedEnter = g_vehEnterT;
                logf("vehicle: unknown HUD panel %dx%d at %d,%d (HUD %dx%d): reported as %s", r.w, r.h, r.x, r.y, (int)hudW(), (int)hudH(), vehName(0));
                break;
            }
    }
    if (cand != g_vehCand) { g_vehCand = cand; g_vehCandT = now; if (cand >= 0) { g_panelW = cw; g_panelH = ch; } return; }
    if (now - g_vehCandT < 1000) return;
    if (cand < 0 && (g_vehDet >= 0 || now - g_vehEnterT < 1500)) return;  // no panel only counts as the truck while still undecided
    if (cand >= 0 && !g_vehSure) { g_vehSure = true; g_panelDirty = true; }
    if ((cand < 0 ? 0 : cand) != g_vehDet) {
        g_vehDet = cand < 0 ? 0 : cand;
        if (cand < 0) logf("vehicle detected: %s (no HUD panel)", vehName(0));
        else logf("vehicle detected: %s (HUD panel %dx%d)", vehName(g_vehDet), g_panelW, g_panelH);
        g_panelDirty = true;
    }
}
static void toolSummary();
static void endFrame() {
    vehDetect();
    toolSummary();
    waterFrameEnd();
    g_uiPassPtr = nullptr;
    g_frame++;
    if ((g_frame % 1800) == 60 && g_obsF5 > 0.2f && g_obsF0 > 0.2f)
        logf("game camera FOV: vertical %.1f deg, horizontal %.1f deg (projection scale %.3f / %.3f), camera mode %d, distance param %.2f", 2.0 * std::atan(1.0 / g_obsF5) * 57.29578,
             2.0 * std::atan(1.0 / g_obsF0) * 57.29578, g_obsF5, g_obsF0, g_cplMode, g_camF27);
    if ((g_frame % 600) == 0 && (g_padAxisCalls || g_padBtnCalls)) {
        logf("gamepad: the game read %llu axes and %llu buttons in the last 600 frames", g_padAxisCalls, g_padBtnCalls);
        g_padAxisCalls = g_padBtnCalls = 0;
    }
    const bool summarize = (g_frame <= 60) || g_tracing;  // v1.0.35: no longer every 300th frame (see g_collect)
    if (summarize) {
        logf("=== frame %llu: %zu passes (swapchain %ux%u) ===", (unsigned long long)g_frame, g_passes.size(), g_swapW,
             g_swapH);
        for (const PassRec &p : g_passes) {
            logf("  pass %d: color0=%ux%u fmt=%d%s ncolor=%u load=%d depth=%s(fmt %d) pipelines=%u draws=%u matrices=%u",
                 p.index, p.w, p.h, p.fmt, p.swapTarget ? " [SWAPCHAIN]" : "", p.ncolor, p.loadOp,
                 p.hasDepth ? "yes" : "no", p.depthFmt, p.pipelineBinds, p.draws, p.matrices);
        }
        for (auto &kv : g_uniformSigs) logf("  uniform: %s x%u", kv.first.c_str(), kv.second);
    }
    if (summarize && g_stereo)
        logf("  stereo: eye=%d camera_blocks=%u draw_blocks=%u total_camera=%llu ipd=%.1fmm xr=%s", g_eye, g_patchedThisFrame,
             g_patchedDrawsThisFrame, (unsigned long long)g_patchedTotal, g_ipd * 1000.0f,
             (g_xrOk && g_xrFrameValid) ? "ON" : (g_xrOk ? "waiting" : "off"));
    if (summarize && g_stereo)
        logf("  stereo 240-byte blocks in scene passes: vertex ok=%u not-MVP=%u | fragment ok=%u not-MVP=%u", g_ok240[0],
             g_fail240[0], g_ok240[1], g_fail240[1]);
    g_ok240[0] = g_ok240[1] = g_fail240[0] = g_fail240[1] = 0;
    if (summarize && g_xrOk) logf("  xr ui: ui_passes=%u", g_uiPassesThisFrame);
    if (summarize && g_fpAct)
        logf("  first person: valid=%d camera f[27]=%.3f pivot=(%.2f %.2f %.2f) hidden draws so far=%u", (int)g_fpValid, g_fpDist,
             g_fpPiv[0], g_fpPiv[1], g_fpPiv[2], g_fpHidden);
    if (summarize && g_dual) {
        logf("  dual eye: replayed passes=%u ops=%u right-eye image=%s", g_statPasses, g_statOps, g_replayOk ? "ok" : "NONE");
    }
    g_statPasses = 0;
    g_statOps = 0;
    g_replay.clear();
    g_recByPass.clear();
    g_rcDepthPass = -1;
    g_rcDepthSeen = 0;
    g_recPassPtr = nullptr;
    g_recIdx = -1;
    g_replayOk = false;
    g_uiPassesThisFrame = 0;
    if (g_tracing) g_failDumps = 0;
    g_patchedThisFrame = 0;
    g_patchedDrawsThisFrame = 0;
    g_haveM = false;  // M / D belong to one eye of one frame
    g_passes.clear();
    g_passByPtr.clear();
    g_uniformSigs.clear();

    if (g_tracing) {
        if (g_trace) { fclose(g_trace); g_trace = nullptr; }
        g_tracing = false;
        logf("trace written (%zu bytes)", g_traceBytes);
    }
    if (g_traceNext) {
        g_traceNext = false;
        char path[MAX_PATH + 64];
        snprintf(path, sizeof path, "%svrprobe_frame_%d.txt", g_dir, ++g_traceCount);
        g_trace = fopen(path, "w");
        g_traceBytes = 0;
        g_dumpCount.clear();
        g_tracing = g_trace != nullptr;
        logf("tracing next frame to %s", path);
    }

    const bool down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (down && !g_f9Down) g_traceNext = true;
    g_f9Down = down;

    if (g_flatOnly) {
    } else if (g_xrOk) {  // v0.9.97: VR <-> flat on the monitor (v0.9.98: rebindable key, default F10)
        if (g_keyFlat && !g_rebind && keyEdge(g_keyFlat, g_keyFlatState)) { g_flatReq = !g_flat; logf("flat mode: %s requested (key %s)", g_flatReq ? "on" : "off", vkToText(g_keyFlat).c_str()); }
    } else if (keyEdge(VK_F10, g_keyF10)) { g_stereo = !g_stereo; logf("stereo %s", g_stereo ? "ON" : "OFF"); }  // no headset: side-by-side preview on/off
    if (!g_flatOnly && keyEdge(VK_F11, g_keyF11)) { g_swapEyes = !g_swapEyes; logf("eyes swapped=%d", (int)g_swapEyes); }
    // Hold PgUp/PgDn: eye separation grows/shrinks about 2x per second (from 64 mm up to several metres).
    // F8: jump between 64 mm / 1 m / 3 m (1 m and 3 m make the left/right difference unmistakable). F12: 64 mm.
    {
        const bool up = (GetAsyncKeyState(VK_PRIOR) & 0x8000) != 0, dn = (GetAsyncKeyState(VK_NEXT) & 0x8000) != 0;
        if (g_xrOk) {  // headset mode: PgUp/PgDn scale the head movement/IPD relative to the game world
            if (up) g_xrScale *= 1.01f;
            if (dn) g_xrScale /= 1.01f;
            if ((up || dn) && (g_frame % 20 == 0)) logf("xr world scale=%.3f", g_xrScale);
            if (g_keyRecenter && !g_rebind && keyEdge(g_keyRecenter, g_keyF7)) { g_recenter = true; g_arDone = true; g_panelDirty = true; }
            if (g_keyShot && !g_rebind && keyEdge(g_keyShot, g_keyShotState)) g_shotReq = true;
            if (keyEdge(VK_F5, g_keyF5)) { g_uiWidth /= 1.15f; logf("xr ui width=%.2fm", g_uiWidth); }
            if (keyEdge(VK_F6, g_keyF6)) { g_uiWidth *= 1.15f; logf("xr ui width=%.2fm", g_uiWidth); }
            panelKeys();
        } else if (g_flatOnly) {
            panelKeys();
        } else {
        if (up) g_ipd = (g_ipd < 0.001f ? 0.001f : g_ipd) * 1.03f;
        if (dn) g_ipd = g_ipd / 1.03f;
        if (g_ipd > 20.0f) g_ipd = 20.0f;
        if ((up || dn) && (g_frame % 20 == 0)) logf("ipd=%.1fmm", g_ipd * 1000.0f);
        }
    }
    g_eye = observeOnly() ? 0 : (int)((g_frame & 1) ^ (g_swapEyes ? 1 : 0));  // eye for the frame that starts now
    // v1.0.35: the per-draw / uniform bookkeeping ran on every 300th frame with diagnostics on and cost the game thread ~4 ms there:
    // a hitch every 3.3 s (seen as a jump in excavator turns). Now only at the start and while tracing.
    g_collect = g_tracing || (g_frame + 1) <= 60;
}


// ---------------------------------------------------------------------------
// SimHub external-sim telemetry: one UDP packet (layout generated by SimHub's definition editor, 83 bytes) at ~100 Hz.
// Motion values come from the game's own camera pose (without our VR changes) while the player is in a vehicle; on foot the packets
// keep flowing but carry zero motion and "user not in control".
// ---------------------------------------------------------------------------
#pragma pack(push, 1)
struct SimHubPacket {
    uint32_t GameSignature, TelemetrySignature;
    uint16_t LayoutMajorVersion, LayoutMinorVersion;
    uint64_t EmitterInstanceId;
    uint8_t PacketId;
    uint64_t PacketsCounter;
    uint8_t IsSessionRunning, IsSessionPaused;
    uint64_t SessionId;
    uint8_t IsReplay, IsUserInControl, IsAIInControl, IsSpectator;
    double SessionTimeSeconds;
    uint32_t PhysicsDiscontinuityCounter;
    float SpeedKmh, YawDegrees, PitchDegrees, RollDegrees, LocalSurgeMs2, LocalSwayMs2, LocalHeaveMs2;
    char VehicleName[256];  // UTF-8, zero padded
    char VehicleId[128];
};
#pragma pack(pop)
static_assert(sizeof(SimHubPacket) == 467, "SimHub packet layout mismatch");

struct SimShared {
    float speed, yaw, pitch, roll, surge, sway, heave;
    int veh;  // vehicle number (g_vehicles), -1 unknown
    bool inCtl;
    bool held;     // third person (no cab part): speed and attitude are the last cockpit values, held
    double stamp;  // QPC seconds of the last pose update
    unsigned disc;
};
static CRITICAL_SECTION g_simCs;
static bool g_simCsInit = false;
static SimShared g_simSh;

static double qpcSeconds() {
    static double inv = 0.0;
    if (inv == 0.0) { LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); inv = 1.0 / (double)fq.QuadPart; }
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return (double)q.QuadPart * inv;
}

static bool rideCtl() { return g_riding && !g_inVeh && !ride::fallen(g_rideTilt, g_rideSpeed); }  // on the bike and driving
static bool vehCtl() { return g_inVeh || rideCtl(); }
static int vehEffective() {
    if (!g_inVeh && g_riding) { const int gv = gameVehicle(); return g_vehSel > 0 ? g_vehSel - 1 : gv >= 0 ? gv : kVehBike; }
    if (!g_inVeh) return -1;
    return g_vehSel > 0 ? g_vehSel - 1 : g_vehDet;
}

// Final stage: publishes the values; for a while after a switch (cockpit <-> third person) the output eases toward the new values.
static void simPublish(const SimShared &sh, double now, bool newMode) {
    static SimShared out;
    static bool haveOut = false;
    static double tPub = 0.0, swT = 0.0;
    const double dt = now - tPub;
    tPub = now;
    if (newMode) swT = g_simRampS;
    if (!haveOut || dt <= 0.0 || dt > 0.5) { out = sh; haveOut = true; }
    else {
        double al = 1.0;
        if (swT > 0.0) { al = dt / (g_simRampS / 3.0 + dt); swT -= dt; }
        const float a = (float)al;
        out.speed += a * (sh.speed - out.speed);
        out.pitch += a * (sh.pitch - out.pitch);
        out.roll += a * (sh.roll - out.roll);
        out.surge += a * (sh.surge - out.surge);
        out.sway += a * (sh.sway - out.sway);
        out.heave += a * (sh.heave - out.heave);
        float dy = sh.yaw - out.yaw;
        while (dy > 180.0f) dy -= 360.0f;
        while (dy < -180.0f) dy += 360.0f;
        out.yaw += a * dy;
        if (out.yaw < 0.0f) out.yaw += 360.0f;
        if (out.yaw >= 360.0f) out.yaw -= 360.0f;
    }
    out.inCtl = sh.inCtl;
    out.held = sh.held;
    g_liveSpeed = out.speed; g_livePitch = out.pitch; g_liveRoll = out.roll;
    out.veh = sh.veh;
    out.stamp = now;
    out.disc = sh.disc;
    if (g_simCsInit) { EnterCriticalSection(&g_simCs); g_simSh = out; LeaveCriticalSection(&g_simCs); }
}

// Called once per game frame with the lock held.
static void simUpdate() {
    static double tPrev = 0.0, gain = 0.0;
    static float pPrev[3], vS[3], aS[3], vPrevS[3];
    static bool have = false;
    g_simStatus = !g_simOn ? 0 : (vehCtl() ? 2 : 1);
    if (!g_simNew) return;
    g_simNew = false;
    if (!g_simOn && !g_ffbOn) { have = false; return; }
    const double now = qpcSeconds();
    static SimShared lastSh;
    static bool haveLast = false;
    if (!g_inVeh) haveLast = false;
    float Rbike[9];
    const bool bike = g_riding && !g_inVeh && g_fpMiss == 0 && ride::bikeFrame(g_rideAxes, g_rideUpAx, Rbike);
    if (g_riding && !g_inVeh && !bike) return;  // the rider was not drawn in this frame: keep the last values
    const int mode = bike ? 4 : g_inVeh ? (g_simVehOk ? 1 : ((g_tpTrack && g_cplMode == 0 && g_tpRun > 0) ? 3 : 2)) : 0;  // 0 camera based, 1 cab part, 2 held, 3 third person (orbit pivot), 4 dirt bike (its rider)
    static int lastMode = -1;
    const bool newMode = (mode != lastMode);
    if (newMode) {
        lastMode = mode;
        have = false;  // the position source changes: restart the speed / acceleration estimate
    }
    if (mode == 2) {  // no cab part to read the vehicle from (third person, or not found yet): hold speed and attitude, let the accelerations fade, ignore camera / mouse
        if (haveLast) {
            SimShared h = lastSh;
            h.surge = h.sway = h.heave = 0.0f;
            h.veh = vehEffective();
            h.held = true;
            simPublish(h, now, newMode);
        }
        return;
    }
    const bool fromPart = (mode == 1);
    static float hf[2] = {0.0f, -1.0f};   // third person: heading of the vehicle (horizontal unit vector, x / z)
    static bool hfInit = false;
    static float tpPitch = 0.0f;
    float pv[3] = {g_fpCam[0], g_fpCam[1], g_fpCam[2]};
    if (mode == 3) {  // vehicle position integrated from the displacement of its moving parts (tpTrack)
        pv[0] = g_tpPos[0]; pv[1] = g_tpPos[1]; pv[2] = g_tpPos[2];
        if (newMode) { hfInit = false; tpPitch = 0.0f; logf("simhub: third person motion from the vehicle's moving parts"); }
    }
    if (bike) for (int k = 0; k < 3; k++) pv[k] = g_fpWorld[k];
    const float p[3] = {fromPart ? g_refWorld[0] : (mode >= 3 ? pv[0] : g_fpCam[0]), fromPart ? g_refWorld[1] : (mode >= 3 ? pv[1] : g_fpCam[1]), fromPart ? g_refWorld[2] : (mode >= 3 ? pv[2] : g_fpCam[2])};
    const double dt = now - tPrev;
    float dp[3] = {p[0] - pPrev[0], p[1] - pPrev[1], p[2] - pPrev[2]};
    const float jump = std::sqrt(dp[0] * dp[0] + dp[1] * dp[1] + dp[2] * dp[2]);
    const bool restart = !have || dt < 0.0005 || dt > 0.25 || jump > 4.0f;
    if (have && jump > 4.0f && dt > 0.0005 && dt <= 0.25) g_simDisc++;  // camera cut / teleport
    memcpy(pPrev, p, sizeof pPrev);
    tPrev = now;
    if (restart) {
        have = true;
        for (int i = 0; i < 3; i++) vS[i] = vPrevS[i] = aS[i] = 0.0f;
        return;
    }
    const float tau = g_simSmoothMs * 0.001f, al = (float)dt / (tau + (float)dt);
    for (int i = 0; i < 3; i++) {
        const float vr = dp[i] / (float)dt;
        vPrevS[i] = vS[i];
        vS[i] += al * (vr - vS[i]);
        const float ar = (vS[i] - vPrevS[i]) / (float)dt;
        aS[i] += al * (ar - aS[i]);
    }
    const float *R = bike ? Rbike : fromPart ? g_simVeh : g_simVg;  // rows: right, up, back (vehicle pose from the cab part when available)
    float Rtp[9];
    if (mode == 3) {  // level frame turned to the vehicle heading; the heading follows the horizontal velocity (not while reversing)
        float cf[2] = {-g_simVg[6], -g_simVg[8]};
        float cl = std::sqrt(cf[0] * cf[0] + cf[1] * cf[1]);
        if (cl < 1e-3f) { cf[0] = 0.0f; cf[1] = -1.0f; cl = 1.0f; }
        cf[0] /= cl; cf[1] /= cl;
        if (!hfInit) { hf[0] = cf[0]; hf[1] = cf[1]; hfInit = true; }
        const float hv = std::sqrt(vS[0] * vS[0] + vS[2] * vS[2]);
        if (hv > 1.5f) {
            const float vx = vS[0] / hv, vz = vS[2] / hv;
            if (vx * hf[0] + vz * hf[1] > -0.5f) {  // within 120 deg of the heading: forward driving, follow it
                const float k = 0.15f;
                float nx = hf[0] + k * (vx - hf[0]), nz = hf[1] + k * (vz - hf[1]);
                const float nl = std::sqrt(nx * nx + nz * nz);
                if (nl > 1e-3f) { hf[0] = nx / nl; hf[1] = nz / nl; }
            }
            const float sg = (vx * hf[0] + vz * hf[1]) >= 0.0f ? 1.0f : -1.0f;
            const float pt = -std::atan2(vS[1] * sg, hv) * 57.29578f;
            tpPitch += 0.05f * (pt - tpPitch);
        } else tpPitch += 0.05f * (0.0f - tpPitch);
        const float cp = cf[0] * hf[0] + cf[1] * hf[1], sp = cf[0] * hf[1] - cf[1] * hf[0];
        float rl = std::sqrt(g_simVg[0] * g_simVg[0] + g_simVg[2] * g_simVg[2]);
        if (rl < 1e-3f) rl = 1.0f;
        const float rx = g_simVg[0] / rl, rz = g_simVg[2] / rl;
        Rtp[0] = rx * cp - rz * sp; Rtp[1] = 0.0f; Rtp[2] = rx * sp + rz * cp;
        Rtp[3] = 0.0f; Rtp[4] = 1.0f; Rtp[5] = 0.0f;
        Rtp[6] = -hf[0]; Rtp[7] = 0.0f; Rtp[8] = -hf[1];
        R = Rtp;
    }
    const float fwd[3] = {-R[6], -R[7], -R[8]};
    auto dot3 = [](const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    const float cx = R[1] * R[5] - R[2] * R[4], cy = R[2] * R[3] - R[0] * R[5], cz = R[0] * R[4] - R[1] * R[3];  // right x up
    const float hs = (cx * R[6] + cy * R[7] + cz * R[8]) >= 0.0f ? 1.0f : -1.0f;                                  // world handedness
    float yaw = std::atan2(hs * fwd[0], -fwd[2]) * 57.29578f;
    if (yaw < 0.0f) yaw += 360.0f;
    const float pitch = mode == 3 ? tpPitch : -std::asin(clampf(fwd[1], -1.0f, 1.0f)) * 57.29578f;  // third person: slope of the path
    const float roll = mode == 3 ? 0.0f : std::atan2(-R[1], R[4]) * 57.29578f;
    const double target = vehCtl() ? 1.0 : 0.0;
    const double step = dt / 0.5;
    gain += (target - gain) < -step ? -step : ((target - gain) > step ? step : (target - gain));
    const float gn = (float)gain;
    SimShared sh;
    sh.speed = gn * std::sqrt(vS[0] * vS[0] + vS[1] * vS[1] + vS[2] * vS[2]) * 3.6f;
    sh.yaw = yaw;
    sh.pitch = gn * pitch;
    sh.roll = gn * roll;
    sh.surge = gn * clampf(dot3(aS, fwd), -60.0f, 60.0f);
    sh.sway = gn * clampf(dot3(aS, R), -60.0f, 60.0f);
    sh.heave = gn * clampf(dot3(aS, R + 3), -60.0f, 60.0f);
    sh.inCtl = vehCtl();
    sh.held = false;
    sh.veh = vehEffective();
    sh.stamp = now;
    sh.disc = g_simDisc;
    lastSh = sh;
    haveLast = true;
    simPublish(sh, now, newMode);
    if ((g_frame % 300) == 0 && vehCtl())
        logf("simhub%s: speed %.1f km/h yaw %.0f pitch %.1f roll %.1f accel surge %.2f sway %.2f heave %.2f m/s2", mode == 3 ? " (third person)" : bike ? " (dirt bike)" : "", sh.speed, sh.yaw, sh.pitch, sh.roll, sh.surge, sh.sway, sh.heave);
}

static float softLimit(float x, float L) {  // linear up to 70 % of L, then eases toward L
    const float k = 0.7f * L, a = std::fabs(x);
    if (a <= k) return x;
    const float r = L - k;
    return (x < 0.0f ? -1.0f : 1.0f) * (k + r * std::tanh((a - k) / r));
}

static DWORD WINAPI simThread(LPVOID) {
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) { logf("simhub: WSAStartup failed"); return 1; }
    SOCKET sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) { logf("simhub: socket() failed"); return 1; }
    sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    int curPort = -1;
    SimHubPacket pk;
    memset(&pk, 0, sizeof pk);
    pk.GameSignature = 0x29E18277u;
    pk.TelemetrySignature = 3583293000u;
    pk.LayoutMajorVersion = 1;
    pk.LayoutMinorVersion = 0;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    pk.EmitterInstanceId = ((uint64_t)GetTickCount64() << 24) ^ (uint64_t)q.QuadPart ^ 0x5DEECE66Dull;
    if (!pk.EmitterInstanceId) pk.EmitterInstanceId = 1;
    pk.SessionId = (pk.EmitterInstanceId * 6364136223846793005ull) + 1442695040888963407ull;
    const double t0 = qpcSeconds();
    HANDLE tm = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (tm) { LARGE_INTEGER due; due.QuadPart = -100000LL; SetWaitableTimer(tm, &due, 10, nullptr, nullptr, FALSE); }
    logf("simhub: UDP sender started (127.0.0.1, %d bytes/packet)", (int)sizeof pk);
    for (;;) {
        if (tm) WaitForSingleObject(tm, 100); else Sleep(10);
        if (!g_simOn) continue;
        if (g_simPort != curPort) { curPort = g_simPort; addr.sin_port = htons((u_short)curPort); logf("simhub: sending to 127.0.0.1:%d", curPort); }
        SimShared sh;
        EnterCriticalSection(&g_simCs);
        sh = g_simSh;
        LeaveCriticalSection(&g_simCs);
        const double now = qpcSeconds();
        const bool fresh = sh.stamp > 0.0 && (now - sh.stamp) < 0.3;
        // rig test sweep: 12 s of pitch, roll, surge, sway, heave, then all together (only while the VR menu is open)
        bool testing = false;
        float tv[5] = {0, 0, 0, 0, 0};
        const ULONGLONG tms = g_simTestMs;
        if (tms) {
            const ULONGLONG el = GetTickCount64() - tms;
            if (el >= 12000 || !g_panelOpen) g_simTestMs = 0;
            else {
                testing = true;
                const int seg = (int)(el / 2000);
                const float ph = std::sin(6.2831853f * (float)(el % 2000) / 2000.0f);
                for (int k = 0; k < 5; k++) tv[k] = (seg == k || seg == 5) ? ph : 0.0f;
            }
        }
        const bool paused = g_panelOpen && !testing;  // menu open: tell SimHub the session is paused so the rig settles
        pk.IsSessionRunning = 1;
        pk.IsSessionPaused = (fresh && !paused) ? 0 : 1;
        pk.IsUserInControl = (testing || (fresh && sh.inCtl)) ? 1 : 0;
        pk.IsAIInControl = 0;
        pk.PacketsCounter++;
        pk.SessionTimeSeconds = now - t0;
        pk.PhysicsDiscontinuityCounter = sh.disc;
        if (testing) { sh.speed = 0.0f; sh.pitch = 20.0f * tv[0]; sh.roll = 20.0f * tv[1]; sh.surge = 6.0f * tv[2]; sh.sway = 6.0f * tv[3]; sh.heave = 6.0f * tv[4]; sh.yaw = 0.0f; }
        const bool live = testing || (fresh && sh.inCtl);
        const float gs = (float)g_simStrength * 0.01f, tl = (float)g_simTiltMax;
        pk.SpeedKmh = live ? sh.speed : 0.0f;
        pk.YawDegrees = (fresh || testing) ? sh.yaw : 0.0f;
        pk.PitchDegrees = live ? softLimit(sh.pitch * gs, tl) : 0.0f;
        pk.RollDegrees = live ? softLimit(sh.roll * gs, tl) : 0.0f;
        pk.LocalSurgeMs2 = live ? sh.surge * gs : 0.0f;
        pk.LocalSwayMs2 = live ? sh.sway * gs : 0.0f;
        pk.LocalHeaveMs2 = live ? sh.heave * gs : 0.0f;
        memset(pk.VehicleName, 0, sizeof pk.VehicleName);
        memset(pk.VehicleId, 0, sizeof pk.VehicleId);
        if (fresh && sh.inCtl && sh.veh >= 0 && sh.veh < kVehN) {
            strncpy(pk.VehicleName, vehName(sh.veh), sizeof pk.VehicleName - 1);
            strncpy(pk.VehicleId, vehId(sh.veh), sizeof pk.VehicleId - 1);
        }
        ::sendto(sock, (const char *)&pk, (int)sizeof pk, 0, (const sockaddr *)&addr, (int)sizeof addr);
    }
    return 0;
}

// Tells SimHub where the definition lives (%LocalAppData%\SimHub\ExternalSims\Registrations\{id}.simlink = full path of the .simdef).
static void simRegister() {
    char la[MAX_PATH];
    if (!GetEnvironmentVariableA("LOCALAPPDATA", la, sizeof la)) return;
    const std::string def = std::string(g_dir) + "simhub\\Dirt Town.simdef";
    if (GetFileAttributesA(def.c_str()) == INVALID_FILE_ATTRIBUTES) return;  // no definition next to the mod: SimHub already has it, nothing to register
    const std::string root = std::string(la) + "\\SimHub";
    if (GetFileAttributesA(root.c_str()) == INVALID_FILE_ATTRIBUTES) { logf("simhub: %s not found (SimHub not installed?), not registering", root.c_str()); return; }
    CreateDirectoryA((root + "\\ExternalSims").c_str(), nullptr);
    const std::string reg = root + "\\ExternalSims\\Registrations";
    CreateDirectoryA(reg.c_str(), nullptr);
    const std::string file = reg + "\\f43f320a-6f07-4e8d-8719-1c1dfb226ca9.simlink";
    FILE *f = fopen(file.c_str(), "wb");
    if (!f) { logf("simhub: could not write %s", file.c_str()); return; }
    fwrite(def.data(), 1, def.size(), f);
    fclose(f);
    logf("simhub: registered %s -> %s", file.c_str(), def.c_str());
}

// ---------------------------------------------------------------------------
// Direct force feedback: SDL haptic effects on a wheel and / or an FFB joystick, from the vehicle motion (same source as SimHub).
// The game itself never sends force feedback. Runs on its own thread at 100 Hz so slow USB effect updates never stall a frame.
// Effects per device: spring (centring, heavier with speed), damper, constant force (slope pull, sideways load, jolts), sine (rumble).
// ---------------------------------------------------------------------------
struct FfbDev {
    SDL_Haptic *h = nullptr;
    SDL_HapticID id = 0;
    int role = 0;  // 1 wheel (one axis), 2 joystick (two axes)
    std::string name;
    int axes = 0;
    Uint32 feat = 0;
    bool steer = false;  // effects use the single steering axis
    SDL_HapticEffectID eSpr = -1, eDmp = -1, eCon = -1, eSin = -1;
    SDL_HapticEffect spr, dmp, con, sin;
    float lSpr = -1, lDmp = -1, lCx = 9, lCy = 9, lSm = -1, lSp = -1;
    double tCon = 0, tSin = 0, tCnd = 0;
};
static std::string lowerStr(const std::string &s) { std::string o = s; for (char &c : o) c = (char)tolower((unsigned char)c); return o; }
static bool ffbStickName(const std::string &n) {
    const std::string l = lowerStr(n);
    static const char *k[] = {"ab9", "ab6", "stick", "joystick", "flight", "hotas", "vpforce", "rhino", "brunner", "fssb"};
    for (const char *w : k) if (l.find(w) != std::string::npos) return true;
    return false;
}
static bool ffbVirtual(const std::string &n) { return lowerStr(n).find("vjoy") != std::string::npos; }

static void ffbDir(SDL_HapticDirection &d, const FfbDev &v, float x, float y) {
    memset(&d, 0, sizeof d);
    if (v.steer) { d.type = SDL_HAPTIC_STEERING_AXIS; return; }
    d.type = SDL_HAPTIC_CARTESIAN;
    if (v.role == 2 && v.axes >= 2) {
        const float l = std::sqrt(x * x + y * y);
        if (l < 1e-4f) { d.dir[0] = 10000; return; }
        d.dir[0] = (Sint32)(10000.0f * x / l);
        d.dir[1] = (Sint32)(10000.0f * y / l);
    } else d.dir[0] = 10000;
}
static void ffbCond(SDL_HapticEffect &e, const FfbDev &v, Uint16 type, float k) {
    memset(&e, 0, sizeof e);
    e.condition.type = type;
    ffbDir(e.condition.direction, v, 1.0f, 0.0f);
    e.condition.length = SDL_HAPTIC_INFINITY;
    const Sint16 c = (Sint16)(clampf(k, 0.0f, 1.0f) * 32767.0f);
    for (int a = 0; a < 3; a++) {
        if (a > 0 && !(v.role == 2 && v.axes >= 2 && a == 1)) continue;
        e.condition.right_sat[a] = e.condition.left_sat[a] = 0xFFFF;
        e.condition.right_coeff[a] = e.condition.left_coeff[a] = c;
    }
}
static void ffbConst(SDL_HapticEffect &e, const FfbDev &v, float x, float y) {
    memset(&e, 0, sizeof e);
    e.constant.type = SDL_HAPTIC_CONSTANT;
    e.constant.length = SDL_HAPTIC_INFINITY;
    if (v.role == 2 && v.axes >= 2 && !v.steer) {
        ffbDir(e.constant.direction, v, x, y);
        e.constant.level = (Sint16)(clampf(std::sqrt(x * x + y * y), 0.0f, 1.0f) * 32767.0f);
    } else {
        ffbDir(e.constant.direction, v, 1.0f, 0.0f);
        e.constant.level = (Sint16)(clampf(x, -1.0f, 1.0f) * 32767.0f);
    }
}
static void ffbSine(SDL_HapticEffect &e, const FfbDev &v, float mag, float periodMs) {
    memset(&e, 0, sizeof e);
    e.periodic.type = SDL_HAPTIC_SINE;
    ffbDir(e.periodic.direction, v, 1.0f, 0.0f);
    e.periodic.length = SDL_HAPTIC_INFINITY;
    e.periodic.period = (Uint16)clampf(periodMs, 10.0f, 1000.0f);
    e.periodic.magnitude = (Sint16)(clampf(mag, 0.0f, 1.0f) * 32767.0f);
}

static void ffbClose(FfbDev &v) {
    if (!v.h) return;
    g_real.SDL_StopHapticEffects(v.h);
    for (SDL_HapticEffectID e : {v.eSpr, v.eDmp, v.eCon, v.eSin}) if (e >= 0) g_real.SDL_DestroyHapticEffect(v.h, e);
    g_real.SDL_CloseHaptic(v.h);
    logf("ffb: released %s", v.name.c_str());
    v = FfbDev();
}

static SDL_HapticEffectID ffbMake(FfbDev &v, SDL_HapticEffect &e, const char *what) {
    const SDL_HapticEffectID id = g_real.SDL_CreateHapticEffect(v.h, &e);
    if (id < 0) { logf("ffb: %s: %s effect not created: %s", v.name.c_str(), what, g_real.SDL_GetError()); return -1; }
    if (!g_real.SDL_RunHapticEffect(v.h, id, 1)) logf("ffb: %s: %s effect did not start: %s", v.name.c_str(), what, g_real.SDL_GetError());
    return id;
}

static bool ffbOpen(FfbDev &v, SDL_HapticID id, const std::string &name, int role) {
    v = FfbDev();
    v.h = g_real.SDL_OpenHaptic(id);
    if (!v.h) { logf("ffb: could not open %s: %s", name.c_str(), g_real.SDL_GetError()); return false; }
    v.id = id; v.name = name; v.role = role;
    v.feat = g_real.SDL_GetHapticFeatures(v.h);
    v.axes = g_real.SDL_GetNumHapticAxes(v.h);
    v.steer = (role == 1);
    if (v.feat & SDL_HAPTIC_GAIN) g_real.SDL_SetHapticGain(v.h, 100);
    if (v.feat & SDL_HAPTIC_AUTOCENTER) g_real.SDL_SetHapticAutocenter(v.h, 0);
    if (v.feat & SDL_HAPTIC_CONSTANT) {
        ffbConst(v.con, v, 0.0f, 0.0f);
        v.eCon = ffbMake(v, v.con, "constant");
        if (v.eCon < 0 && v.steer) {  // driver refuses the single steering axis: address the first axis instead
            v.steer = false;
            ffbConst(v.con, v, 0.0f, 0.0f);
            v.eCon = ffbMake(v, v.con, "constant (axis 1)");
        }
    }
    if (v.feat & SDL_HAPTIC_SPRING) { ffbCond(v.spr, v, SDL_HAPTIC_SPRING, 0.0f); v.eSpr = ffbMake(v, v.spr, "spring"); }
    if (v.feat & SDL_HAPTIC_DAMPER) { ffbCond(v.dmp, v, SDL_HAPTIC_DAMPER, 0.0f); v.eDmp = ffbMake(v, v.dmp, "damper"); }
    if (v.feat & SDL_HAPTIC_SINE) { ffbSine(v.sin, v, 0.0f, 50.0f); v.eSin = ffbMake(v, v.sin, "sine"); }
    logf("ffb: %s opened as the %s: %d axes, features 0x%x, %s, effects: spring %s, damper %s, constant %s, sine %s", name.c_str(), role == 1 ? "wheel" : "joystick",
         v.axes, (unsigned)v.feat, v.steer ? "steering axis" : "cartesian axes", v.eSpr >= 0 ? "ok" : "-", v.eDmp >= 0 ? "ok" : "-", v.eCon >= 0 ? "ok" : "-", v.eSin >= 0 ? "ok" : "-");
    return true;
}

// Sends an effect only when its value moved enough, and not more often than the given interval (USB writes are slow on some bases).
static void ffbApply(FfbDev &v, double now, float spr, float dmp, float cx, float cy, float sm, float sp) {
    if (!v.h) return;
    if (now - v.tCnd > 0.1 && (std::fabs(spr - v.lSpr) > 0.01f || std::fabs(dmp - v.lDmp) > 0.01f)) {
        v.tCnd = now;
        if (v.eSpr >= 0 && std::fabs(spr - v.lSpr) > 0.01f) { ffbCond(v.spr, v, SDL_HAPTIC_SPRING, spr); g_real.SDL_UpdateHapticEffect(v.h, v.eSpr, &v.spr); v.lSpr = spr; }
        if (v.eDmp >= 0 && std::fabs(dmp - v.lDmp) > 0.01f) { ffbCond(v.dmp, v, SDL_HAPTIC_DAMPER, dmp); g_real.SDL_UpdateHapticEffect(v.h, v.eDmp, &v.dmp); v.lDmp = dmp; }
    }
    if (v.eCon >= 0 && now - v.tCon > 0.015 && (std::fabs(cx - v.lCx) > 0.008f || std::fabs(cy - v.lCy) > 0.008f)) {
        v.tCon = now;
        ffbConst(v.con, v, cx, cy);
        g_real.SDL_UpdateHapticEffect(v.h, v.eCon, &v.con);
        v.lCx = cx; v.lCy = cy;
    }
    if (v.eSin >= 0 && now - v.tSin > 0.05 && (std::fabs(sm - v.lSm) > 0.01f || std::fabs(sp - v.lSp) > 2.0f)) {
        v.tSin = now;
        ffbSine(v.sin, v, sm, sp);
        g_real.SDL_UpdateHapticEffect(v.h, v.eSin, &v.sin);
        v.lSm = sm; v.lSp = sp;
    }
}

static DWORD WINAPI ffbThread(LPVOID) {
    FfbDev dev[2];  // [0] wheel, [1] joystick
    HANDLE tm = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS);
    if (tm) { LARGE_INTEGER due; due.QuadPart = -100000LL; SetWaitableTimer(tm, &due, 10, nullptr, nullptr, FALSE); }
    double tScan = -10.0, tPrev = 0.0, tLog = 0.0;
    std::string selW, selS, lastList;
    float yawPrev = 0.0f, yawRate = 0.0f, aSlow[3] = {0, 0, 0}, kick[2] = {0, 0}, kickDecay = 0.0f, texture = 0.0f;
    bool haveYaw = false;
    unsigned kicks = 0;
    bool wasOn = false;
    for (;;) {
        if (tm) WaitForSingleObject(tm, 100); else Sleep(10);
        if (!g_ffbOn || !g_ffbHapReady) {
            if (wasOn) { ffbClose(dev[0]); ffbClose(dev[1]); wasOn = false; logf("ffb: off"); }
            snprintf(g_ffbStatus, sizeof g_ffbStatus, "%s", g_ffbOn ? i18n::tr("val.starting", "starting...") : "Off");
            tScan = -10.0;
            continue;
        }
        wasOn = true;
        const double now = qpcSeconds();
        const std::string wSel = g_ffbWheel, sSel = g_ffbStick;
        if (now - tScan > 3.0 || wSel != selW || sSel != selS) {  // device scan: pick the wheel and joystick, (re)open when the choice changed
            tScan = now;
            selW = wSel; selS = sSel;
            int n = 0;
            SDL_HapticID *ids = g_real.SDL_GetHaptics(&n);
            std::vector<std::pair<SDL_HapticID, std::string>> found;
            for (int i = 0; ids && i < n; i++) {
                const char *nm = g_real.SDL_GetHapticNameForID(ids[i]);
                found.push_back({ids[i], nm ? nm : "Force feedback device"});
            }
            if (ids) g_real.SDL_free(ids);
            std::string list;
            for (auto &f : found) list += f.second + "\n";
            if (list != lastList) {
                lastList = list;
                { std::lock_guard<std::mutex> lk(g_ffbNameMx); g_ffbNames.clear(); for (auto &f : found) g_ffbNames.push_back(f.second); }
                logf("ffb: %d force feedback device(s) found", (int)found.size());
                for (auto &f : found) logf("  ffb device: %s%s", f.second.c_str(), ffbVirtual(f.second) ? " (virtual, not used automatically)" : (ffbStickName(f.second) ? " (joystick)" : " (wheel)"));
                FILE *lf = fopen((std::string(g_dir) + "vrprobe_ffb_devices.txt").c_str(), "wb");  // the launcher lists these
                if (lf) { fwrite(list.data(), 1, list.size(), lf); fclose(lf); }
            }
            const std::string *want[2] = {&wSel, &sSel};
            for (int r = 0; r < 2; r++) {
                int pick = -1;
                if (*want[r] == "none") pick = -1;
                else if (!want[r]->empty()) { for (int i = 0; i < (int)found.size(); i++) if (found[i].second == *want[r]) { pick = i; break; } }
                else for (int i = 0; i < (int)found.size(); i++) {
                    const std::string &nm = found[i].second;
                    if (ffbVirtual(nm) || ffbStickName(nm) != (r == 1)) continue;
                    if (r == 0 && !sSel.empty() && nm == sSel) continue;
                    if (r == 1 && !wSel.empty() && nm == wSel) continue;
                    pick = i;
                    break;
                }
                if (pick >= 0 && dev[1 - r].h && dev[1 - r].id == found[pick].first) pick = -1;  // the same device cannot be both
                if (pick < 0) { if (dev[r].h) ffbClose(dev[r]); continue; }
                if (dev[r].h && dev[r].id == found[pick].first) continue;
                if (dev[r].h) ffbClose(dev[r]);
                ffbOpen(dev[r], found[pick].first, found[pick].second, r + 1);
            }
            std::string st;
            for (int r = 0; r < 2; r++) if (dev[r].h) { if (!st.empty()) st += ", "; st += std::string(r ? i18n::tr("ffb.st_stick_prefix", "stick: ") : i18n::tr("ffb.st_wheel_prefix", "wheel: ")) + dev[r].name; }
            snprintf(g_ffbStatus, sizeof g_ffbStatus, "%s", st.empty() ? (found.empty() ? i18n::tr("ffb.st_no_ffb_dev", "no force feedback device") : i18n::tr("ffb.st_no_dev_chosen", "no device chosen")) : st.c_str());
        }
        double dt = now - tPrev;
        tPrev = now;
        if (dt <= 0.0 || dt > 0.2) dt = 0.01;
        const float fdt = (float)dt;

        SimShared sh;
        EnterCriticalSection(&g_simCs);
        sh = g_simSh;
        LeaveCriticalSection(&g_simCs);
        const bool fresh = sh.stamp > 0.0 && (now - sh.stamp) < 0.3;
        bool live = fresh && sh.inCtl && !g_panelOpen;
        // third person: the speed and attitude are the last cockpit values, held. With the option on, those driving effects fade
        // to neutral over a second while the tool effects stay live; with it off, force feedback idles as on foot.
        static float tpFade = 1.0f;
        const bool tp = live && sh.held;
        if (tp && !g_ffbTp) live = false;
        tpFade = tp ? (std::max)(0.0f, tpFade - fdt / 1.0f) : 1.0f;
        // yaw rate (deg/s), smoothed
        if (fresh) {
            if (haveYaw) {
                float dy = sh.yaw - yawPrev;
                while (dy > 180.0f) dy -= 360.0f;
                while (dy < -180.0f) dy += 360.0f;
                yawRate += (fdt / (0.12f + fdt)) * (dy / fdt - yawRate);
            }
            yawPrev = sh.yaw;
            haveYaw = true;
        } else { haveYaw = false; yawRate = 0.0f; }

        const float G = g_ffbGain * 0.01f, inv = g_ffbInvert ? -1.0f : 1.0f;
        const int veh = sh.veh;
        const bool tracked = (veh == 3 || veh == 4);  // dozer, excavator
        static const float base[] = {0.45f, 0.55f, 0.6f, 0.7f, 0.6f, 0.55f, 0.35f};
        const float b = veh >= 0 && veh < (int)(sizeof base / sizeof base[0]) ? base[veh] : 0.5f;
        const float spd = live ? sh.speed * tpFade : 0.0f, sp01 = clampf(spd / 30.0f, 0.0f, 1.0f);

        // Effect components before the per-device effect settings (v0.9.70: each device has its own g_fx row).
        float sprB, dmpB, slope[2] = {0, 0}, load[2] = {0, 0}, jolt[2] = {0, 0}, rumB = 0.0f, sp = 50.0f;
        if (live) {
            sprB = b * (tracked ? 0.8f : (0.45f + 0.55f * sp01));
            dmpB = 0.15f + 0.25f * b + (tracked ? 0.1f : 0.2f * sp01);
            // jolts: acceleration far from its slow average (bumps, hitting things)
            const float a[3] = {sh.surge, sh.sway, sh.heave};
            float jerk = 0.0f, hp[3];
            for (int i = 0; i < 3; i++) { hp[i] = a[i] - aSlow[i]; aSlow[i] += (fdt / (0.25f + fdt)) * (a[i] - aSlow[i]); jerk += hp[i] * hp[i]; }
            jerk = std::sqrt(jerk);
            if (jerk > 4.0f && kickDecay < 0.3f) {
                const float m = clampf((jerk - 4.0f) / 12.0f + 0.25f, 0.0f, 1.0f);
                const float sx = std::fabs(hp[1]) > 0.5f ? (hp[1] > 0 ? 1.0f : -1.0f) : ((kicks & 1) ? 1.0f : -1.0f);
                kick[0] = m * sx;
                kick[1] = m * (hp[0] > 0 ? -1.0f : 1.0f);
                kickDecay = 1.0f;
                kicks++;
            }
            texture += (fdt / (0.3f + fdt)) * (std::fabs(hp[2]) - texture);
            const float kd = kickDecay * kickDecay;
            kickDecay = (std::max)(0.0f, kickDecay - fdt / 0.12f);
            slope[0] = 0.6f * tpFade * std::sin(sh.roll * 0.0174533f);
            slope[1] = 0.5f * tpFade * std::sin(sh.pitch * 0.0174533f);
            load[0] = 0.3f * clampf(sh.sway / 6.0f, -1.0f, 1.0f);
            load[1] = 0.25f * clampf(sh.surge / 6.0f, -1.0f, 1.0f);
            jolt[0] = 0.7f * kick[0] * kd;
            jolt[1] = 0.6f * kick[1] * kd;
            // rumble: engine idle, tracks or road, surface texture from the vertical acceleration, excavator swing
            const float swing = (veh == 4) ? clampf(std::fabs(yawRate) / 40.0f, 0.0f, 1.0f) : 0.0f;
            rumB = clampf(0.04f + (tracked ? 0.1f : 0.06f) * clampf(spd / 15.0f, 0.0f, 1.0f) + 0.03f * texture + 0.08f * swing, 0.0f, 0.35f);
            const float hz = tracked ? clampf(10.0f + spd * 1.6f, 10.0f, 40.0f) : clampf(18.0f + spd * 0.4f, 18.0f, 45.0f);
            sp = 1000.0f / hz;
        } else {  // on foot, menu open or no data: light centring only, no pushing
            sprB = 0.15f;
            dmpB = 0.1f;
            kickDecay = 0.0f;
        }
        // test: 1 s push right, 1 s push left, 1 s rumble (with the menu open); not affected by the effect settings
        const ULONGLONG tms = g_ffbTestMs;
        bool test = false;
        float tstX = 0.0f, tstR = 0.0f;
        if (tms) {
            const ULONGLONG el = GetTickCount64() - tms;
            if (el >= 3000) { g_ffbTestMs = 0; logf("ffb: test done"); }
            else {
                static ULONGLONG logged = 0;
                if (logged != tms) { logged = tms; logf("ffb: test: 1 s push right (positive), 1 s push left, 1 s rumble"); }
                test = true;
                tstX = el < 1000 ? 0.5f : (el < 2000 ? -0.5f : 0.0f);
                tstR = el >= 2000 ? 0.4f : 0.0f;
            }
        }
        // tool contact (joystick only): the bucket / blade in the soil stiffens the stick, grinds, and thuds on first contact
        static float toolC = 0.0f, toolSlow = 0.0f, thud = 0.0f;
        {
            const bool tf = live && (now - g_toolT) < 0.25;
            const float raw = tf ? clampf(std::pow(clampf((g_toolSlots - 1.0f) / 30.0f, 0.0f, 1.0f), 0.7f), 0.0f, 1.0f) : 0.0f;
            toolC += (fdt / ((raw > toolC ? 0.03f : 0.15f) + fdt)) * (raw - toolC);
            if (toolC - toolSlow > 0.2f && thud < 0.2f) thud = 1.0f;
            toolSlow += (fdt / (0.4f + fdt)) * (toolC - toolSlow);
            thud = (std::max)(0.0f, thud - fdt / 0.15f);
            static bool inC = false;
            static float peak = 0.0f;
            static double tC0 = 0.0;
            if (!inC && toolC > 0.1f) { inC = true; peak = 0.0f; tC0 = now; }
            if (inC) peak = (std::max)(peak, (float)g_toolSlots);
            if (inC && toolC < 0.03f) { inC = false; logf("ffb: tool contact %.1f s, peak %.0f entries", now - tC0, peak); }
        }
        // bucket emptying (v0.9.69): a load held for 1.5 s (steady contact entries, the "held level") that falls to under 65 % of it for
        // 0.15 s; ends when nearly empty or when the load comes back. Not for the dozer (blade, no bucket). v0.9.68 reacted to every
        // dip while digging (67 events of 0.0 to 0.3 s).
        static float dump = 0.0f;
        {
            static float slS = 0.0f, heldLvl = 0.0f, heldT = 0.0f, lowT = 0.0f;
            static bool dumping = false;
            static double tD0 = 0.0;
            static float dPeakLvl = 0.0f;
            const bool tf = live && (now - g_toolT) < 0.25 && veh != 3;
            const float sl = tf ? (float)g_toolSlots : 0.0f;
            slS += (fdt / (0.12f + fdt)) * (sl - slS);
            if (!dumping) {
                if (slS > 5.0f && std::fabs(slS - heldLvl) < 0.35f * (heldLvl > 1.0f ? heldLvl : 1.0f)) heldT += fdt;
                else if (slS > 5.0f && slS > heldLvl) heldT = 0.0f;
                if (slS >= 0.65f * heldLvl) heldLvl += (fdt / (0.6f + fdt)) * (slS - heldLvl);
                if (slS < 2.0f && heldLvl < 3.0f) heldT = 0.0f;
                if (heldT > 1.5f && heldLvl >= 6.0f && slS < 0.65f * heldLvl) lowT += fdt; else lowT = 0.0f;
                if (lowT > 0.15f) { dumping = true; tD0 = now; dPeakLvl = heldLvl; }
            } else if (slS < 1.0f || slS > 0.9f * dPeakLvl || now - tD0 > 6.0) {
                dumping = false; heldT = 0.0f; lowT = 0.0f; heldLvl = slS;
                logf("ffb: bucket emptying %.1f s (load %.0f entries)", now - tD0, dPeakLvl);
            }
            float target = dumping ? clampf(0.5f + 0.5f * (1.0f - slS / (dPeakLvl > 1.0f ? dPeakLvl : 1.0f)), 0.0f, 1.0f) : 0.0f;
            // v0.9.72: with a "Bucket dump control" bound (Buttons tab), emptying follows that control instead of the guess above:
            // the bucket counts as loaded after real digging contact (8+ entries for half a second), and holding the dump control
            // with a loaded bucket pours for up to 2.5 s (strong at first, fading), then the bucket counts as empty.
            static bool loaded = false;
            static float digT = 0.0f, pourT = 0.0f, loadLvl = 0.0f;
            static double tP0 = 0.0;
            const bool ctlBound = g_bind[5].nb > 0 || g_bind[5].ax > 0;
            if (ctlBound) {
                if (dumping) { dumping = false; heldT = 0.0f; lowT = 0.0f; }
                const float ent = (live && (now - g_toolT) < 0.25) ? (float)g_toolSlots : 0.0f;
                if (ent >= 8.0f && !g_dumpCtl) { digT += fdt; loadLvl = (std::max)(loadLvl, ent); } else if (ent < 3.0f) digT = 0.0f;
                if (digT > 0.5f && !loaded) { loaded = true; pourT = 0.0f; }
                target = 0.0f;
                if (loaded && g_dumpCtl && live) {
                    if (pourT == 0.0f) tP0 = now;
                    pourT += fdt;
                    target = clampf(1.0f - pourT / 2.5f, 0.0f, 1.0f) * (0.55f + 0.45f * clampf(loadLvl / 40.0f, 0.0f, 1.0f));
                    if (ent > 3.0f) target = (std::max)(target, 0.5f);  // soil still sliding over the edge
                    if (pourT >= 2.5f) { loaded = false; digT = 0.0f; logf("ffb: bucket emptying %.1f s (dump control, load %.0f entries)", now - tP0, loadLvl); loadLvl = 0.0f; }
                } else if (loaded && pourT > 0.3f && !g_dumpCtl) {  // let go part way: what was poured is gone
                    logf("ffb: bucket emptying %.1f s (dump control released early, load %.0f entries)", now - tP0, loadLvl);
                    loaded = false; digT = 0.0f; loadLvl = 0.0f; pourT = 0.0f;
                } else if (!g_dumpCtl) pourT = 0.0f;
            }
            dump += (fdt / (0.08f + fdt)) * (target - dump);
        }
        const float KT = g_ffbToolPct * 0.01f;
        // ease the pushing forces and rumble in / out (no snap when entering a vehicle or closing the menu)
        static float sSl[2], sLo[2], sJo[2], sRu = 0.0f;
        const float ea = fdt / (0.06f + fdt);
        for (int k = 0; k < 2; k++) { sSl[k] += ea * (slope[k] - sSl[k]); sLo[k] += ea * (load[k] - sLo[k]); sJo[k] += ea * (jolt[k] - sJo[k]); }
        sRu += ea * (rumB - sRu);
        for (int r = 0; r < 2; r++) {
            FfbDev &v = dev[r];
            FfbDbg &dbg = g_ffbDbg[r];
            dbg.on = v.h != nullptr;
            snprintf(dbg.name, sizeof dbg.name, "%.40s", v.h ? v.name.c_str() : "");
            if (!v.h) continue;
            const int *fx = g_fx[r];
            auto F = [&](int i) { return fx[i] * 0.01f; };
            const float g = clampf(r == 1 ? g_ffbStickPct * 0.01f : G, 0.0f, 2.0f);  // each device has its own strength
            // wheel: one axis, sideways forces; joystick: X sideways, Y forward / back. A joystick base moves a short lever,
            // so the same force reads much weaker there: the joystick gets 1.8x centring, 3x pushing and 2.5x rumble (v0.9.64).
            const float kS = r == 1 ? 1.8f : 1.0f, kP = r == 1 ? 3.0f : 1.0f, kR = r == 1 ? 2.5f : 1.0f;
            float spr = F(FX_SPRING) * sprB * kS, dmp = F(FX_DAMPER) * dmpB * kS;
            float cx = inv * kP * (F(FX_SLOPE) * sSl[0] + F(FX_LOAD) * sLo[0] + F(FX_JOLT) * sJo[0]);
            float cy = r == 1 ? inv * kP * (F(FX_SLOPE) * sSl[1] + F(FX_LOAD) * sLo[1] + F(FX_JOLT) * sJo[1]) : 0.0f;
            float rum = F(FX_RUMBLE) * sRu * kR, per = sp;
            float tSpr = 0.0f, tDmp = 0.0f, tSm = 0.0f, tSp = sp, grind = 0.0f, th = 0.0f, dmpOut = 0.0f;
            if (test) { spr = F(FX_SPRING) * 0.1f; dmp = 0.0f; cx = inv * tstX; cy = 0.0f; rum = tstR; per = 50.0f; }
            else if (r == 1 && KT > 0.0f && (toolC > 0.02f || thud > 0.0f || dump > 0.02f)) {
                tSpr = KT * F(FX_TSTIFF) * 0.45f * toolC;
                tDmp = KT * F(FX_TSTIFF) * 0.4f * toolC;
                grind = KT * F(FX_TGRIND) * 0.12f * toolC;
                th = KT * F(FX_TTHUD) * 0.5f * thud * thud;
                tSm = (std::max)(grind, th);
                tSp = th > grind ? 1000.0f / 22.0f : 1000.0f / 13.0f;
                dmpOut = KT * F(FX_DUMP) * 0.35f * dump;
                if (dmpOut > tSm) { tSm = dmpOut; tSp = 1000.0f / 30.0f; }  // load pouring out: a lighter, faster rumble
            }
            if (tSm > rum) { rum = tSm; per = tSp; }
            const float oSpr = clampf((spr + tSpr) * g, 0.0f, 1.0f), oDmp = clampf((dmp + tDmp) * g, 0.0f, 1.0f);
            const float oX = clampf(cx * g, -1.0f, 1.0f), oY = clampf(cy * g, -1.0f, 1.0f), oR = clampf(rum * g, 0.0f, 1.0f);
            ffbApply(v, now, oSpr, oDmp, oX, oY, oR, per);
            dbg.spring = oSpr; dbg.damper = oDmp; dbg.x = oX; dbg.y = oY; dbg.rumble = oR; dbg.hz = 1000.0f / per;
            dbg.slope = clampf(F(FX_SLOPE) * kP * g * std::sqrt(sSl[0] * sSl[0] + (r == 1 ? sSl[1] * sSl[1] : 0.0f)), 0.0f, 1.0f);
            dbg.load = clampf(F(FX_LOAD) * kP * g * std::sqrt(sLo[0] * sLo[0] + (r == 1 ? sLo[1] * sLo[1] : 0.0f)), 0.0f, 1.0f);
            dbg.jolt = clampf(F(FX_JOLT) * kP * g * std::sqrt(sJo[0] * sJo[0] + (r == 1 ? sJo[1] * sJo[1] : 0.0f)), 0.0f, 1.0f);
            dbg.tool = r == 1 ? toolC : 0.0f; dbg.grind = clampf(grind * g, 0.0f, 1.0f); dbg.thud = clampf(th * g, 0.0f, 1.0f); dbg.dump = clampf(dmpOut * g, 0.0f, 1.0f);
            dbg.entries = r == 1 ? (float)g_toolSlots : 0.0f;
            dbg.live = live; dbg.test = test; dbg.tp = tp;
        }
        if (live && now - tLog > 10.0 && (dev[0].h || dev[1].h)) {
            tLog = now;
            for (int r = 0; r < 2; r++)
                if (dev[r].h)
                    logf("ffb %s: spring %.2f damper %.2f push %+.2f / %+.2f rumble %.2f @ %.0f Hz | tool %.2f (%.0f entries) | speed %.1f km/h, yaw rate %.0f deg/s, jolts so far %u",
                         r ? "joystick" : "wheel", g_ffbDbg[r].spring, g_ffbDbg[r].damper, g_ffbDbg[r].x, g_ffbDbg[r].y, g_ffbDbg[r].rumble, g_ffbDbg[r].hz, g_ffbDbg[r].tool,
                         g_ffbDbg[r].entries, spd, yawRate, kicks);
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// OpenXR frame flow (no lock held while these run; xrWaitFrame blocks)
// ---------------------------------------------------------------------------
// Head-coupled camera controller. Runs once per frame (lock held), after the headset pose is known.
// Debug trace for the head-coupling error: one CSV line per frame while the head is near or beyond the dead zone (and for ~1.5 s after).
// Cumulative columns compare what was injected (model) with the rotation the game really applied, so lag and gain error can be told apart.
static void coupleTrace(float hy, float hp, const float tgt[2], const float pxo[2], const float Ib[2], const float dobs[2], const float real[2]) {
    static FILE *f = nullptr;
    static int quiet = 1000;
    static unsigned lines = 0;
    static double cum[3][2];  // observed, injected (model), real-mouse model rotation since the segment started (rad)
    static bool inSeg = false;
    const float dz = g_cplDead * (float)(kPi / 180.0);
    const bool act = std::fabs(hy) > dz - 0.09f || std::fabs(hp) > dz - 0.09f || std::fabs(g_cplI[0]) > 0.002f || std::fabs(g_cplI[1]) > 0.002f;
    if (act || (g_inVeh && g_lockUse)) quiet = 0; else if (quiet < 1000) quiet++;  // v0.9.76: always while the cab lock runs
    if (quiet > 90) { if (inSeg && f) { fprintf(f, "# end of segment\n"); fflush(f); } inSeg = false; return; }
    if (lines > 40000 || !g_diag) return;
    if (!f) {
        char path[MAX_PATH + 40];
        snprintf(path, sizeof path, "%svrprobe_couple_trace.csv", g_dir);
        f = fopen(path, "w");
        if (!f) { lines = 99999; return; }
        fprintf(f, "frame,mode,fp,head_yaw_deg,head_pitch_deg,target_yaw_deg,target_pitch_deg,inj_px_x,inj_px_y,I_before_yaw_deg,I_before_pitch_deg,I_after_yaw_deg,I_after_pitch_deg,"
                   "obs_yaw_deg,obs_pitch_deg,real_px_x,real_px_y,k_yaw,k_pitch,cum_obs_yaw_deg,cum_inj_yaw_deg,cum_real_yaw_deg,cum_obs_pitch_deg,cum_inj_pitch_deg,cum_real_pitch_deg,game_heading_deg,game_elev_deg,game_roll_deg,base_heading_deg,base_elev_deg,base_roll_deg,cam_x,cam_y,cam_z,nblk,"
                   "b0_f5,b0_f27,b0_head,b0_elev,b1_f5,b1_f27,b1_head,b1_elev,b2_f5,b2_f27,b2_head,b2_elev,b3_f5,b3_f27,b3_head,b3_elev,lock_use,lock_ang_deg,lock_dx,lock_dy,lock_dz,ref_tx,ref_ty,ref_tz,tp_body_n,tp_body_dist,cab_meas_head,cab_meas_elev,cab_pred_head,cab_pred_elev,cab_parts,view_head,view_elev,rot_lock,cam_off_learnt_deg,eye_off_learnt_m,eye_spot_x,eye_spot_y,eye_spot_z,veh,eye_base_x,eye_base_y,eye_base_z,pivot_r,cab_measured_w,eye_measured_w,step_pred\n");
        logf("couple: writing debug trace to %s", path);
    }
    if (!inSeg) { inSeg = true; memset(cum, 0, sizeof cum); fprintf(f, "# new segment at frame %llu\n", (unsigned long long)g_frame); }
    const float kk[2] = {curK(0), curK(1)};
    for (int a = 0; a < 2; a++) {
        cum[0][a] += dobs[a];
        cum[1][a] += kk[a] * pxo[a];
        cum[2][a] += kk[a] * real[a];
    }
    const float d = 57.29578f;
    // Camera orientation of the game (with the injected rotation) and of the base (injection removed, what the headset view is built from).
    // With a perfect compensation the base values stay constant while the vehicle stands still, whatever the head does; roll is included.
    auto orient = [](const float *R, float out[3]) {
        const float fx = -R[6], fy = -R[7], fz = -R[8];
        out[0] = std::atan2(fx, -fz) * 57.29578f;
        out[1] = std::asin(clampf(fy, -1.0f, 1.0f)) * 57.29578f;
        out[2] = std::atan2(-R[1], R[4]) * 57.29578f;
    };
    char blkText[400];
    blkText[0] = 0;
    for (int i = 0; i < 4; i++) {
        char one[100];
        if (i < g_blkNPrev) snprintf(one, sizeof one, "%s%.4f,%.2f,%.2f,%.2f", i ? "," : "", g_blkPrev[i].f5, g_blkPrev[i].f27, g_blkPrev[i].head, g_blkPrev[i].elev);
        else snprintf(one, sizeof one, "%s,,,", i ? "," : "");
        strncat(blkText, one, sizeof blkText - strlen(blkText) - 1);
    }
    float og[3], ob[3];
    orient(g_cplVg, og);
    orient(g_simVg, ob);
    float cm[3], cp[3], vf[3], tm[9];
    m3tr(g_refPrev.R, tm); orient(tm, cm);
    m3tr(g_refPred.R, tm); orient(tm, cp);
    orient(g_viewVg, vf);
    fprintf(f, "%llu,%d,%d,%.3f,%.3f,%.3f,%.3f,%.2f,%.2f,%.3f,%.3f,%.3f,%.3f,%.4f,%.4f,%.1f,%.1f,%.6f,%.6f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%s,%.0f,%.3f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%d,%.2f,%.3f,%.3f,%.3f,%.3f,%d,%.3f,%.3f,%d,%.2f,%.3f,%.3f,%.3f,%.3f,%d,%.4f,%.4f,%.4f,%.3f,%.2f,%.2f,%.0f\n",
            (unsigned long long)g_frame, g_cplMode, g_fpAct ? 1 : 0, hy * d, hp * d, tgt[0] * d, tgt[1] * d, pxo[0], pxo[1], Ib[0] * d, Ib[1] * d, g_cplI[0] * d, g_cplI[1] * d,
            dobs[0] * d, dobs[1] * d, real[0], real[1], kk[0], kk[1], cum[0][0] * d, cum[1][0] * d, cum[2][0] * d, cum[0][1] * d, cum[1][1] * d, cum[2][1] * d,
            og[0], og[1], og[2], ob[0], ob[1], ob[2], g_fpCam[0], g_fpCam[1], g_fpCam[2], g_blkNPrev, blkText,
            g_lockDbg[0], g_lockDbg[1], g_lockDbg[2], g_lockDbg[3], g_lockDbg[4], g_refPrev.t[0], g_refPrev.t[1], g_refPrev.t[2], g_tpBodyN, g_tpBodyDist,
            cm[0], cm[1], cp[0], cp[1], g_cabCnt, vf[0], vf[1], g_rotLockOn ? 1 : 0, g_lockDbgQ, g_lockDbgO, g_lockO[0], g_lockO[1], g_lockO[2], vehEffective(), g_eyeBase[0], g_eyeBase[1], g_eyeBase[2], g_pivR, g_lockDbgW, g_lockDbgP, g_lockDbgT);
    lines++;
    if ((lines & 15) == 0) fflush(f);
}

static void simUpdate();
static void coupleStep() {
    {   // mouse smoothing: release a share of the collected mouse counts each frame (fractions carry over, nothing is lost)
        static LARGE_INTEGER qf = {}, qp = {};
        LARGE_INTEGER qn;
        if (!qf.QuadPart) QueryPerformanceFrequency(&qf);
        QueryPerformanceCounter(&qn);
        const float dt = qp.QuadPart ? (float)((double)(qn.QuadPart - qp.QuadPart) / (double)qf.QuadPart) : 0.011f;
        qp = qn;
        const float tau = (float)g_msSmoothMs * 0.001f;
        const float f = (tau <= 0.0f || dt <= 0.0f) ? 1.0f : 1.0f - std::exp(-std::fmin(dt, 0.1f) / tau);
        if (g_fpAct) g_fpOverS += (g_fpOver - g_fpOverS) * (1.0f - std::exp(-std::fmin(dt, 0.1f) / 0.05f));  // first-person extra pitch: ease towards the latest estimate (50 ms)
        else g_fpOverS = 0.0f;
        for (int a = 0; a < 2; a++) {
            float o = g_msAcc[a] * f;
            if (f >= 1.0f || std::fabs(g_msAcc[a] - o) < 0.05f) o = g_msAcc[a];  // flush the last crumbs
            g_msAcc[a] -= o;
            g_msOut[a] += o;
        }
    }
    fpCommit();
    simUpdate();
    const float *Q = g_xe[0].Q;
    const float headYaw = std::atan2(-Q[2], Q[8]), headPitch = std::asin(clampf(-Q[5], -1.0f, 1.0f));
    float dobs[2] = {0, 0};
    if (g_cplNew) {
        if (g_cplHavePrev) {  // how far the game camera turned since the last step: yaw about the world up axis, and change of elevation
            const float *R = g_cplVgPrev, *Bk = g_cplVgPrev + 6;
            const float fo[3] = {-Bk[0], -Bk[1], -Bk[2]}, fn[3] = {-g_cplVg[6], -g_cplVg[7], -g_cplVg[8]};
            const float hl = std::sqrt(fo[0] * fo[0] + fo[2] * fo[2]), hn = std::sqrt(fn[0] * fn[0] + fn[2] * fn[2]);
            if (hl > 0.2f && hn > 0.2f) {
                const float crs = fo[2] * fn[0] - fo[0] * fn[2], dot = fo[0] * fn[0] + fo[2] * fn[2];
                const float sgn = (R[0] * fo[2] - R[2] * fo[0]) >= 0.0f ? 1.0f : -1.0f;
                dobs[0] = std::atan2(crs, dot) * sgn;
            }
            dobs[1] = std::asin(clampf(fn[1], -1.0f, 1.0f)) - std::asin(clampf(fo[1], -1.0f, 1.0f));
        }
        memcpy(g_cplVgPrev, g_cplVg, sizeof g_cplVg);
        g_cplHavePrev = true;
        g_cplNew = false;
    }
    const float real[2] = {g_cplRealPx[0], g_cplRealPx[1]};
    g_cplRealPx[0] = g_cplRealPx[1] = 0;
    if (std::fabs(real[0]) + std::fabs(real[1]) > 0.5f) g_realRecent = 30; else if (g_realRecent > 0) g_realRecent--;
    if (g_kRescale > 0) g_kRescale--;
    {
        static int lastJ = 0;
        if ((g_frame % 600) == 0 && g_camJumpN != lastJ) { logf("cab lock: game camera jumped against the cab in %d frames so far (measured cab pose used there)", g_camJumpN); lastJ = g_camJumpN; }
        static int lastRL = -1;
        if ((int)g_rotLockOn != lastRL) { lastRL = (int)g_rotLockOn; logf("cab rotation lock: %s (frame %llu)", g_rotLockOn ? "ACTIVE, view rotation from the cab part" : "not acting, view rotation from the game camera", (unsigned long long)g_frame); }
    }
    {   // menu open: leave the mouse alone (injected motion would push the menu cursor around). The camera keeps its rotation, the view stays correct.
        static bool wasMenu = false;
        const bool menu = menuCursorNow();
        if (menu != wasMenu) { wasMenu = menu; logf("couple: %s", menu ? "menu open, head coupling paused" : "menu closed, head coupling resumed"); }
        if (menu) {
            g_cplPend[0] = g_cplPend[1] = 0;
            g_cplInjPrev[0] = g_cplInjPrev[1] = 0;
            g_blkPx[0] = g_blkPx[1] = g_blkObs[0] = g_blkObs[1] = 0;
            g_blkN = 0;
            if (g_cplCal >= 0) g_cplCal = -1;
            return;
        }
    }
    // Head coupling only where the game camera is rigidly tied to what the player looks from: first person and the vehicle / cab cameras.
    // The on-foot chase camera orbits the character, so injected rotation would slide the view there.
    // v1.0.14: with the camera hook on, nothing is injected, and a turn injected before is wound back.
    const bool allowed = !gamecam::directControl();  // first person, cab, vehicle chase and on-foot third person (the camera swing is compensated in patchCameraBlockXR)
    const bool want = allowed && (g_couple || g_fpAct || g_cplRecal);
    if (g_couple && g_cplCal < 0 && g_kY != 0.0f) {
        g_cplObsSum[0] += dobs[0] - curK(0) * real[0];
        g_cplObsSum[1] += dobs[1] - curK(1) * real[1];
    } else g_cplObsSum[0] = g_cplObsSum[1] = 0;
    static int lastMode = -1, lastVeh = -1, stable = 0;
    if (g_cplMode != lastMode || (int)g_inVeh != lastVeh) { lastMode = g_cplMode; lastVeh = (int)g_inVeh; stable = 0; } else if (stable < 100000) stable++;
    if (!(want && allowed) && g_cplCal >= 0) g_cplCal = -1;
    if (g_cplCal >= 0 && stable < 5) g_cplCal = -1;  // the camera changed under us: start over later
    if (want && allowed && (g_kY == 0.0f || g_kP == 0.0f) && g_cplCal < 0 && g_frame >= g_cplNextCal && stable >= 150) {
        g_cplCal = 0;
        g_cplSumObs[0] = g_cplSumObs[1] = g_cplSumPx[0] = g_cplSumPx[1] = 0;
        g_cplSumReal[0] = g_cplSumReal[1] = 0;
        logf("couple: calibrating mouse sensitivity (the view will wobble for a moment, keep the mouse still)");
    }
    if (g_cplCal >= 0) {
        float px = (g_cplCal < 10) ? 8.0f : 0.0f;  // small pulse (~11 deg): stays clear of the game's pitch limit
        g_cplPend[0] += px;
        g_cplPend[1] += px;
        for (int a = 0; a < 2; a++) {
            g_cplSumPx[a] += px + real[a];
            g_cplSumReal[a] += real[a];
            g_cplSumObs[a] += dobs[a];
        }
        if (++g_cplCal >= 45) {
            g_cplCal = -1;
            if (std::fabs(g_cplSumReal[0]) > 15.0 || std::fabs(g_cplSumReal[1]) > 15.0) {  // the mouse moved: retry soon
                logf("couple: calibration discarded (mouse moved %.0f / %.0f px), retrying", g_cplSumReal[0], g_cplSumReal[1]);
                g_cplNextCal = g_frame + 120;
                return;
            }
            if (std::fabs(g_cplSumPx[0]) < 40 || std::fabs(g_cplSumPx[1]) < 40) return;
            const float ky = (float)(g_cplSumObs[0] / g_cplSumPx[0]);
            float kp = (float)(g_cplSumObs[1] / g_cplSumPx[1]);
            logf("couple: calibration (camera mode %d) yaw %.6f rad/px pitch %.6f rad/px (observed %.4f / %.4f rad for %.0f / %.0f px)", g_cplMode, ky,
                 kp, g_cplSumObs[0], g_cplSumObs[1], g_cplSumPx[0], g_cplSumPx[1]);
            g_cplRecal = false;
            if (std::fabs(ky) < 8e-4f || std::fabs(ky) > 8e-3f) {
                logf("couple: implausible or no response from the game (menu, paused, camera limit?) -> trying again in about 10 s");
                g_cplNextCal = g_frame + 600;
                return;
            }
            // Yaw and pitch sensitivity are equal in this game (opposite sign); a pitch that disagrees was cut short by the pitch limit.
            const float rat = std::fabs(kp) / std::fabs(ky);
            if (!(rat > 0.7f && rat < 1.4f)) {
                logf("couple: pitch sensitivity disagrees with yaw (ratio %.2f, pitch limit?) -> using the yaw value", rat);
                kp = (kp > 0.0f ? 1.0f : -1.0f) * std::fabs(ky);
                if (std::fabs(kp) < 1e-9f) kp = -std::fabs(ky);
            }
            g_kY = ky;
            g_kP = kp;
            memset(g_modeK, 0, sizeof g_modeK);
            g_modeK[g_cplMode][0] = ky;
            g_modeK[g_cplMode][1] = kp;
            g_cplI[0] = ky * (float)g_cplSumPx[0];
            g_cplI[1] = kp * (float)g_cplSumPx[1];
            histFill(g_cplHist[0], g_cplI[0]);
            histFill(g_cplHist[1], g_cplI[1]);
            g_fpOver = 0.0f;
            saveSettings();
        }
        return;
    }
    if (g_kY == 0.0f || g_kP == 0.0f) return;
    if (!allowed && std::fabs(g_cplI[0]) < 0.003f && std::fabs(g_cplI[1]) < 0.003f) {  // camera hook: nothing to inject, the trace still records the game camera and the cab lock
        const float none[2] = {0, 0};
        coupleTrace(headYaw, headPitch, none, none, g_cplI, dobs, real);
    }
    if (!want && std::fabs(g_cplI[0]) < 0.003f && std::fabs(g_cplI[1]) < 0.003f) { g_cplI[0] = g_cplI[1] = 0; g_fpOver = 0.0f; return; }
    if (!g_fpAct) g_fpOver = 0.0f;

    // Adaptive sensitivity: the game's mouse-to-rotation gain differs per camera mode. Regress the observed rotation against the mouse
    // pixels delivered (injected + real) over blocks of 3 frames (absorbs the event/camera latency); blocks where the game clearly
    // did not follow (a pitch limit) are not used for the gain, and feed the first-person pitch overflow instead.
    {
        const int m = g_cplMode;
        const float pxRaw[2] = {g_cplInjPrev[0] + real[0], g_cplInjPrev[1] + real[1]};
        histPush(g_pxHist[0], pxRaw[0]);
        histPush(g_pxHist[1], pxRaw[1]);
        // pxRaw already carries last frame's injection, so the game shows it (delay - 1) frames after that
        const float pxIn[2] = {histAt(g_pxHist[0], g_cplLag - 1.0f), histAt(g_pxHist[1], g_cplLag - 1.0f)};
        g_cplInjPrev[0] = g_cplInjPrev[1] = 0;
        for (int a = 0; a < 2; a++) { g_blkPx[a] += pxIn[a]; g_blkObs[a] += dobs[a]; }
        // in the cockpit the observed camera rotation includes the vehicle's own turn: learn only while the cab is not turning
        const bool cabLocked = m == 2 && g_lockUse;
        if (cabLocked && g_cabDR > 0.0006f) g_blkVeh = true;
        if (++g_blkN >= 3) {
            const bool skipBlk = g_blkVeh;
            g_blkVeh = false;
            for (int a = 0; a < 2; a++) {
                const float kk = curK(a), e = kk * g_blkPx[a];
                if (!skipBlk && std::fabs(e) > 0.004f) {
                    const float ratio = g_blkObs[a] / e;
                    if (ratio > 0.4f && ratio < 2.5f) {
                        g_modeSxy[m][a] += (double)g_blkObs[a] * g_blkPx[a];
                        g_modeSxx[m][a] += (double)g_blkPx[a] * g_blkPx[a];
                    } else if (a == 1 && g_fpAct && ratio > -0.5f && ratio <= 0.4f)
                        g_fpOver = clampf(g_fpOver + (e - g_blkObs[a]), -1.2f, 1.2f);
                }
            }
            g_blkPx[0] = g_blkPx[1] = g_blkObs[0] = g_blkObs[1] = 0;
            g_blkN = 0;
            if (++g_modeBlk[m] >= 40) {
                for (int a = 0; a < 2; a++) {
                    if (g_modeSxx[m][a] > 3000.0) {
                        const float kk = curK(a), kn = (float)(g_modeSxy[m][a] / g_modeSxx[m][a]);
                        if (kn * kk > 0.0f && std::fabs(kn / kk) > 0.5f && std::fabs(kn / kk) < 2.0f) {
                            float knew = kk + 0.5f * (kn - kk);
                            if (a == 1) { const float lo = 0.85f * std::fabs(g_kY), hi = 1.15f * std::fabs(g_kY), mag = clampf(std::fabs(knew), lo, hi); knew = knew < 0 ? -mag : mag; }
                            if (std::fabs(knew - kk) > 0.02f * std::fabs(kk))
                                logf("couple: sensitivity (mode %d, %s) %.6f -> %.6f rad/px", m, a ? "pitch" : "yaw", kk, knew);
                            // Rescaling the turn already applied makes that estimate jump (3-6 deg with the head turned), and with the cab lock
                            // the view follows the estimate's change from frame to frame: the cabin jumped. With the lock, only new turns use the new value.
                            if (!cabLocked) {
                                g_cplI[a] *= knew / kk;
                                histScale(g_cplHist[a], knew / kk);
                                if (std::fabs(g_cplI[a] * (1.0f - kk / knew)) > 0.002f) g_kRescale = 8;
                            }
                            g_modeK[m][a] = knew;
                        }
                    }
                    g_modeSxy[m][a] = g_modeSxx[m][a] = 0;
                }
                g_modeBlk[m] = 0;
            }
        }
    }
    const float Ibefore[2] = {g_cplI[0], g_cplI[1]};
    float tgtT[2] = {0, 0}, pxT[2] = {0, 0};
    if (g_couple || std::fabs(g_cplI[0]) >= 0.003f || std::fabs(g_cplI[1]) >= 0.003f) {
        const float dz = g_cplDead * (float)(kPi / 180.0);
        auto zone = [dz](float h) { return h > dz ? h - dz : (h < -dz ? h + dz : 0.0f); };
        const bool act = g_couple && allowed;
        // the game stops the cockpit camera at ~91 deg; asking for more makes the turn estimate run ahead of the game
        const float yawLim = g_cplMode == 2 ? 1.536f : 10.0f;
        // Pitch: first person on foot always follows the head. The game culls the ground and water against its own camera, so with
        // "horizontal only" a game camera tilted up (stick / mouse) while the head looked down left most of the view culled.
        // The view removes the injected pitch again (g_cplIa), and the game's pitch limit is covered by the first-person overflow.
        const bool pitchOn = act && (g_fpAct || (g_cplAxes == 0 && g_cplMode != 0));  // on-foot third person: horizontal only
        const float target[2] = {act ? clampf(zone(headYaw), -yawLim, yawLim) : 0.0f, pitchOn ? zone(headPitch) : 0.0f};
        for (int a = 0; a < 2; a++) {
            const float k = curK(a);
            const float px = clampf(0.5f * (target[a] - g_cplI[a]) / k, -300.0f, 300.0f);
            g_cplPend[a] += px;
            g_cplI[a] += k * px;
            g_cplInjPrev[a] = px;
            tgtT[a] = target[a];
            pxT[a] = px;
        }
    } else g_cplI[0] = g_cplI[1] = 0;
    if ((g_couple && allowed) || g_fpAct) coupleTrace(headYaw, headPitch, tgtT, pxT, Ibefore, dobs, real);
    if (((g_couple && allowed) || g_fpAct) && (g_frame % 120) == 0)
        logf("couple: mode %d k=%.5f/%.5f head yaw %.1f pitch %.1f deg, injected rotation %.1f / %.1f deg, game cam pos (%.2f %.2f %.2f), fp pitch overflow %.1f deg",
             g_cplMode, curK(0), curK(1), headYaw * 57.2958f, headPitch * 57.2958f, g_cplI[0] * 57.2958f, g_cplI[1] * 57.2958f, g_fpCam[0], g_fpCam[1],
             g_fpCam[2], g_fpOver * 57.2958f);
}

static void updateGaze();
static void updateXrEyeData() {
    const vrxr::Eye &e0 = vrxr::eye(0), &e1 = vrxr::eye(1);
    Lock l;
    if (g_recenter || !g_haveRef) {
        const float d = e0.q[0] * e1.q[0] + e0.q[1] * e1.q[1] + e0.q[2] * e1.q[2] + e0.q[3] * e1.q[3];
        for (int k = 0; k < 4; k++) g_qref[k] = e0.q[k] + (d >= 0 ? e1.q[k] : -e1.q[k]);
        quatNormalize(g_qref);
        for (int k = 0; k < 3; k++) g_pref[k] = 0.5f * (e0.p[k] + e1.p[k]);
        g_haveRef = true;
        g_recenter = false;
        logf("xr: recentered (head at %.2f %.2f %.2f)", g_pref[0], g_pref[1], g_pref[2]);
    }
    const float qc[4] = {-g_qref[0], -g_qref[1], -g_qref[2], g_qref[3]};
    float Rc[9];
    quatToMat(qc, Rc);
    for (int i = 0; i < 2; i++) {
        const vrxr::Eye &e = vrxr::eye(i);
        float qd[4];
        quatMul(qc, e.q, qd);
        quatToMat(qd, g_xe[i].Q);
        const float rel[3] = {e.p[0] - g_pref[0], e.p[1] - g_pref[1], e.p[2] - g_pref[2]};
        for (int r = 0; r < 3; r++)
            g_xe[i].ev[r] = (Rc[r * 3 + 0] * rel[0] + Rc[r * 3 + 1] * rel[1] + Rc[r * 3 + 2] * rel[2]) * g_xrScale;
        {
            static float lastFov[2][4] = {};
            const float cur[4] = {e.tanL, e.tanR, e.tanU, e.tanD};
            bool ch = false;
            for (int k = 0; k < 4; k++) if (std::fabs(cur[k] - lastFov[i][k]) > 0.002f) ch = true;
            if (ch) {
                memcpy(lastFov[i], cur, sizeof cur);
                logf("headset FOV eye %d: left %.1f right %.1f up %.1f down %.1f deg (horizontal %.1f, vertical %.1f)", i, std::atan(-e.tanL) * 57.29578f, std::atan(e.tanR) * 57.29578f,
                     std::atan(e.tanU) * 57.29578f, std::atan(-e.tanD) * 57.29578f, (std::atan(-e.tanL) + std::atan(e.tanR)) * 57.29578f, (std::atan(e.tanU) + std::atan(-e.tanD)) * 57.29578f);
            }
        }
        g_xe[i].tanH = std::fmax(std::fabs(e.tanL), std::fabs(e.tanR));
        g_xe[i].tanV = std::fmax(std::fabs(e.tanU), std::fabs(e.tanD));
        if (!(g_xe[i].tanH > 0.1f)) g_xe[i].tanH = 1.0f;
        if (!(g_xe[i].tanV > 0.1f)) g_xe[i].tanV = 1.0f;
        g_xe[i].tL = e.tanL; g_xe[i].tR = e.tanR; g_xe[i].tU = e.tanU; g_xe[i].tD = e.tanD;
        if (!(g_xe[i].tR - g_xe[i].tL > 0.2f) || !(g_xe[i].tU - g_xe[i].tD > 0.2f)) {  // unusable values: fall back to the symmetric frustum
            g_xe[i].tL = -g_xe[i].tanH; g_xe[i].tR = g_xe[i].tanH; g_xe[i].tU = g_xe[i].tanV; g_xe[i].tD = -g_xe[i].tanV;
        }
    }
    {   // eye geometry for diagnosing double vision: separation, cant (angle between the eyes' view directions), per-eye pose
        static float lastIpd = -1.0f, lastCant = -1.0f;
        static unsigned n = 0;
        const float dx = e1.p[0] - e0.p[0], dy = e1.p[1] - e0.p[1], dz = e1.p[2] - e0.p[2];
        const float ipd = std::sqrt(dx * dx + dy * dy + dz * dz) * 1000.0f;
        float dd = std::fabs(e0.q[0] * e1.q[0] + e0.q[1] * e1.q[1] + e0.q[2] * e1.q[2] + e0.q[3] * e1.q[3]);
        if (dd > 1.0f) dd = 1.0f;
        const float cant = 2.0f * std::acos(dd) * 57.29578f;  // total rotation between the two eye orientations
        // each eye's forward vector (-z of its pose) -> yaw / pitch in degrees in the OpenXR LOCAL frame
        float yaw[2], pit[2];
        for (int i = 0; i < 2; i++) {
            const vrxr::Eye &e = vrxr::eye(i);
            const float x = -2.0f * (e.q[0] * e.q[2] + e.q[3] * e.q[1]), y = -2.0f * (e.q[1] * e.q[2] - e.q[3] * e.q[0]),
                        z = -(1.0f - 2.0f * (e.q[0] * e.q[0] + e.q[1] * e.q[1]));
            yaw[i] = std::atan2(x, -z) * 57.29578f;
            pit[i] = std::atan2(y, std::sqrt(x * x + z * z)) * 57.29578f;
        }
        if (n == 0 || std::fabs(ipd - lastIpd) > 0.5f || std::fabs(cant - lastCant) > 0.3f || (n % 1800) == 0) {
            logf("eyes: separation %.1f mm, angle between the eyes %.2f deg | left pos %.3f %.3f %.3f yaw %+.2f pitch %+.2f | right pos %.3f %.3f %.3f yaw %+.2f pitch %+.2f | game IPD preview %.1f mm, world scale %.2f",
                 ipd, cant, e0.p[0], e0.p[1], e0.p[2], yaw[0], pit[0], e1.p[0], e1.p[1], e1.p[2], yaw[1], pit[1], g_ipd * 1000.0f, g_xrScale);
            lastIpd = ipd;
            lastCant = cant;
        }
        n++;
    }
    updateGaze();
    labFrame();
    coupleStep();
    memset(g_lockDbg, 0, sizeof g_lockDbg);  // the trace above shows last frame's values; this frame's are filled in by the camera patch
    for (int a = 0; a < 2; a++) {  // rotation as applied by the game at this frame's camera block (it lags the injection by ~2 frames)
        histPush(g_cplHist[a], g_cplI[a]);
        g_cplIa[a] = histAt(g_cplHist[a], g_cplLag);
    }
}

static void clockFrame();
static void xrFrameStart() {
    g_xrFrameValid = vrxr::beginFrame();
    clockFrame();
    if (g_xrFrameValid) updateXrEyeData();
    controllersStep();
}

static void placeInHeadFrame(float x, float y, float z, float out[3]) {  // recentered head frame -> OpenXR LOCAL
    float R[9];
    quatToMat(g_qref, R);
    for (int i = 0; i < 3; i++) out[i] = g_pref[i] + R[3 * i] * x + R[3 * i + 1] * y + R[3 * i + 2] * z;
}

// ---------------------------------------------------------------------------------------------------------------------------
// v0.10.0: the music player in the cab. A world point P is drawn by the game for eye e at view-space Ve * (P - camera - off[e]);
// the game's view axes are OpenXR's (x right, y up, -z ahead) and one game unit is 1 / world scale metres, so the same point in
// the headset's space is eyeP + rot(eyeQ) * that / scale. Cab points are kept relative to the game camera (cab part offset + cab
// rotation, both measured by the cockpit lock), so they need no world position and do not lag while the vehicle drives.
// ---------------------------------------------------------------------------------------------------------------------------
static int musViewEye() {  // the eye whose view was built most recently (this or the last frame)
    int best = -1;
    for (int e = 0; e < 2; e++)
        if (g_vwFrame[e] != ~0ull && g_frame - g_vwFrame[e] <= 2 && (best < 0 || g_vwFrame[e] > g_vwFrame[best])) best = e;
    return best;
}
static bool musCabOk() { return g_inVeh && g_refTrkOk && g_refLost <= 8 && !g_flat; }
static int musCabSlot() {  // which saved spot: the vehicle chosen by hand or detected; "other" once detection had 4 s
    if (!g_inVeh) return -1;
    const int v = g_vehSel > 0 ? g_vehSel - 1 : g_vehDet;
    if (v >= 0 && v < kVehN) return v;
    if (g_vehEnterT && GetTickCount64() - g_vehEnterT > 4000) return kVehN;
    return -1;
}
// The cab for the frame being rendered: this frame's part rows, else the cockpit lock's prediction, else the last measurement
// (v0.10.0 always used the last measurement: one frame old, and the game camera swings about its pivot as the head turns, so the
// card shook against the cab).
static void musCab(float R[9], float G[3]) {
    if (g_cabNowF != ~0ull && g_frame - g_cabNowF <= 1) { memcpy(R, g_cabNowR, 36); memcpy(G, g_cabNowG, 12); }
    else { memcpy(R, g_refTrk.R, 36); memcpy(G, g_refTrk.t, 12); }
}
static void camRelToXr(int e, const float Pr[3], float X[3]) {  // camera-relative world point -> headset LOCAL
    float d[3], v[3], Rq[9];
    for (int i = 0; i < 3; i++) d[i] = Pr[i] - g_vwOff[e][i];
    for (int i = 0; i < 3; i++) v[i] = (g_vwVe[e][i * 3] * d[0] + g_vwVe[e][i * 3 + 1] * d[1] + g_vwVe[e][i * 3 + 2] * d[2]) / g_xrScale;
    quatToMat(g_vwEyeQ[e], Rq);
    for (int i = 0; i < 3; i++) X[i] = g_vwEyeP[e][i] + Rq[i * 3] * v[0] + Rq[i * 3 + 1] * v[1] + Rq[i * 3 + 2] * v[2];
}
static void xrToCamRel(int e, const float X[3], float Pr[3]) {  // headset LOCAL -> camera-relative world point
    float d[3], v[3], Rq[9];
    quatToMat(g_vwEyeQ[e], Rq);
    for (int i = 0; i < 3; i++) d[i] = X[i] - g_vwEyeP[e][i];
    for (int i = 0; i < 3; i++) v[i] = (Rq[i] * d[0] + Rq[3 + i] * d[1] + Rq[6 + i] * d[2]) * g_xrScale;
    for (int i = 0; i < 3; i++) Pr[i] = g_vwOff[e][i] + g_vwVe[e][i] * v[0] + g_vwVe[e][3 + i] * v[1] + g_vwVe[e][6 + i] * v[2];
}
static void worldRotToXr(int e, const float Rw[9], float Rx[9]) {  // Rx = rot(eyeQ) * Ve * Rw
    float Rq[9], t[9];
    quatToMat(g_vwEyeQ[e], Rq);
    m3mul(g_vwVe[e], Rw, t);
    m3mul(Rq, t, Rx);
}
static void xrRotToWorld(int e, const float Rx[9], float Rw[9]) {  // Rw = Ve^T * rot(eyeQ)^T * Rx
    float Rq[9], Rqt[9], Vt[9], t[9];
    quatToMat(g_vwEyeQ[e], Rq);
    m3tr(Rq, Rqt);
    m3tr(g_vwVe[e], Vt);
    m3mul(Rqt, Rx, t);
    m3mul(Vt, t, Rw);
}
// v0.10.2: the cab's own parts near the camera (rows turned with the cab, within 2 m), as positions in the cab's axes from the
// game camera. A cab model always has the same parts in the same places, so this list recognises it.
static void musCabPoints(const float Rc[9], std::vector<float> &out) {
    out.clear();
    struct P { float d, p[3]; };
    std::vector<P> v;
    for (int b = 0; b < g_pbN; b++) {
        const PartBuf &pb = g_pb[b];
        if (pb.frame + 1 < g_frame) continue;
        const size_t n = pb.rows.size() / 24;
        for (size_t i = 0; i < n; i++) {
            const float *r = &pb.rows[i * 24];
            const float d = std::sqrt(r[3] * r[3] + r[7] * r[7] + r[11] * r[11]);
            if (d > 2.0f) continue;
            float l[3], Rr[9];
            for (int j = 0; j < 3; j++) l[j] = std::sqrt(r[j] * r[j] + r[4 + j] * r[4 + j] + r[8 + j] * r[8 + j]);
            if (l[0] < 0.05f || l[1] < 0.05f || l[2] < 0.05f) continue;  // unused row
            for (int i2 = 0; i2 < 3; i2++) for (int j = 0; j < 3; j++) Rr[i2 * 3 + j] = r[4 * i2 + j] / l[j];
            if (matAngle(Rr, Rc) > 0.05f) continue;  // turns against the cab (levers, wheels, the excavator's tracks)
            P q;
            q.d = d;
            const float t[3] = {r[3], r[7], r[11]};
            for (int k = 0; k < 3; k++) q.p[k] = Rc[k] * t[0] + Rc[3 + k] * t[1] + Rc[6 + k] * t[2];
            bool dup = false;  // the game draws some parts as several rows at one place
            for (const P &o : v) if (std::fabs(o.p[0] - q.p[0]) + std::fabs(o.p[1] - q.p[1]) + std::fabs(o.p[2] - q.p[2]) < 0.005f) { dup = true; break; }
            if (!dup) v.push_back(q);
        }
    }
    std::sort(v.begin(), v.end(), [](const P &a, const P &b) { return a.d < b.d; });
    for (size_t i = 0; i < v.size() && i < 48; i++) for (int k = 0; k < 3; k++) out.push_back(v[i].p[k]);
}
// How many saved parts the current ones match (within 2 cm) after the best shift T (the camera's place in the cab varies a little).
static int musAlign(const std::vector<float> &sv, const std::vector<float> &cu, float T[3]) {
    const int ns = (int)sv.size() / 3, nc = (int)cu.size() / 3;
    int best = 0;
    T[0] = T[1] = T[2] = 0.0f;
    const float tol2 = 0.02f * 0.02f;
    auto count = [&](const float t[3], float *sum) {
        int n = 0;
        for (int k = 0; k < ns; k++)
            for (int m = 0; m < nc; m++) {
                const float dx = sv[k * 3] + t[0] - cu[m * 3], dy = sv[k * 3 + 1] + t[1] - cu[m * 3 + 1], dz = sv[k * 3 + 2] + t[2] - cu[m * 3 + 2];
                if (dx * dx + dy * dy + dz * dz < tol2) {
                    n++;
                    if (sum) { sum[0] += cu[m * 3] - sv[k * 3]; sum[1] += cu[m * 3 + 1] - sv[k * 3 + 1]; sum[2] += cu[m * 3 + 2] - sv[k * 3 + 2]; }
                    break;
                }
            }
        return n;
    };
    for (int a = 0; a < ns && a < 10; a++)
        for (int b = 0; b < nc; b++) {
            const float t[3] = {cu[b * 3] - sv[a * 3], cu[b * 3 + 1] - sv[a * 3 + 1], cu[b * 3 + 2] - sv[a * 3 + 2]};
            if (t[0] * t[0] + t[1] * t[1] + t[2] * t[2] > 0.36f) continue;  // the camera does not move 60 cm in a cab
            const int n = count(t, nullptr);
            if (n > best) { best = n; memcpy(T, t, sizeof t); }
        }
    if (best > 0) {  // refine: the mean shift of the matched parts
        float sum[3] = {0, 0, 0};
        const int n = count(T, sum);
        if (n > 0) for (int k = 0; k < 3; k++) T[k] = sum[k] / (float)n;
    }
    return best;
}
// v1.0.15: which vehicle this is, from the layout of its cab parts (positions in the cab's axes from the game camera, as in
// musCabPoints). The first five were checked against the
// machines in the game's own log (v1.0.17). An unknown cab is
// logged once per entry so it can be added here. Called once per frame with the lock held; -1 = not known (yet).
static int cabVehicle() {
    static const float loader[] = {-0.321f, -0.103f, 0.688f, -0.389f, -0.671f, 0.131f, -0.446f, -0.674f, 0.156f, -0.365f, -0.627f, 0.452f, -0.503f, -0.677f, 0.180f, -0.321f, -0.596f, 0.771f, -0.021f, -1.104f, 0.021f, 0.129f, -1.074f, 0.701f, -0.231f, -1.074f, 0.701f, -0.021f, -1.748f, -0.522f};
    static const float hauler[] = {0.000f, -0.400f, 0.615f, 0.000f, -0.438f, 0.590f, 0.000f, -0.363f, 0.640f, -0.115f, -0.409f, 0.609f, 0.115f, -0.409f, 0.609f, -0.363f, -0.542f, 0.446f, -0.530f, -0.609f, 0.039f, -0.130f, -0.445f, 0.875f, 0.000f, -1.189f, 0.069f, -0.070f, -1.154f, 0.499f, 0.170f, -1.154f, 0.499f, -0.210f, -1.154f, 0.499f};
    static const float dozer[] = {0.266f, -0.361f, -0.531f, 0.066f, -0.001f, -0.898f, 0.946f, -0.001f, 0.306f, -0.293f, -0.726f, -0.629f, 0.066f, -0.001f, -1.139f, 1.095f, -0.261f, -0.347f, 0.126f, 0.359f, -1.139f, 0.126f, -0.361f, -1.139f, 0.906f, -0.201f, -0.839f, 0.866f, -0.001f, -1.139f, 1.066f, -0.001f, -1.139f, 1.166f, 0.649f, -1.359f, 1.166f, -0.651f, -1.359f};
    static const float truck[] = {-0.002f, -0.364f, 0.401f, -0.002f, -0.411f, 0.490f, -0.422f, 0.121f, 0.581f, 0.093f, -0.374f, 0.686f, 0.088f, -0.178f, 0.876f, 0.018f, -0.504f, 0.831f, -0.482f, -0.166f, 0.891f, -0.132f, -0.904f, 0.721f, -0.422f, -1.834f, -0.369f};
    static const float excavator[] = {-0.352f, -0.395f, 0.317f, -0.354f, -0.567f, 0.305f, 0.453f, -0.645f, 0.340f, 0.006f, -0.933f, 0.075f, 0.042f, 0.419f, 0.853f, 0.092f, 0.419f, 0.853f, 0.402f, -0.162f, 0.906f, -0.062f, -1.100f, 0.650f, 0.074f, -1.100f, 0.650f, -0.902f, -1.497f, -0.343f};
    static const float hooklift[] = {-0.001f, -0.377f, 0.357f, 0.402f, -0.372f, -0.343f, 0.473f, -0.285f, -0.408f, 0.128f, -0.452f, 0.621f, 0.017f, 0.199f, -0.758f, -0.233f, 0.199f, -0.758f, 0.267f, 0.199f, -0.757f, 0.392f, 0.407f, -0.646f, -0.252f, -0.704f, 0.493f, -0.483f, 0.199f, -0.759f, 0.392f, 0.406f, -0.866f, -0.038f, -0.785f, 0.691f, -0.733f, 0.199f, -0.759f, 0.252f, -0.480f, 1.036f, -0.983f, 0.199f, -0.758f, -0.198f, -1.154f, 0.480f};  // v1.1.6-test9, vehicle model 7
    static const struct { int veh; const char *name; const float *p; int n; } known[] = {
        {1, "large loader", loader, 10}, {2, "hauler", hauler, 12}, {3, "dozer", dozer, 13}, {0, "truck", truck, 9}, {4, "excavator", excavator, 10}, {5, "hooklift truck", hooklift, 16}};
    static ULONGLONG enter = 0, next = 0;
    static int found = -1;
    static bool logged = false;
    const ULONGLONG now = GetTickCount64();
    if (enter != g_vehEnterT) { enter = g_vehEnterT; next = 0; found = -1; logged = false; }
    if (found >= 0 || now < next) return found;
    if (g_cplMode != 2 || !musCabOk()) return -1;
    next = now + 500;
    float R[9], G[3];
    musCab(R, G);
    std::vector<float> cur;
    musCabPoints(R, cur);
    int bestN = 0;
    const char *name = "";
    for (const auto &k : known) {
        float T[3];
        const int n = musAlign(std::vector<float>(k.p, k.p + k.n * 3), cur, T);
        if (n >= (std::max)(5, k.n * 6 / 10) && n > bestN) { bestN = n; found = k.veh; name = k.name; }
    }
    if (found >= 0) logf("vehicle: cab parts match the %s (%d parts)", name, bestN);
    else if (!logged && now - g_vehEnterT > 6000 && cur.size() >= 18) {
        logged = true;
        char b[900];
        int o = 0;
        for (size_t i = 0; i + 2 < cur.size() && i < 48 && o < 840; i += 3) o += snprintf(b + o, sizeof b - o, "%.3f,%.3f,%.3f;", cur[i], cur[i + 1], cur[i + 2]);
        logf("vehicle: unknown cab, %zu parts: %s", cur.size() / 3, b);
    }
    return found;
}
// v0.10.1: the cab parts (the game's part rows: stretched boxes with a colour) nearest the placed spot, for finding the vehicles'
// own radios: offset from the spot and the box axes in the cab's axes (x y z, metres; axis length = box size), and the row's
// other 12 values (colour and material data).
static void musLogNearParts(const float Pr[3], const float Rc[9]) {
    struct NP { float d; int b, r; };
    std::vector<NP> np;
    for (int b = 0; b < g_pbN; b++) {
        const PartBuf &pb = g_pb[b];
        if (pb.frame + 2 < g_frame) continue;
        const size_t n = pb.rows.size() / 24;
        for (size_t i = 0; i < n; i++) {
            const float *r = &pb.rows[i * 24];
            const float dx = r[3] - Pr[0], dy = r[7] - Pr[1], dz = r[11] - Pr[2], d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d < 0.8f && (r[0] * r[0] + r[4] * r[4] + r[8] * r[8]) > 0.01f) np.push_back({d, b, (int)i});  // unused rows are all zero
        }
    }
    std::sort(np.begin(), np.end(), [](const NP &a, const NP &b) { return a.d < b.d; });
    logf("music: cab parts near the placed spot (%zu within 0.8 m; offsets and box axes in cab axes, m):", np.size());
    for (size_t k = 0; k < np.size() && k < 14; k++) {
        const float *r = &g_pb[np[k].b].rows[(size_t)np[k].r * 24];
        float o[3], ax[3][3];
        const float t[3] = {r[3] - Pr[0], r[7] - Pr[1], r[11] - Pr[2]};
        for (int i = 0; i < 3; i++) o[i] = Rc[i] * t[0] + Rc[3 + i] * t[1] + Rc[6 + i] * t[2];
        for (int j = 0; j < 3; j++) {  // box axis j (column j of the row's 3x3) in cab axes
            const float c[3] = {r[j], r[4 + j], r[8 + j]};
            for (int i = 0; i < 3; i++) ax[j][i] = Rc[i] * c[0] + Rc[3 + i] * c[1] + Rc[6 + i] * c[2];
        }
        logf("  part %d/%d at %.3f m: offset %+.3f %+.3f %+.3f | axes (%+.3f %+.3f %+.3f) (%+.3f %+.3f %+.3f) (%+.3f %+.3f %+.3f) | data %.3g %.3g %.3g %.3g %.3g %.3g %.3g %.3g %.3g %.3g %.3g %.3g",
             np[k].b + 1, np[k].r, np[k].d, o[0], o[1], o[2], ax[0][0], ax[0][1], ax[0][2], ax[1][0], ax[1][1], ax[1][2], ax[2][0], ax[2][1], ax[2][2],
             r[12], r[13], r[14], r[15], r[16], r[17], r[18], r[19], r[20], r[21], r[22], r[23]);
    }
}
// The card in front of the eyes while placing: g_musPlaceD ahead along the view, upright, facing you.
static void musHeadCard(float X[3], float Rx[9], float dist = g_musPlaceD) {
    const vrxr::Eye &a = vrxr::eye(0), &b = vrxr::eye(1);
    float q[4], R[9];
    const float dd = a.q[0] * b.q[0] + a.q[1] * b.q[1] + a.q[2] * b.q[2] + a.q[3] * b.q[3];
    for (int k = 0; k < 4; k++) q[k] = a.q[k] + (dd >= 0 ? b.q[k] : -b.q[k]);
    quatNormalize(q);
    quatToMat(q, R);
    const float fwd[3] = {-R[2], -R[5], -R[8]};
    for (int i = 0; i < 3; i++) X[i] = 0.5f * (a.p[i] + b.p[i]) + dist * fwd[i];
    float z[3] = {-fwd[0], -fwd[1], -fwd[2]}, x[3] = {z[2], 0.0f, -z[0]};  // x = up cross z (up = LOCAL y)
    float l = std::sqrt(x[0] * x[0] + x[2] * x[2]);
    if (l < 1e-3f) { x[0] = R[0]; x[1] = R[3]; x[2] = R[6]; l = 1.0f; }  // looking straight up / down: keep the head's right
    for (int i = 0; i < 3; i++) x[i] /= l;
    const float y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]};
    for (int i = 0; i < 3; i++) { Rx[i * 3] = x[i]; Rx[i * 3 + 1] = y[i]; Rx[i * 3 + 2] = z[i]; }
}
static void musicPlaceStart() {
    if (!g_xrOk || g_flat) return;
    const int slot = 0;
    if (!musCabOk() || musViewEye() < 0) { logf("music: place in cab: not in a vehicle cab (or the cab is not tracked: cockpit view)"); g_panelDirty = true; return; }
    musicEnsure();
    g_musPlaceSlot = slot;
    g_musPlaceUntil = GetTickCount64() + 3000;
    if (g_panelOpen) { g_panelOpen = false; saveSettings(); }
    logf("music: placing the player in this cab (%s): look at the spot, 3 s", g_musSpotCur >= 0 ? "moves its saved spot" : "new cab");
}
// Where the card goes this frame. Returns 0 = no special place, 1 = placing (follows the view), 2 = in the cab.
static int musCardPose(float X[3], float q[4], float &w, float &h) {
    static float lastX[3], lastR[9];
    static bool haveLast = false;
    const ULONGLONG now = GetTickCount64();
    if (g_musPlaceSlot >= 0) {
        if (now < g_musPlaceUntil && musCabOk()) {
            float Rx[9];
            musHeadCard(X, Rx);
            matToQuat(Rx, q);
            memcpy(lastX, X, sizeof lastX);
            memcpy(lastR, Rx, sizeof lastR);
            haveLast = true;
            g_musPlaceSec = (int)((g_musPlaceUntil - now + 999) / 1000);
            w = g_musCabW;
            h = g_musCabW * g_musAsp;
            return 1;
        }
        // time is up: keep the spot, in the cab's axes relative to the game camera
        const int e = musViewEye(), slot = g_musPlaceSlot;
        g_musPlaceSlot = -1;
        g_musPlaceSec = 0;
        if (haveLast && e >= 0 && musCabOk()) {
            float Pr[3], Rw[9], Rct[9], Rl[9];
            xrToCamRel(e, lastX, Pr);
            xrRotToWorld(e, lastR, Rw);
            float Rc[9], Gc[3];
            musCab(Rc, Gc);
            m3tr(Rc, Rct);
            (void)slot;
            MusSpot sp;
            sp.W = g_musCabW;
            sp.H = g_musCabW * g_musAsp;
            for (int i = 0; i < 3; i++) sp.A[i] = Rct[i * 3] * Pr[0] + Rct[i * 3 + 1] * Pr[1] + Rct[i * 3 + 2] * Pr[2];
            m3mul(Rct, Rw, Rl);
            matToQuat(Rl, sp.Q);
            quatNormalize(sp.Q);
            musCabPoints(Rc, sp.pts);
            musLogNearParts(Pr, Rc);
            if (sp.pts.size() < 18) logf("music: place in cab: only %zu cab parts seen, nothing saved", sp.pts.size() / 3);
            else {
                const bool known = g_musSpotCur >= 0 && g_musSpotCur < (int)g_musSpots.size();
                if (known) g_musSpots[g_musSpotCur] = sp;
                else if (g_musSpots.size() < 32) { g_musSpots.push_back(sp); g_musSpotCur = (int)g_musSpots.size() - 1; }
                else { g_musSpots.back() = sp; g_musSpotCur = (int)g_musSpots.size() - 1; }
                g_musMatchNeed = true;
                logf("music: player placed in cab %d (%s, HUD says %s) at %.2f %.2f %.2f (camera relative, cab axes), recognised by %zu cab parts", g_musSpotCur + 1,
                     known ? "moved" : "new", musCabSlot() < 0 ? "-" : (musCabSlot() < kVehN ? vehName(musCabSlot()) : "other"), sp.A[0], sp.A[1], sp.A[2], sp.pts.size() / 3);
                saveSettings();
                musicShow();
            }
        } else logf("music: place in cab: the cab was lost while placing, nothing saved");
        haveLast = false;
        g_panelDirty = true;
    }
    if (!g_inVeh) { g_musSpotCur = -1; g_musMatchNeed = true; }  // recognise the cab again on getting in
    const int e = musViewEye();
    if (!musCabOk() || e < 0) return 0;
    float Rc[9], Gc[3];
    musCab(Rc, Gc);
    // Which saved cab this is (by its parts), and the spot as an offset from the cab reference part: then it follows the cab
    // exactly, camera wobble included. Done on getting in, when the reference part changes, and every 2 s while none matches.
    static unsigned gen = ~0u;
    static float Apart[3];
    static ULONGLONG nextTry = 0;
    if (g_musMatchNeed || gen != g_cabRefGen || (g_musSpotCur < 0 && now >= nextTry)) {
        g_musMatchNeed = false;
        gen = g_cabRefGen;
        nextTry = now + 2000;
        std::vector<float> cur;
        musCabPoints(Rc, cur);
        int best = -1, bestN = 0;
        float bestT[3] = {0, 0, 0};
        for (int k = 0; k < (int)g_musSpots.size(); k++) {
            float T[3];
            const int n = musAlign(g_musSpots[k].pts, cur, T);
            const int need = (std::max)(6, (int)(0.4f * (float)(std::min)(g_musSpots[k].pts.size(), cur.size()) / 3.0f));
            if (n >= need && n > bestN) { best = k; bestN = n; memcpy(bestT, T, sizeof T); }
        }
        if (best != g_musSpotCur) logf("music: cab %s (%d of %zu parts match)", best >= 0 ? (std::string("recognised: cab ") + std::to_string(best + 1)).c_str() : "not recognised", bestN, cur.size() / 3);
        g_musSpotCur = best;
        if (best >= 0)
            for (int i = 0; i < 3; i++) Apart[i] = g_musSpots[best].A[i] + bestT[i] - (Rc[i] * Gc[0] + Rc[3 + i] * Gc[1] + Rc[6 + i] * Gc[2]);
    }
    if (g_musCab == 0 || g_musSpotCur < 0 || g_musSpotCur >= (int)g_musSpots.size()) return 0;
    const int slot = g_musSpotCur;
    float Pr[3], Rl[9], Rw[9], Rx[9];
    for (int i = 0; i < 3; i++) Pr[i] = Gc[i] + Rc[i * 3] * Apart[0] + Rc[i * 3 + 1] * Apart[1] + Rc[i * 3 + 2] * Apart[2];
    if (Pr[0] * Pr[0] + Pr[1] * Pr[1] + Pr[2] * Pr[2] > 9.0f * g_xrScale * g_xrScale) return 0;  // over 3 m from the camera: not the cockpit view
    camRelToXr(e, Pr, X);
    quatToMat(g_musSpots[slot].Q, Rl);
    m3mul(Rc, Rl, Rw);
    worldRotToXr(e, Rw, Rx);
    matToQuat(Rx, q);
    quatNormalize(q);
    w = g_musSpots[slot].W;
    h = g_musSpots[slot].H;
    return 2;
}

// ---------------------------------------------------------------------------------------------------------------------------
// v1.1.6-test3: the parking camera's cabs and the screen's place, on the music player's helpers above.
// ---------------------------------------------------------------------------------------------------------------------------
static float g_rcApart[3];           // the screen's place from the cab reference part, cab axes
static bool g_rcApartOk = false;
static void rcCabUpdate() {  // once per frame: which saved cab this is
    static unsigned gen = ~0u;
    static ULONGLONG next = 0, enter = 0;
    if (!g_inVeh || enter != g_vehEnterT) { enter = g_vehEnterT; g_rcCabCur = -1; g_rcCabNeed = true; g_rcApartOk = false; next = 0; }
    if (!g_inVeh || !musCabOk() || g_rcCabs.empty()) return;
    if (gen != g_cabRefGen) { gen = g_cabRefGen; g_rcApartOk = false; next = 0; }
    if (g_rcCabNeed) next = 0;
    const ULONGLONG now = GetTickCount64();
    if ((g_rcCabCur >= 0 && g_rcApartOk && !g_rcCabNeed) || now < next) return;
    g_rcCabNeed = false;
    next = now + (g_rcCabCur >= 0 ? 500 : 2000);
    float Rc[9], Gc[3], T[3] = {0, 0, 0}, bestT[3] = {0, 0, 0};
    musCab(Rc, Gc);
    std::vector<float> cur;
    musCabPoints(Rc, cur);
    int best = -1, bestN = 0;
    for (int k = 0; k < (int)g_rcCabs.size(); k++) {
        const std::vector<float> &pts = g_rcCabs[k].spot.pts;
        const int n = musAlign(pts, cur, T);
        if (n >= (std::max)(6, (int)(0.4f * (float)(std::min)(pts.size(), cur.size()) / 3.0f)) && n > bestN) { best = k; bestN = n; memcpy(bestT, T, sizeof T); }
    }
    if (best < 0) return;  // a cab seen before keeps its settings until its parts show again
    if (best != g_rcCabCur) { logf("reverse camera: cab %d of %d recognised (%d of %zu parts match)", best + 1, (int)g_rcCabs.size(), bestN, cur.size() / 3); g_panelDirty = true; }
    g_rcCabCur = best;
    const float *A = g_rcCabs[best].spot.A;
    for (int i = 0; i < 3; i++) g_rcApart[i] = A[i] + bestT[i] - (Rc[i] * Gc[0] + Rc[3 + i] * Gc[1] + Rc[6 + i] * Gc[2]);
    g_rcApartOk = true;
}
// The settings to change: this vehicle's own, made from the defaults at the first change; outside a vehicle the defaults.
static RcSet &rcEdit() {
    if (g_rcCabCur >= 0 || !musCabOk()) return rcS();
    g_rcCabNeed = true;
    rcCabUpdate();
    if (g_rcCabCur >= 0) return rcS();
    RcCab q;
    q.s = g_rcDef;
    for (int i = 0; i < 3; i++) q.spot.A[i] = q.spot.Q[i] = 0.0f;
    q.spot.Q[3] = 1.0f;
    float Rc[9], Gc[3];
    musCab(Rc, Gc);
    musCabPoints(Rc, q.spot.pts);
    if (q.spot.pts.size() < 18 || g_rcCabs.size() >= 32) {
        logf("reverse camera: this cab cannot be saved (%zu parts seen, %zu cabs saved): the settings for all new vehicles change", q.spot.pts.size() / 3, g_rcCabs.size());
        return g_rcDef;
    }
    g_rcCabs.push_back(q);
    g_rcCabCur = (int)g_rcCabs.size() - 1;
    g_rcCabNeed = true;
    logf("reverse camera: cab %d (%s) has its own settings now, recognised by %zu parts", g_rcCabCur + 1, musCabSlot() >= 0 && musCabSlot() < kVehN ? vehName(musCabSlot()) : "other", q.spot.pts.size() / 3);
    return rcS();
}
static void rcReset() {
    if (g_rcCabCur >= 0 && g_rcCabCur < (int)g_rcCabs.size()) {
        logf("reverse camera: cab %d back to the defaults", g_rcCabCur + 1);
        const std::vector<RcCab> old(1, g_rcCabs[g_rcCabCur]);
        g_rcCabs.erase(g_rcCabs.begin() + g_rcCabCur);
        for (const char *d : rearcam::kDefaultCabs) {  // as this vehicle comes
            RcCab q;
            if (rcParseCab(d, false, q) && rcSameCab(q, old) >= 0) { g_rcCabs.push_back(q); break; }
        }
        g_rcCabNeed = true;
        g_rcCabCur = -1;
        g_rcApartOk = false;
    }
    saveSettings();
    g_panelDirty = true;
}
static void rcUnplace() {
    if (g_rcCabCur < 0) return;
    g_rcCabs[g_rcCabCur].placed = false;
    logf("reverse camera: screen of cab %d back above the view", g_rcCabCur + 1);
    saveSettings();
}
static void rcPlaceStart() {
    if (!g_xrOk || g_flat) return;
    g_panelDirty = true;
    if (!musCabOk() || musViewEye() < 0) { logf("reverse camera: place in cab: not in a vehicle cab (or the cab is not tracked: cockpit view)"); return; }
    if (!g_rcMode) g_rcMode = 1;
    g_rcPlacing = true;
    g_rcPlaceUntil = GetTickCount64() + 3000;
    if (g_panelOpen) { g_panelOpen = false; saveSettings(); }
    logf("reverse camera: placing the screen: look at the spot, 3 s");
}
static void rcMoveScreen(int row, int d, bool fine) {  // rows 182-187, in the screen's own axes (as rows 146-151 of the music player)
    if (g_rcCabCur < 0 || !g_rcCabs[g_rcCabCur].placed) return;
    MusSpot &sp = g_rcCabs[g_rcCabCur].spot;
    if (row <= 184) {
        float Rl[9];
        quatToMat(sp.Q, Rl);
        const float st = (fine ? 0.001f : 0.005f) * g_xrScale * (float)d;
        for (int k = 0; k < 3; k++) { sp.A[k] += Rl[k * 3 + row - 182] * st; g_rcApart[k] += Rl[k * 3 + row - 182] * st; }
    } else {
        const int ax = row == 185 ? 1 : (row == 186 ? 0 : 2);
        const float ang = (row == 185 ? -1.0f : 1.0f) * (fine ? 0.00174533f : 0.0174533f) * (float)d;
        float dq[4] = {0, 0, 0, std::cos(ang * 0.5f)}, nq[4];
        dq[ax] = std::sin(ang * 0.5f);
        quatMul(sp.Q, dq, nq);
        quatNormalize(nq);
        memcpy(sp.Q, nq, sizeof nq);
    }
    saveSettings();
}
// Where the screen goes this frame: true = X, q are set (while placing, or at its spot in the cab).
static bool rcScreenPose(float X[3], float q[4]) {
    static float lastX[3], lastR[9];
    static bool haveLast = false;
    const int e = musViewEye();
    if (g_rcPlacing) {
        if (GetTickCount64() < g_rcPlaceUntil && musCabOk()) {
            musHeadCard(lastX, lastR, g_rcPlaceD);
            memcpy(X, lastX, sizeof lastX);
            matToQuat(lastR, q);
            haveLast = true;
            return true;
        }
        g_rcPlacing = false;
        g_panelDirty = true;
        if (haveLast && e >= 0 && musCabOk()) {
            rcEdit();  // makes the cab's entry when it has none
            float Pr[3], Rw[9], Rc[9], Gc[3], Rct[9], Rl[9];
            std::vector<float> pts;
            musCab(Rc, Gc);
            musCabPoints(Rc, pts);
            if (g_rcCabCur >= 0 && pts.size() >= 18) {
                RcCab &c = g_rcCabs[g_rcCabCur];
                xrToCamRel(e, lastX, Pr);
                xrRotToWorld(e, lastR, Rw);
                m3tr(Rc, Rct);
                for (int i = 0; i < 3; i++) c.spot.A[i] = Rct[i * 3] * Pr[0] + Rct[i * 3 + 1] * Pr[1] + Rct[i * 3 + 2] * Pr[2];
                m3mul(Rct, Rw, Rl);
                matToQuat(Rl, c.spot.Q);
                quatNormalize(c.spot.Q);
                c.spot.pts = pts;
                c.placed = true;
                for (int i = 0; i < 3; i++) g_rcApart[i] = c.spot.A[i] - (Rc[i] * Gc[0] + Rc[3 + i] * Gc[1] + Rc[6 + i] * Gc[2]);
                g_rcApartOk = true;
                logf("reverse camera: screen placed in cab %d at %.2f %.2f %.2f (camera relative, cab axes), %.0f x %.0f cm", g_rcCabCur + 1, c.spot.A[0], c.spot.A[1], c.spot.A[2], c.s.W * 100.0f, c.s.H * 100.0f);
                saveSettings();
            } else logf("reverse camera: place in cab: only %zu cab parts seen, nothing saved", pts.size() / 3);
        } else logf("reverse camera: place in cab: the cab was lost while placing, nothing saved");
        haveLast = false;
    }
    if (g_rcCabCur < 0 || !g_rcCabs[g_rcCabCur].placed || !g_rcApartOk || !musCabOk() || e < 0) return false;
    float Rc[9], Gc[3], Pr[3], Rl[9], Rw[9], Rx[9];
    musCab(Rc, Gc);
    for (int i = 0; i < 3; i++) Pr[i] = Gc[i] + Rc[i * 3] * g_rcApart[0] + Rc[i * 3 + 1] * g_rcApart[1] + Rc[i * 3 + 2] * g_rcApart[2];
    if (Pr[0] * Pr[0] + Pr[1] * Pr[1] + Pr[2] * Pr[2] > 9.0f * g_xrScale * g_xrScale) return false;
    camRelToXr(e, Pr, X);
    quatToMat(g_rcCabs[g_rcCabCur].spot.Q, Rl);
    m3mul(Rc, Rl, Rw);
    if (Rw[4] < -0.1f) {  // the screen's up points down: turned round its middle
        for (int i = 0; i < 3; i++) { Rw[i * 3] = -Rw[i * 3]; Rw[i * 3 + 1] = -Rw[i * 3 + 1]; }
        static int nLog = 0;
        if (nLog < 20 && (nLog < 5 || g_frame % 90 == 0)) {
            nLog++;
            logf("reverse camera: the screen would be upside down, turned (cab %d; cab part axes %.2f %.2f %.2f / %.2f %.2f %.2f / %.2f %.2f %.2f)", g_rcCabCur + 1, Rc[0], Rc[1], Rc[2], Rc[3], Rc[4], Rc[5], Rc[6], Rc[7], Rc[8]);
        }
    }
    worldRotToXr(e, Rw, Rx);
    matToQuat(Rx, q);
    quatNormalize(q);
    return true;
}

static void xrFrameEnd(int renderedEye) {
    void *res = nullptr;
    float tH = 1.0f, tV = 1.0f;
    if (g_xrFrameValid && renderedEye >= 0 && g_eyeTex[renderedEye] && g_vrGetTexRes) {
        res = g_vrGetTexRes(g_eyeTex[renderedEye]);
        tH = g_xe[renderedEye].tanH;
        tV = g_xe[renderedEye].tanV;
    }

    vrxr::Overlay ov;
    ov.exactFov = g_matchFov;
    {   // v1.1.0: loading hold: released once the world has been drawn smoothly for 1.5 s after the site loaded (or after a timeout)
        static ULONGLONG lastF = 0, steadySince = 0;
        const ULONGLONG now = GetTickCount64();
        if (!lastF || now - lastF > 100) steadySince = now;
        lastF = now;
        if (g_ldHold) {
            const char *why = nullptr;
            if (!g_loadScr || g_flat) why = "loading screen off or flat mode";
            else if (g_ldSiteDone && now - g_ldDoneT >= 700 && now - steadySince >= 1500) why = "the world is running smoothly";
            else if (g_ldSiteDone && now - g_ldDoneT > 30000) why = "30 s after the site loaded";
            else if (!g_ldSiteDone && now - g_ldT0 > 180000) why = "no end of loading in 3 minutes";
            if (why) {
                g_ldHold = false;
                vrxr::setLoadingHold(false);
                logf("loading screen: released after %.1f s (%s)", (now - g_ldT0) / 1000.0, why);
            }
        }
        ov.loadingOnly = g_ldHold && g_loadScr && !g_flat;
    }
    if (g_fovDebug && g_vrsBuilt) {
        const int N = 256;
        for (int e = 0; e < 2; e++) {
            const long long key = ((long long)std::lround(g_vrsCx[e] * 128.0f) * 1000003LL + std::lround(g_vrsCy[e] * 128.0f)) * 1000003LL + g_fovInner * 10007LL + g_fovOuter * 101LL + g_fovStrength * 7LL + g_vrsAdd + 1;
            if (g_dbgPix[e].size() != (size_t)N * N * 4 || key != g_dbgKey[e]) {
                g_dbgKey[e] = key;
                g_dbgPix[e].assign((size_t)N * N * 4, 0);
                const float in = (float)g_fovInner / 100.0f, out = (float)g_fovOuter / 100.0f;
                for (int y = 0; y < N; y++)
                    for (int x = 0; x < N; x++) {
                        const float nx = (((float)x + 0.5f) / (float)N - g_vrsCx[e]) * 2.0f, ny = (((float)y + 0.5f) / (float)N - g_vrsCy[e]) * 2.0f;
                        const float r = std::sqrt(nx * nx + ny * ny);
                        uint8_t *px = &g_dbgPix[e][((size_t)y * N + x) * 4];
                        const float lw = 0.012f;  // ring line half width
                        int R = 0, G = 0, B = 0, A = 0;
                        if (std::fabs(r - in) < lw || std::fabs(r - out) < lw) { R = G = B = 255; A = 110; }              // zone borders: white
                        else if (r < in) { G = 255; A = 0; }                                                              // full rate: green
                        else if (r < out) { R = 255; G = 200; A = 26; }                          // mid rate: yellow
                        else { R = 255; G = g_vrsOutRate >= 9 ? 0 : 90; B = g_vrsOutRate >= 9 ? 40 : 0; A = g_vrsOutRate == 10 ? 62 : 46; }  // outer: orange / red
                        if ((std::fabs(nx) < 0.006f && std::fabs(ny) < 0.06f) || (std::fabs(ny) < 0.006f && std::fabs(nx) < 0.06f)) { R = G = B = 255; A = 120; }  // centre cross
                        px[0] = (uint8_t)R; px[1] = (uint8_t)G; px[2] = (uint8_t)B; px[3] = (uint8_t)A;
                    }
            }
            ov.dbgPix[e] = g_dbgPix[e].data();
        }
        ov.dbgW = ov.dbgH = N;
    }
    if (g_vigMode > 0 && !g_panelOpen) {  // v0.9.96: not while the VR menu is open (it covered the menu)
        static float Rp[9], omegaS = 0.0f, lvl = 0.0f;
        static bool haveR = false, haveT = false;
        static LARGE_INTEGER tp;
        LARGE_INTEGER nowQ, fq;
        QueryPerformanceCounter(&nowQ);
        QueryPerformanceFrequency(&fq);
        const float dt = haveT ? (float)((double)(nowQ.QuadPart - tp.QuadPart) / (double)fq.QuadPart) : 0.0f;
        haveT = true;
        tp = nowQ;
        float target = 1.0f;
        if (g_vigMode == 1) {  // turning rate of the game camera (head movement does not count)
            if (haveR && dt > 0.001f && dt < 0.25f) {
                float tr = 0.0f;
                for (int i = 0; i < 9; i++) tr += Rp[i] * g_simVg[i];
                const float ang = std::acos(clampf((tr - 1.0f) * 0.5f, -1.0f, 1.0f)) * 57.29578f;
                omegaS += (ang / dt - omegaS) * (1.0f - std::exp(-dt / 0.12f));
            }
            memcpy(Rp, g_simVg, sizeof Rp);
            haveR = true;
            target = clampf((omegaS - (float)g_vigDeg) / 52.0f, 0.0f, 1.0f);  // starts at the threshold (default 8 deg/s), full 52 deg/s above it
        } else haveR = false;
        if (dt > 0.0f && dt < 0.5f) lvl += (target - lvl) * (1.0f - std::exp(-dt / (target > lvl ? 0.15f : 0.8f)));
        else if (dt >= 0.5f) lvl = target;
        const float amt = lvl * (float)g_vigPct * 0.01f;
        const int key = (int)std::lround(amt * 32.0f);
        static int lastKey = 0;
        if ((key > 0) != (lastKey > 0)) logf("vignette: %s (mode %d, strength %d %%, threshold %d deg/s, turning %.0f deg/s)", key > 0 ? "on" : "off", g_vigMode, g_vigPct, g_vigDeg, omegaS);
        lastKey = key;
        if (key > 0) {
            const int N = 128;
            if (g_vigPix.size() != (size_t)N * N * 4 || key != g_vigKey) {
                g_vigKey = key;
                g_vigPix.assign((size_t)N * N * 4, 0);
                const float a = (float)key / 32.0f;  // 1 = 100 %; clear radius 1.05 -> 0.35 up to 100 %, 0.10 at 200 %, 0 at 300 %
                const float ri = a <= 1.0f ? 1.05f - 0.7f * a : a <= 2.0f ? 0.6f - 0.25f * a : 0.3f - 0.1f * a;
                const float ro = ri + (a <= 2.0f ? 0.45f : 0.85f - 0.2f * a);  // soft edge 0.45, narrowing to 0.25 at 300 %
                for (int y = 0; y < N; y++)
                    for (int x = 0; x < N; x++) {
                        const float nx = ((float)x + 0.5f) / (float)N * 2.0f - 1.0f, ny = ((float)y + 0.5f) / (float)N * 2.0f - 1.0f;
                        const float r = std::sqrt(nx * nx + ny * ny);
                        const float t = clampf((r - ri) / (ro - ri), 0.0f, 1.0f), sm = t * t * (3.0f - 2.0f * t);
                        g_vigPix[((size_t)y * N + x) * 4 + 3] = (uint8_t)(255.0f * 0.97f * sm);
                    }
            }
            ov.vigPix = g_vigPix.data();
            ov.vigW = ov.vigH = N;
        }
    }
    if (g_dual && g_replayOk && g_xrFrameValid && g_vrGetTexRes && g_eyeTex[0] && g_eyeTex[1]) {  // both eyes were rendered this frame
        renderedEye = 0;
        res = g_vrGetTexRes(g_eyeTex[0]);
        tH = g_xe[0].tanH;
        tV = g_xe[0].tanV;
        ov.eye2 = 1;
        ov.eye2Res = g_vrGetTexRes(g_eyeTex[1]);
        ov.eye2TanH = g_xe[1].tanH;
        ov.eye2TanV = g_xe[1].tanV;
    }
    if (g_xrFrameValid && g_vrGetTexRes && g_eyeW && g_eyeH) {
        float W = g_uiWidth, H = W * (float)hudH() / (float)hudW();
        if (g_fixW && hudW() == g_eyeW && hudH() == g_eyeH) {  // v1.0.19: the HUD image has the headset's shape: the same area as a 16:9 panel of this width, or it would reach far up and down
            const float asp = (float)g_eyeW / (float)g_eyeH;
            H = g_uiWidth * std::sqrt(9.0f / 16.0f / asp);
            W = H * asp;
        }
        const bool uiShown = g_uiTex && g_uiPassesThisFrame > 0;
        if (uiShown) {
            ov.uiRes = g_vrGetTexRes(g_uiTex);
            ov.uiW = g_uiTexW;
            ov.uiH = g_uiTexH;
            ov.uiFmt = dxgiFromSdl(g_eyeFmt);
            for (int k = 0; k < 4; k++) ov.ui.q[k] = g_qref[k];
            placeInHeadFrame(0.0f, 0.0f, -g_uiDist, ov.ui.p);
            ov.ui.w = W;
            ov.ui.h = H;
        }
        {   // v0.9.88: recenter once when getting into a vehicle (after the game camera has settled in the cab)
            static bool wasVeh = false;
            static unsigned long long entT = 0;
            const unsigned long long now = GetTickCount64();
            if (g_inVeh && !wasVeh) { entT = now; g_qoffHold = false; }
            if (!g_inVeh) entT = 0;
            wasVeh = g_inVeh;
            // v0.9.89: not a head recenter (that made wherever the head pointed the new forward): the cockpit view is turned to the
            // cab's forward from the seat; the physical forward of the last recenter stays.
            if (g_vehRecenter && entT && now - entT > 1500 && !g_panelOpen && g_lockUse && g_rotLock && g_cplMode == 2) { entT = 0; g_seatSnapReq = true; }
        }
        if (g_autoRecenter && !g_arDone) {  // countdown after the headset first tracks, then recenter once
            const unsigned long long now = GetTickCount64();
            if (!g_arStartMs) { g_arStartMs = now; logf("auto-recenter: countdown %.0f s started", g_arSecs); }
            const double rem = (double)g_arSecs - (double)(now - g_arStartMs) / 1000.0;
            if (rem <= 0.0) { g_recenter = true; g_arDone = true; g_panelDirty = true; logf("auto-recenter: done"); }
            else {
                g_arShown = (int)std::ceil(rem);
                g_arFrac = (float)(rem / (double)g_arSecs);
                g_panelDirty = true;  // the ring empties smoothly
            }
        }
        const bool dbgOv = !g_panelOpen && !arActive() && ffbOverlayOn();
        if (dbgOv && (g_frame % 4) == 0) g_panelDirty = true;  // live values, ~20 updates a second
        if (g_panelOpen || arActive() || dbgOv) {
            if (g_panelDirty || g_panelPix.empty()) drawPanel();
            if (!g_panelPix.empty()) {
                const float pd = std::fmax(0.6f, g_uiDist - 0.4f), pw = (dbgOv ? 0.38f : 0.8f) * pd;
                ov.panelPix = g_panelPix.data();
                ov.panelW = PANEL_W;
                ov.panelH = PANEL_H;
                if (!g_panelOpen) g_menuDrag = false;
                if (g_menuReset) {
                    if (g_menuReset == 1) { g_menuX = g_menuY = 0.0f; logf("menu: back to the centre"); }
                    else logf("menu: moved to %.2f %.2f (of its distance)", g_menuX, g_menuY);
                    g_menuReset = 0;
                    saveSettings();
                }
                const float mx = dbgOv ? 0.32f : g_menuX, my = dbgOv ? -0.3f : g_menuY - 0.02f / pd;
                {   // turned to face you where it was dragged (yaw about up, then pitch about its right axis)
                    const float yaw = -std::atan2(mx, 1.0f), pit = std::atan2(my, std::sqrt(1.0f + mx * mx));
                    const float qy[4] = {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)}, qx[4] = {std::sin(pit * 0.5f), 0.0f, 0.0f, std::cos(pit * 0.5f)};
                    float t[4];
                    quatMul(g_qref, qy, t);
                    quatMul(t, qx, ov.panel.q);
                    quatNormalize(ov.panel.q);
                }
                placeInHeadFrame(mx * pd, my * pd, -pd, ov.panel.p);  // overlay: small, low right
                ov.panel.w = pw;
                ov.panel.h = pw * (float)PANEL_H / (float)PANEL_W;
            }
        }
        if (g_perfHud) {  // performance overlay: upper left, or above the menu while it is open
            if (!g_hudThread) {  // GDI+ is started here on the game thread, then the overlay thread draws the card
                ensureGdip();
                g_hudThread = true;
                HANDLE th = CreateThread(nullptr, 0, hudLoadThread, nullptr, 0, nullptr);
                if (th) CloseHandle(th);
            }
            {
                std::lock_guard<std::mutex> lk(g_hudMx);
                if (g_hudNew) { g_hudPix.swap(g_hudNext); g_hudNew = false; }
            }
            if (!g_hudPix.empty()) {
                const float pd = std::fmax(0.6f, g_uiDist - 0.4f), hw = 0.30f * pd;
                ov.hudPix = g_hudPix.data();
                ov.hudW = HUD_W;
                ov.hudH = HUD_H;
                for (int k = 0; k < 4; k++) ov.hud.q[k] = g_qref[k];
                if (g_panelOpen) placeInHeadFrame(g_menuX * pd, (g_menuY + 0.44f) * pd, -pd + 0.01f, ov.hud.p);
                else placeInHeadFrame(-0.30f * pd, 0.20f * pd, -pd, ov.hud.p);
                ov.hud.w = hw;
                ov.hud.h = hw * (float)HUD_H / (float)HUD_W;
            }
        }
        {   // v1.1.6-test1: the reverse camera picture, at its spot in the cab, or above the view centre (where a rear-view mirror would be)
            rcFrame();
            static int saveWait = 0;  // the picture shows two frames after the camera is switched on for the save
            if (!g_rcSaveReq) saveWait = 0;
            else if (!g_rcPix.empty() || ++saveWait > 90 || !g_rcMode) { g_rcSaveReq = false; rcSave(); }
            if (g_rcWant && !g_rcPix.empty() && g_rcPixW && g_rcPixH) {
                ov.camPix = g_rcPix.data();
                ov.camW = g_rcPixW;
                ov.camH = g_rcPixH;
                if (!rcScreenPose(ov.cam.p, ov.cam.q)) {
                    for (int k = 0; k < 4; k++) ov.cam.q[k] = g_qref[k];
                    placeInHeadFrame(0.0f, 0.22f, -0.85f, ov.cam.p);
                }
                ov.cam.w = rcS().W;
                ov.cam.h = rcS().H;
            }
        }
        {   // v0.9.99: music player popup, below the view centre. v0.10.0: or at its spot in the cab
            const bool timed = musicPopupWanted();
            float cX[3], cQ[4], cW = 0.2f, cH = 0.06f;
            const int where = musCardPose(cX, cQ, cW, cH);
            const int selRow = g_panelOpen ? panelCurItem() : 0;
            const bool adjusting = selRow == 144 || selRow == 153 || (selRow >= 146 && selRow <= 152);  // v0.10.4: the card stays up in the cab while its size / place is adjusted
            if (adjusting && where == 2 && !g_musStarted) musicEnsure();
            const bool want = where == 1 || (where == 2 ? ((!g_panelOpen || adjusting) && g_musStarted && (g_musCab == 2 || timed || adjusting)) : timed);
            if (want && !g_musThreadOn) {
                ensureGdip();
                g_musThreadOn = true;
                HANDLE th = CreateThread(nullptr, 0, musThread, nullptr, 0, nullptr);
                if (th) CloseHandle(th);
            }
            if (want != g_musVisible.load()) {
                g_musVisible = want;
                if (!want) { std::lock_guard<std::mutex> lk(g_musMx); g_musPix.clear(); g_musNew = false; }  // no stale card when it shows again
            }
            if (want) {
                if (!where) cH = cW * g_musAsp;
                g_musShape = (int)std::lround(1000.0f * clampf(cH / std::fmax(cW, 0.001f), 0.05f, 2.0f));  // v1.0.6: the card is laid out for this shape
                {
                    std::lock_guard<std::mutex> lk(g_musMx);
                    if (g_musNew) { g_musPix.swap(g_musNext); g_musPixW = g_musNextW; g_musPixH = g_musNextH; g_musNew = false; }
                }
                if (!g_musPix.empty()) {
                    ov.musPix = g_musPix.data();
                    ov.musW = (uint32_t)g_musPixW;
                    ov.musH = (uint32_t)g_musPixH;
                    if (where) {
                        memcpy(ov.mus.p, cX, sizeof cX);
                        memcpy(ov.mus.q, cQ, sizeof cQ);
                        ov.mus.w = cW;
                        ov.mus.h = cH;
                    } else {
                        const float pd = std::fmax(0.6f, g_uiDist - 0.4f);
                        for (int k = 0; k < 4; k++) ov.mus.q[k] = g_qref[k];
                        placeInHeadFrame(0.0f, -0.30f * pd, -pd + 0.02f, ov.mus.p);
                        ov.mus.w = 0.36f * pd;
                        ov.mus.h = ov.mus.w * g_musAsp;
                    }
                }
            }
        }
        if (g_aimInit > 0 && aimWanted() && g_aimHitD > 0.0f && g_frame - g_aimHitFrame < 20 && g_vwFrame[0] != ~0ull) {
            // v1.0.28: the ring where the game's aim line meets the scene (this frame's line, the last measured distance)
            const float Pr[3] = {g_aimHitD * g_fpFw[0], g_aimHitD * g_fpFw[1], g_aimHitD * g_fpFw[2]};
            float X[3];
            camRelToXr(0, Pr, X);
            const float dx = X[0] - g_vwEyeP[0][0], dy = X[1] - g_vwEyeP[0][1], dz = X[2] - g_vwEyeP[0][2];
            const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            ov.aimPix = g_aimPix.data();
            ov.aimW = ov.aimH = 64;
            memcpy(ov.aim.p, X, sizeof X);
            memcpy(ov.aim.q, g_vwEyeQ[0], sizeof ov.aim.q);
            ov.aim.w = ov.aim.h = std::fmax(0.02f, 0.035f * dist);  // about 2 degrees across
        }
        // Mouse cursor: the OS cursor is not part of the rendered image, so draw it as a small panel on the UI.
        if (uiShown) {
            if (!g_hwnd && g_window) {
                SDL_PropertiesID pr = g_real.SDL_GetWindowProperties(g_window);
                g_hwnd = (HWND)g_real.SDL_GetPointerProperty(pr, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
            }
            POINT pt;
            RECT rc;
            if (g_hwnd && GetCursorPos(&pt) && ScreenToClient(g_hwnd, &pt) && GetClientRect(g_hwnd, &rc) && rc.right > 0 &&
                rc.bottom > 0 && cursorWanted(pt) && !g_panelOpen) {
                const float u = (float)pt.x / (float)rc.right, v = (float)pt.y / (float)rc.bottom;
                if (u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f) {
                    const float cw = 0.05f * g_uiWidth;  // cursor panel size; the arrow tip sits at its top-left corner
                    for (int k = 0; k < 4; k++) ov.cur.q[k] = g_qref[k];
                    placeInHeadFrame((u - 0.5f) * W + cw * 0.5f, (0.5f - v) * H - cw * 0.5f, -g_uiDist + 0.004f, ov.cur.p);
                    ov.cur.w = ov.cur.h = cw;
                    ov.cursor = true;
                }
            }
        }
    }
    vrxr::endFrame(res ? renderedEye : -1, res, g_eyeW, g_eyeH, dxgiFromSdl(g_eyeFmt), tH, tV, ov);
}

// Gaze (OpenXR LOCAL space) -> position in each eye's image, smoothed. Also the gaze relative to the head, for the menu and the log.
static void updateGaze() {
    float d[3];
    if (!vrxr::gazeDir(d)) return;
    const vrxr::Eye &e0 = vrxr::eye(0), &e1 = vrxr::eye(1);
    float qh[4];
    const float dt4 = e0.q[0] * e1.q[0] + e0.q[1] * e1.q[1] + e0.q[2] * e1.q[2] + e0.q[3] * e1.q[3];
    for (int k = 0; k < 4; k++) qh[k] = e0.q[k] + (dt4 >= 0 ? e1.q[k] : -e1.q[k]);
    quatNormalize(qh);
    float Rh[9];
    quatToMat(qh, Rh);
    float dh[3];
    for (int i = 0; i < 3; i++) dh[i] = Rh[0 * 3 + i] * d[0] + Rh[1 * 3 + i] * d[1] + Rh[2 * 3 + i] * d[2];  // into the head frame
    bool flipped = false;
    if (dh[2] > 0.0f) { dh[2] = -dh[2]; flipped = true; }  // looking "behind the head" cannot be real: this runtime reports the gaze with its forward axis reversed (left/right stay as they are)
    if (flipped != g_gazeFlipped) {
        g_gazeFlipped = flipped;
        logf("gaze: %s", flipped ? "the runtime's gaze points behind the head, so its forward axis is reversed (left/right unchanged)" : "gaze direction is in front of the head again, no correction");
    }
    g_gazeHeadYaw = std::atan2(dh[0], -dh[2]) * 57.29578f;
    g_gazeHeadPitch = std::atan2(dh[1], std::sqrt(dh[0] * dh[0] + dh[2] * dh[2])) * 57.29578f;
    float dl[3];
    for (int i = 0; i < 3; i++) dl[i] = Rh[i * 3 + 0] * dh[0] + Rh[i * 3 + 1] * dh[1] + Rh[i * 3 + 2] * dh[2];  // back to LOCAL
    const ULONGLONG now = GetTickCount64();
    const float dt = g_gazeT ? (float)(now - g_gazeT) * 0.001f : 1.0f;
    const float al = 1.0f - std::exp(-dt / 0.035f);  // light smoothing of the eye tracker's jitter
    bool any = false;
    for (int i = 0; i < 2; i++) {
        const vrxr::Eye &e = vrxr::eye(i);
        float Re[9], de[3];
        quatToMat(e.q, Re);
        for (int k = 0; k < 3; k++) de[k] = Re[0 * 3 + k] * dl[0] + Re[1 * 3 + k] * dl[1] + Re[2 * 3 + k] * dl[2];
        if (de[2] > -0.05f) continue;
        float a, c, sx, sy;
        frustumParams(i, a, c, sx, sy);
        const float u = de[0] / -de[2], v = de[1] / -de[2];
        const float gx = clampf((a * u + sx + 1.0f) * 0.5f, -0.3f, 1.3f), gy = clampf((1.0f - (c * v + sy)) * 0.5f, -0.3f, 1.3f);
        if (g_gazeT && g_gazeHave) { g_gazeImg[i][0] += al * (gx - g_gazeImg[i][0]); g_gazeImg[i][1] += al * (gy - g_gazeImg[i][1]); }
        else { g_gazeImg[i][0] = gx; g_gazeImg[i][1] = gy; }
        any = true;
    }
    if (any) { g_gazeT = now; g_gazeHave = true; }
}

// Build / update / drop the per-eye shading-rate images to match the settings (once per game frame, outside the lock).
static void vrsUpdate() {
    if (g_fovMode == 0 || !g_xrOk || !g_eyeTex[0] || !g_vrsSet) {
        if (g_vrsBuilt || vrxr::vrsImage(0) || vrxr::vrsImage(1)) { const bool was = g_vrsBuilt; g_vrsBuilt = false; vrxr::vrsRelease(); g_vrsKeyE[0] = g_vrsKeyE[1] = 0; g_vrsTracking = false; if (was) logf("foveation: off"); }
        return;
    }
    if (g_vrsTier < 0) {
        g_vrsTier = vrxr::vrsSupport(&g_vrsTileW, &g_vrsTileH, &g_vrsAdd);
        logf("foveation: GPU variable rate shading tier %d (tile %dx%d, 4x4 rates %s)", g_vrsTier, g_vrsTileW, g_vrsTileH, g_vrsAdd ? "yes" : "no");
        if (g_vrsTier < 2) logf("foveation: this GPU / driver does not offer VRS tier 2, so foveation stays off");
    }
    if (g_vrsTier < 2) return;
    const ULONGLONG now = GetTickCount64();
    const bool tracking = g_fovMode == 2 && g_gazeHave && now - g_gazeT < 400;
    if (tracking != g_vrsTracking) {
        g_vrsTracking = tracking;
        if (g_fovMode == 2) logf("foveation: %s", tracking ? "following your eyes" : "no gaze data, using the fixed centre");
    }
    // D3D12_SHADING_RATE: 0 = 1x1, 4 = 2x1, 5 = 2x2, 9 = 4x2, 10 = 4x4
    static const int midR[3] = {4, 5, 5};
    for (int eye = 0; eye < 2; eye++) {
        float a, c, sx, sy;
        frustumParams(eye, a, c, sx, sy);
        float cx = (sx + 1.0f) * 0.5f + (float)g_fovX / 200.0f, cy = (1.0f - sy) * 0.5f + (float)g_fovY / 200.0f;  // optical axis + offset
        if (tracking) { cx = g_gazeImg[eye][0]; cy = g_gazeImg[eye][1]; }
        unsigned long long k = 1469598103934665603ull;
        const long long parts[8] = {(long long)g_eyeW, (long long)g_eyeH, g_fovInner, g_fovOuter, g_fovStrength, (long long)std::lround(cx * 128.0f), (long long)std::lround(cy * 128.0f), g_vrsAdd};
        for (long long v : parts) { k ^= (unsigned long long)v + 0x9e3779b97f4a7c15ull; k *= 1099511628211ull; }
        g_vrsCx[eye] = std::round(cx * 128.0f) / 128.0f;
        g_vrsCy[eye] = std::round(cy * 128.0f) / 128.0f;
        const long long key = (long long)(k | 1ull);
        if (key == g_vrsKeyE[eye]) continue;  // unchanged (or a failed build for these settings: do not retry every frame)
        g_vrsKeyE[eye] = key;
        vrxr::VrsParams vp;
        vp.w = g_eyeW;
        vp.h = g_eyeH;
        vp.cx = std::round(cx * 128.0f) / 128.0f;
        vp.cy = std::round(cy * 128.0f) / 128.0f;
        vp.inner = (float)g_fovInner / 100.0f;
        vp.outer = (float)g_fovOuter / 100.0f;
        vp.midRate = midR[g_fovStrength];
        vp.outRate = g_fovStrength == 0 ? 5 : (g_vrsAdd ? (g_fovStrength == 1 ? 9 : 10) : 5);
        g_vrsMidRate = vp.midRate;
        g_vrsOutRate = vp.outRate;
        const bool had = g_vrsBuilt;
        void *img = vrxr::vrsBuild(eye, vp);
        if (eye == 1 || !had) g_vrsBuilt = img != nullptr || (g_vrsBuilt && vrxr::vrsImage(0) != nullptr);
        if (!had) logf("foveation: %s (%s, strength %d, sharp %d %%, blend to %d %%)", img ? "ON" : "image build failed", g_fovMode == 2 ? "tracked" : "fixed", g_fovStrength, g_fovInner, g_fovOuter);
    }
    g_vrsBuilt = vrxr::vrsImage(0) != nullptr && vrxr::vrsImage(1) != nullptr;
}

// ---- image dump (Shift + key left of 1) ----
static bool pngClsid(CLSID *out) {
    UINT n = 0, sz = 0;
    Gdiplus::GetImageEncodersSize(&n, &sz);
    if (!n || !sz) return false;
    std::vector<char> buf(sz);
    Gdiplus::ImageCodecInfo *ci = (Gdiplus::ImageCodecInfo *)buf.data();
    if (Gdiplus::GetImageEncoders(n, sz, ci) != Gdiplus::Ok) return false;
    for (UINT i = 0; i < n; i++)
        if (wcscmp(ci[i].MimeType, L"image/png") == 0) { *out = ci[i].Clsid; return true; }
    return false;
}

// Reads one eye texture back, halves it and writes a PNG. Returns true on success.
static bool dumpTexture(SDL_GPUTexture *tex, const std::string &path) {
    if (!tex || !g_device || g_eyeW < 2 || g_eyeH < 2) return false;
    const bool bgra = g_eyeFmt == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM || g_eyeFmt == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
    const bool rgba = g_eyeFmt == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM || g_eyeFmt == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
    if (!bgra && !rgba) { logf("dump: eye texture format %d is not supported by the dump", (int)g_eyeFmt); return false; }
    const Uint32 w = g_eyeW, h = g_eyeH;
    const Uint32 pitchPx = (((w * 4u) + 255u) & ~255u) / 4u;
    SDL_GPUTransferBufferCreateInfo tci;
    memset(&tci, 0, sizeof tci);
    tci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tci.size = pitchPx * 4u * h;
    SDL_GPUTransferBuffer *tb = g_real.SDL_CreateGPUTransferBuffer(g_device, &tci);
    if (!tb) return false;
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
            const Uint8 *px = (const Uint8 *)g_real.SDL_MapGPUTransferBuffer(g_device, tb, false);
            if (px) {
                const Uint32 ow = w / 2, oh = h / 2;
                std::vector<Uint8> out((size_t)ow * oh * 4);
                for (Uint32 y = 0; y < oh; y++)
                    for (Uint32 x = 0; x < ow; x++) {
                        unsigned acc[3] = {0, 0, 0};
                        for (int dy = 0; dy < 2; dy++)
                            for (int dx = 0; dx < 2; dx++) {
                                const Uint8 *q = px + (size_t)(2 * y + dy) * pitchPx * 4 + (size_t)(2 * x + dx) * 4;
                                const int r = rgba ? q[0] : q[2], g = q[1], b = rgba ? q[2] : q[0];
                                acc[0] += r; acc[1] += g; acc[2] += b;
                            }
                        Uint8 *o = &out[((size_t)y * ow + x) * 4];  // GDI+ 32bpp ARGB = B, G, R, A in memory
                        o[0] = (Uint8)(acc[2] / 4); o[1] = (Uint8)(acc[1] / 4); o[2] = (Uint8)(acc[0] / 4); o[3] = 255;
                    }
                g_real.SDL_UnmapGPUTransferBuffer(g_device, tb);
                ensureGdip();
                CLSID clsid;
                if (pngClsid(&clsid)) {
                    Gdiplus::Bitmap bmp((INT)ow, (INT)oh, (INT)(ow * 4), PixelFormat32bppARGB, out.data());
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
    snprintf(stamp, sizeof stamp, "%04d%02d%02d-%02d%02d%02d_%d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, ++seq);
    const std::string base = std::string(g_dir) + "vrprobe_dump_" + stamp;
    if (!g_eyeTex[0] || !g_eyeTex[1]) { logf("dump: no eye images yet"); return; }
    const bool l = dumpTexture(g_eyeTex[0], base + "_left.png");
    const bool r = dumpTexture(g_eyeTex[1], base + "_right.png");
    FILE *f = fopen((base + ".txt").c_str(), "wb");
    if (f) {
        fprintf(f, "vrprobe %s image dump %s\r\n", VR_VERSION, stamp);
        fprintf(f, "eye textures %ux%u fmt=%d, images written at half size (left %s, right %s)\r\n", g_eyeW, g_eyeH, (int)g_eyeFmt, l ? "ok" : "FAILED", r ? "ok" : "FAILED");
        fprintf(f, "xr ok=%d frame valid=%d dual=%d replay ok=%d current eye=%d mirror=%d world scale=%.3f game IPD preview=%.1f mm\r\n", g_xrOk, g_xrFrameValid, g_dual, g_replayOk, g_eye, g_mirror, g_xrScale, g_ipd * 1000.0f);
        fprintf(f, "match headset projection=%d\r\n", g_matchFov);
        fprintf(f, "foveation mode=%d image=%p inner=%d outer=%d strength=%d\r\n", g_fovMode, (void *)(g_vrsBuilt ? (uintptr_t)1 : (uintptr_t)0), g_fovInner, g_fovOuter, g_fovStrength);
        for (int i = 0; i < 2; i++) {
            const vrxr::Eye &e = vrxr::eye(i);
            fprintf(f, "eye %d (OpenXR LOCAL): pos %.4f %.4f %.4f  quat %.4f %.4f %.4f %.4f  tan L %.4f R %.4f U %.4f D %.4f\r\n", i, e.p[0], e.p[1], e.p[2], e.q[0], e.q[1], e.q[2], e.q[3], e.tanL, e.tanR, e.tanU, e.tanD);
            fprintf(f, "eye %d (game): offset in head frame %.4f %.4f %.4f  rendered frustum tanH %.4f tanV %.4f\r\n", i, g_xe[i].ev[0], g_xe[i].ev[1], g_xe[i].ev[2], g_xe[i].tanH, g_xe[i].tanV);
        }
        fclose(f);
    }
    logf("dump: saved vrprobe_dump_%s (left %s, right %s)", stamp, l ? "ok" : "failed", r ? "ok" : "failed");
}

// ---- screenshot (hotkey, Bindings tab) ----
// Reads one eye texture back at 1/div size as BGRA (the memory order GDI+ calls 32bpp ARGB).
static bool readEyeBGRA(SDL_GPUTexture *tex, int div, std::vector<Uint8> &out, Uint32 &ow, Uint32 &oh) {
    if (!tex || !g_device || g_eyeW < 4 || g_eyeH < 4) return false;
    const bool bgra = g_eyeFmt == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM || g_eyeFmt == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
    const bool rgba = g_eyeFmt == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM || g_eyeFmt == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
    if (!bgra && !rgba) { logf("screenshot: eye texture format %d is not supported", (int)g_eyeFmt); return false; }
    const Uint32 w = g_eyeW, h = g_eyeH;
    const Uint32 pitchPx = (((w * 4u) + 255u) & ~255u) / 4u;
    SDL_GPUTransferBufferCreateInfo tci;
    memset(&tci, 0, sizeof tci);
    tci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tci.size = pitchPx * 4u * h;
    SDL_GPUTransferBuffer *tb = g_real.SDL_CreateGPUTransferBuffer(g_device, &tci);
    if (!tb) return false;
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
            const Uint8 *px = (const Uint8 *)g_real.SDL_MapGPUTransferBuffer(g_device, tb, false);
            if (px) {
                const Uint32 d = (Uint32)div;
                ow = w / d;
                oh = h / d;
                out.assign((size_t)ow * oh * 4, 255);
                const unsigned n = d * d;
                for (Uint32 y = 0; y < oh; y++)
                    for (Uint32 x = 0; x < ow; x++) {
                        unsigned acc[3] = {0, 0, 0};
                        for (Uint32 dy = 0; dy < d; dy++)
                            for (Uint32 dx = 0; dx < d; dx++) {
                                const Uint8 *q = px + (size_t)(d * y + dy) * pitchPx * 4 + (size_t)(d * x + dx) * 4;
                                acc[0] += rgba ? q[0] : q[2]; acc[1] += q[1]; acc[2] += rgba ? q[2] : q[0];
                            }
                        Uint8 *o = &out[((size_t)y * ow + x) * 4];
                        o[0] = (Uint8)(acc[2] / n); o[1] = (Uint8)(acc[1] / n); o[2] = (Uint8)(acc[0] / n); o[3] = 255;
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
    if (!pngClsid(&clsid)) return false;
    Gdiplus::Bitmap bmp((INT)w, (INT)h, (INT)(w * 4), PixelFormat32bppARGB, (BYTE *)bgra);
    return bmp.Save(wide(path.c_str()).c_str(), &clsid, nullptr) == Gdiplus::Ok;
}

// What the headset shows: both eye images side by side in one PNG (screenshots\ next to the mod). With the VR menu open, the menu is saved too.
static void doScreenshot() {
    static int seq = 0;
    SYSTEMTIME st;
    GetLocalTime(&st);
    char stamp[64];
    snprintf(stamp, sizeof stamp, "%04d%02d%02d_%02d%02d%02d_%d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, ++seq);
    const std::string dir = std::string(g_dir) + "screenshots\\";
    CreateDirectoryA(dir.c_str(), nullptr);
    if (!g_eyeTex[0] || !g_eyeTex[1]) { logf("screenshot: no eye images yet"); return; }
    std::vector<Uint8> l, r;
    Uint32 lw = 0, lh = 0, rw = 0, rh = 0;
    bool ok = false;
    if (readEyeBGRA(g_eyeTex[0], g_shotDiv, l, lw, lh) && readEyeBGRA(g_eyeTex[1], g_shotDiv, r, rw, rh) && lw == rw && lh == rh) {
        std::vector<Uint8> both((size_t)lw * 2 * lh * 4);
        for (Uint32 y = 0; y < lh; y++) {
            memcpy(&both[(size_t)y * lw * 2 * 4], &l[(size_t)y * lw * 4], (size_t)lw * 4);
            memcpy(&both[((size_t)y * lw * 2 + lw) * 4], &r[(size_t)y * lw * 4], (size_t)lw * 4);
        }
        const std::string path = dir + "DirtTownVR_" + stamp + ".png";
        ok = savePng(path, both.data(), lw * 2, lh);
        logf("screenshot: %s (%ux%u, left eye | right eye) %s", path.c_str(), lw * 2, lh, ok ? "saved" : "FAILED");
    } else logf("screenshot: reading the eye images failed");
    if (g_panelOpen && !g_panelPix.empty()) {
        std::vector<Uint8> m(g_panelPix.size());
        for (size_t i = 0; i + 3 < m.size(); i += 4) { m[i] = g_panelPix[i + 2]; m[i + 1] = g_panelPix[i + 1]; m[i + 2] = g_panelPix[i]; m[i + 3] = 255; }
        const std::string path = dir + "DirtTownVR_" + stamp + "_menu.png";
        logf("screenshot: VR menu %s %s", path.c_str(), savePng(path, m.data(), PANEL_W, PANEL_H) ? "saved" : "FAILED");
    }
    MessageBeep(ok ? MB_ICONASTERISK : MB_ICONHAND);
}

// Elevation check: -1 unknown, 0 normal, 1 elevated. A process we cannot even open from a normal one is elevated (access denied).
static int dgElevation(HANDLE proc, bool *denied) {
    if (denied) *denied = false;
    HANDLE tok = nullptr;
    if (!OpenProcessToken(proc, TOKEN_QUERY, &tok)) {
        if (denied && GetLastError() == ERROR_ACCESS_DENIED) *denied = true;
        return -1;
    }
    TOKEN_ELEVATION te{};
    DWORD n = 0;
    const int r = GetTokenInformation(tok, TokenElevation, &te, sizeof te, &n) ? (te.TokenIsElevated ? 1 : 0) : -1;
    CloseHandle(tok);
    return r;
}

// Windows compatibility settings of the game's exe (right-click > Properties > Compatibility): "Run this program as an administrator" and
// "Disable fullscreen optimizations" live in the AppCompatFlags\Layers registry key, under the exe's full path.
static void logCompat() {
    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    char nm[MAX_PATH * 3] = {0};
    WideCharToMultiByte(CP_UTF8, 0, exe, -1, nm, sizeof nm, nullptr, nullptr);
    bool any = false;
    const struct { HKEY root; const char *label; } roots[2] = {{HKEY_CURRENT_USER, "this user"}, {HKEY_LOCAL_MACHINE, "all users"}};
    for (int i = 0; i < 2; i++) {
        wchar_t val[512] = {0};
        DWORD sz = sizeof val;
        if (RegGetValueW(roots[i].root, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers", exe, RRF_RT_REG_SZ, nullptr, val, &sz) != ERROR_SUCCESS) continue;
        any = true;
        std::wstring v(val);
        for (auto &c : v) c = (wchar_t)towupper(c);
        char vv[512];
        WideCharToMultiByte(CP_UTF8, 0, val, -1, vv, sizeof vv, nullptr, nullptr);
        logf("compatibility settings (%s) for %s: \"%s\"", roots[i].label, nm, vv);
        logf("  run as administrator: %s", v.find(L"RUNASADMIN") != std::wstring::npos ? "YES (set in the exe's Compatibility tab)" : "no");
        logf("  fullscreen optimizations: %s", v.find(L"DISABLEDXMAXIMIZEDWINDOWEDMODE") != std::wstring::npos ? "DISABLED" : "enabled");
    }
    if (!any) logf("compatibility settings for %s: none (not forced to run as administrator, fullscreen optimizations enabled)", nm);
}

// Writes to vrprobe.log whether the game, Steam and SteamVR run as administrator. A mix (for example an elevated game with a normal
// SteamVR, or the reverse) can stop an app from connecting to SteamVR properly.
static void logElevation(const char *when) {
    bool d = false;
    const int me = dgElevation(GetCurrentProcess(), &d);
    logf("elevation (%s): game process %s", when, me == 1 ? "RUNS AS ADMINISTRATOR" : (me == 0 ? "normal" : "unknown"));
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    static const char *names[] = {"steam.exe", "steamwebhelper.exe", "vrserver.exe", "vrcompositor.exe", "vrmonitor.exe", "vrdashboard.exe", "vrstartup.exe", "DirtTown vr launcher.exe"};
    int others[3] = {0, 0, 0};  // count of normal / elevated / unknown among the ones found
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof pe;
    bool seen[8] = {false, false, false, false, false, false, false, false};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        for (int i = 0; i < 8; i++) {
            char nm[64];
            WideCharToMultiByte(CP_UTF8, 0, pe.szExeFile, -1, nm, sizeof nm, nullptr, nullptr);
            if (_stricmp(nm, names[i]) != 0 || seen[i]) continue;
            seen[i] = true;
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            bool denied = false;
            int el = -1;
            if (h) { el = dgElevation(h, &denied); CloseHandle(h); }
            else if (GetLastError() == ERROR_ACCESS_DENIED) denied = true;
            if (el < 0 && denied && me == 0) el = 1;  // a normal process cannot open an elevated one
            logf("  %s (pid %lu): %s", names[i], (unsigned long)pe.th32ProcessID, el == 1 ? "ADMINISTRATOR" : (el == 0 ? "normal" : "unknown"));
            others[el == 1 ? 1 : (el == 0 ? 0 : 2)]++;
        }
    }
    CloseHandle(snap);
    if (me >= 0 && ((me == 1 && others[0] > 0) || (me == 0 && others[1] > 0)))
        logf("  WARNING: elevation levels differ between the game and Steam / SteamVR. Run all of them the same way (normally none as administrator).");
}

static void tfBegin();
static void sprayLogPoll();
static void maybeInitXr() {  // called without the lock, after the eye textures exist
    if (g_flatOnly) return;
    if (g_xrTried || !g_device || !g_eyeTex[0] || !g_realMod) return;
    g_xrTried = true;
    if (!g_isD3D12) { logf("xr: game is not using Direct3D 12; OpenXR output disabled"); return; }
    g_vrGetDevice = (PFN_VR_Ptr)GetProcAddress(g_realMod, "SDLVR_D3D12_GetDevice");
    g_vrGetQueue = (PFN_VR_Ptr)GetProcAddress(g_realMod, "SDLVR_D3D12_GetQueue");
    g_vrGetTexRes = (PFN_VR_Ptr)GetProcAddress(g_realMod, "SDLVR_D3D12_GetTextureResource");
    g_vrsSet = (PFN_VrsSet)GetProcAddress(g_realMod, "SDLVR_D3D12_SetShadingRateImage");
    logf("xr: foveation export SDLVR_D3D12_SetShadingRateImage=%p%s", (void *)g_vrsSet, g_vrsSet ? "" : " (SDL3_real.dll is from an older build; foveation unavailable)");
    logf("xr: SDLVR exports in SDL3_real.dll: GetDevice=%p GetQueue=%p GetTextureResource=%p", (void *)g_vrGetDevice,
         (void *)g_vrGetQueue, (void *)g_vrGetTexRes);
    if (!g_vrGetDevice || !g_vrGetQueue || !g_vrGetTexRes) {
        logf("xr: SDL3_real.dll lacks the SDLVR_D3D12_* exports (it was not built from the patched SDL); "
             "OpenXR output disabled, side-by-side preview only");
        return;
    }
    vrxr::setLogger(xrLogSink);
    gamecam::setLogger(xrLogSink);
    vrxr::setLoadingScreen(loadingRender, g_loadScr);
    CloseHandle(CreateThread(nullptr, 0, [](void *) -> DWORD { for (;;) { sprayLogPoll(); Sleep(25); } }, nullptr, 0, nullptr));  // v1.1.0: run log follower
    vrxr::setBackend(iniF("backend_openvr", 0.0f) > 0.5f ? 1 : 0);
    logElevation("at VR start");
    logCompat();
    g_xrOk = vrxr::init(g_vrGetDevice(g_device), g_vrGetQueue(g_device));
    if (!g_xrOk) { logf("xr: init failed; staying in side-by-side preview mode"); return; }
    logf("xr: backend in use: %s", vrxr::backend() ? "OpenVR" : "OpenXR");
    logf("xr: OpenXR bridge initialised. Put on the headset; %s = recenter, %s = VR menu", vkToText(g_keyRecenter).c_str(), vkToText(g_keyPanel).c_str());
    applyRenderScale();  // v1.0.19: the headset's size is known now
    xrFrameStart();
    tfBegin();
}

// Called right after the game's swapchain-presenting command buffer was submitted.
static LARGE_INTEGER g_perfT0;
static unsigned g_perfFrames = 0;
static double g_perfWait = 0.0;
static bool g_presetDone = false;

static void setPresentMode(SDL_GPUPresentMode pm, const char *why) {
    if (!g_device || !g_window) return;
    const SDL_GPUTextureFormat f = g_real.SDL_GetGPUSwapchainTextureFormat(g_device, g_window);
    SDL_GPUSwapchainComposition comp = SDL_GPU_SWAPCHAINCOMPOSITION_SDR;
    if (f == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB || f == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB) comp = SDL_GPU_SWAPCHAINCOMPOSITION_SDR_LINEAR;
    else if (f != SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM && f != SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM) return;
    if (!g_real.SDL_WindowSupportsGPUPresentMode(g_device, g_window, pm)) { logf("present mode %d not supported (%s)", (int)pm, why); return; }
    const bool ok = g_real.SDL_SetGPUSwapchainParameters(g_device, g_window, comp, pm);
    logf("present mode %d (%s): %s", (int)pm, why, ok ? "ok" : "failed");
}
static void forceImmediatePresent() {  // the headset paces the game; a vsynced mirror window would double-wait
    g_presetDone = true;
    if (!g_forceImmediate || !g_device || !g_window) return;
    const SDL_GPUTextureFormat f = g_real.SDL_GetGPUSwapchainTextureFormat(g_device, g_window);
    SDL_GPUSwapchainComposition comp = SDL_GPU_SWAPCHAINCOMPOSITION_SDR;
    if (f == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB || f == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB)
        comp = SDL_GPU_SWAPCHAINCOMPOSITION_SDR_LINEAR;
    else if (f != SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM && f != SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM) {
        logf("present mode: unusual swapchain format %d, leaving it alone", (int)f);
        return;
    }
    if (!g_real.SDL_WindowSupportsGPUPresentMode(g_device, g_window, SDL_GPU_PRESENTMODE_IMMEDIATE)) {
        logf("present mode: IMMEDIATE not supported, mirror stays vsynced");
        return;
    }
    const bool ok = g_real.SDL_SetGPUSwapchainParameters(g_device, g_window, comp, SDL_GPU_PRESENTMODE_IMMEDIATE);
    logf("present mode: IMMEDIATE (so the desktop window does not add a second vsync wait): %s", ok ? "ok" : "failed");
}

// ---- frame timing: where the time of a frame goes (game CPU, the mod, GPU) ----
static double qpcNow() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return (double)q.QuadPart; }
static double qpcToMs(double d) { static double f = 0; if (f == 0) { LARGE_INTEGER q; QueryPerformanceFrequency(&q); f = (double)q.QuadPart; } return d * 1000.0 / f; }
static unsigned long long g_tfN = 0;     // frame counter for timing (frame begins when the headset releases the game)
static double g_tfStart = 0;              // QPC when this frame's CPU work began
static double g_tfAcq = 0, g_tfSub = 0, g_tfRep = 0;  // ms spent this frame in swapchain acquire, SDL submit, right-eye replay
struct TfRec { unsigned long long n = ~0ull; float cpu, acq, sub, rep, modEnd, wait; unsigned draws, ops; float head; int veh; float ef[5]; float dt; int menu; float copy, copyKb, gwait; };
// v1.0.32: the game thread's time in the part-row copy (transfer buffer unmap) and in its own GPU waits (SDL_WaitForGPUFences /
// SDL_WaitForGPUIdle, e.g. the soil readback), this frame. Both run on the game thread, inside "cpu".
static double g_tfCopy = 0, g_tfCopyB = 0, g_tfGWait = 0;
static unsigned g_tfGWaitN = 0;
static double g_efLast[5] = {0, 0, 0, 0, 0};  // the last vrxr::endFrame split (see vrxr::endFrameTimes)
static TfRec g_tfRing[16];
static FILE *g_tfCsv = nullptr;
static int g_tfLines = 0;
struct TfAcc { int n = 0, gn = 0, cpuOver = 0, gpuOver = 0, frameOver = 0; double cpu = 0, cpuMax = 0, acq = 0, sub = 0, rep = 0, modEnd = 0, ef[5] = {0, 0, 0, 0, 0}, efMax[5] = {0, 0, 0, 0, 0}, gpu = 0, gpuMax = 0, busy = 0, after = 0, afterMax = 0, copy = 0, copyMax = 0, copyKb = 0, gwait = 0, gwaitMax = 0; unsigned gwaitN = 0; };
static TfAcc g_tfAcc;
static void tfBegin() {  // the headset released the game: a new frame's CPU work starts now
    g_tfN++;
    const double now = qpcNow(), P = vrxr::displayPeriodMs();
    if (g_tfStart > 0 && P > 1.0 && qpcToMs(now - g_tfStart) > 1.5 * P) g_tfAcc.frameOver++;  // a headset frame was missed
    g_tfStart = now;
    g_tfAcq = g_tfSub = g_tfRep = 0;
    g_tfCopy = g_tfCopyB = g_tfGWait = 0;
    vrxr::gpuMark(0, g_tfN);
}
static void tfPoll(double P) {  // finished GPU frames: write their row, add them to the per-second summary
    vrxr::GpuTime gt;
    while (vrxr::gpuPoll(gt)) {
        const TfRec &r = g_tfRing[gt.frame % 16];
        if (r.n != gt.frame) continue;
        const float gpu = (float)qpcToMs(gt.endQpc - gt.startQpc);
        const float busy = (float)std::fmax(0.0, qpcToMs(gt.startQpc - gt.markQpc[0]));  // GPU still working on earlier frames when this one began
        const float after = (float)qpcToMs(gt.endQpc - gt.markQpc[1]);                  // GPU finished this long after the CPU submitted the last work
        TfAcc &a = g_tfAcc;
        a.gn++;
        a.gpu += gpu; a.gpuMax = std::fmax(a.gpuMax, (double)gpu);
        g_hudGpuMs += 0.1f * (gpu - g_hudGpuMs);
        a.busy += busy;
        a.after += after; a.afterMax = std::fmax(a.afterMax, (double)after);
        if (P > 1.0 && gpu > P) a.gpuOver++;
        if (g_tfCsv && g_tfLines < 200000) {
            fprintf(g_tfCsv, "%llu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%u,%u,%.1f,%d,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%d,%.3f,%.0f,%.3f\n", gt.frame, r.cpu, r.acq, r.sub, r.rep, r.modEnd, r.wait, gpu, busy,
                    after, r.draws, r.ops, r.head, r.veh, r.ef[0], r.ef[1], r.ef[2], r.ef[3], r.ef[4], r.dt, r.menu, r.copy, r.copyKb, r.gwait);
            if ((++g_tfLines % 90) == 0) fflush(g_tfCsv);
        }
    }
}
static void tfSummary(double P) {  // once per perf log line
    TfAcc &a = g_tfAcc;
    if (a.n == 0) return;
    const double n = a.n, gn = a.gn > 0 ? a.gn : 1;
    const double cpu = a.cpu / n, gpu = a.gpu / gn, after = a.after / gn;
    const char *verdict = "headroom";
    if (a.frameOver > 0 || cpu > 0.9 * P || gpu > 0.9 * P) {
        if (after > 0.35 * P && gpu > 0.8 * P) verdict = "GPU-bound (the GPU is still busy long after the CPU is done)";
        else if (cpu > 0.85 * P) verdict = "CPU-bound (the game thread needs most of the frame)";
        else verdict = "at the limit (mixed)";
    }
    logf("timing: cpu %.1f ms (max %.1f) = acquire %.1f + submit %.1f + right-eye replay %.1f + vr end %.1f + game; gpu %.1f ms (max %.1f), gpu busy with older frames %.1f, gpu done %.1f ms after cpu (max %.1f); "
         "over %.1f ms: cpu %d, gpu %d, missed %d of %d frames -> %s",
         cpu, a.cpuMax, a.acq / n, a.sub / n, a.rep / n, a.modEnd / n, gpu, a.gpuMax, a.busy / gn, after, a.afterMax, P, a.cpuOver, a.gpuOver, a.frameOver, a.n, verdict);
    logf("timing: game thread extras (avg / max ms per frame): game's own GPU waits %.2f / %.2f (%u calls), part-row copy %.2f / %.2f (%.0f KB)",
         a.gwait / n, a.gwaitMax, a.gwaitN, a.copy / n, a.copyMax, a.copyKb / n);
    logf("timing: vr end split (avg / max ms): swapchain acquire+wait %.1f / %.1f, waiting for the GPU (command allocator) %.1f / %.1f, release %.1f / %.1f, xrEndFrame %.1f / %.1f, whole hand-off %.1f / %.1f",
         a.ef[0] / n, a.efMax[0], a.ef[1] / n, a.efMax[1], a.ef[2] / n, a.efMax[2], a.ef[3] / n, a.efMax[3], a.ef[4] / n, a.efMax[4]);
    a = TfAcc();
}
static void tfEnd(double tEntry, double tBeforeWait, double P) {  // called when the frame was submitted, before the headset wait
    const unsigned long long n = g_tfN;
    TfRec &r = g_tfRing[n % 16];
    r.n = n;
    r.cpu = (float)qpcToMs(tEntry - g_tfStart);
    r.acq = (float)g_tfAcq; r.sub = (float)g_tfSub; r.rep = (float)g_tfRep;
    r.modEnd = (float)qpcToMs(tBeforeWait - tEntry);
    g_hudCpuMs += 0.1f * (r.cpu + r.modEnd - g_hudCpuMs);
    r.dt = g_hudLastDt;
    r.menu = g_panelOpen ? 1 : (g_perfHud ? 2 : 0);
    r.wait = (float)vrxr::waitMs();
    r.draws = g_tfDraws; r.ops = g_tfOps;
    r.head = std::atan2(-g_xe[0].Q[2], g_xe[0].Q[8]) * 57.29578f;
    r.veh = g_inVeh ? 1 : 0;
    r.copy = (float)g_tfCopy; r.copyKb = (float)(g_tfCopyB / 1024.0); r.gwait = (float)g_tfGWait;
    for (int i = 0; i < 5; i++) r.ef[i] = (float)g_efLast[i];
    TfAcc &a = g_tfAcc;
    a.n++;
    a.cpu += r.cpu; a.cpuMax = std::fmax(a.cpuMax, (double)r.cpu);
    a.acq += r.acq; a.sub += r.sub; a.rep += r.rep; a.modEnd += r.modEnd;
    a.copy += r.copy; a.copyMax = std::fmax(a.copyMax, (double)r.copy); a.copyKb += r.copyKb;
    a.gwait += r.gwait; a.gwaitMax = std::fmax(a.gwaitMax, (double)r.gwait); a.gwaitN += g_tfGWaitN; g_tfGWaitN = 0;
    for (int i = 0; i < 5; i++) { a.ef[i] += r.ef[i]; a.efMax[i] = std::fmax(a.efMax[i], (double)r.ef[i]); }
    if (P > 1.0 && r.cpu + r.modEnd > P) a.cpuOver++;
    if (!g_tfCsv && g_diag) {
        char path[MAX_PATH + 40];
        snprintf(path, sizeof path, "%svrprobe_perf.csv", g_dir);
        g_tfCsv = fopen(path, "w");
        if (g_tfCsv) fprintf(g_tfCsv, "frame,cpu_ms,acquire_ms,submit_ms,replay_ms,vr_end_ms,prev_wait_ms,gpu_ms,gpu_busy_before_ms,gpu_done_after_cpu_ms,draws,replay_ops,head_yaw,in_vehicle,xr_acquire_ms,xr_alloc_wait_ms,xr_release_ms,xr_endframe_ms,xr_end_total_ms,frame_interval_ms,menu_or_overlay,part_copy_ms,part_copy_kb,game_gpu_wait_ms\n");
    }
}

static void perfTick() {    LARGE_INTEGER now, fq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&fq);
    static LARGE_INTEGER last{};
    if (last.QuadPart) hudFrame((double)(now.QuadPart - last.QuadPart) * 1000.0 / (double)fq.QuadPart);
    last = now;
    if (!g_perfT0.QuadPart) { g_perfT0 = now; return; }
    g_perfFrames++;
    g_perfWait += vrxr::waitMs();
    const double dt = (double)(now.QuadPart - g_perfT0.QuadPart) / (double)fq.QuadPart;
    if (dt >= 1.0) {
        g_fps = (float)(g_perfFrames / dt);
        g_waitAvg = (float)(g_perfWait / g_perfFrames);
        if (g_frame % 5 < 2 || g_frame < 600)
            logf("input: PollEvent=%u mouse_motion_events=%u GetRelativeMouseState=%u (nonzero %u) GetMouseState=%u", g_inPoll,
                 g_inMotion, g_inRelCalls, g_inRelNonzero, g_inMouseState);
        g_inPoll = g_inMotion = g_inRelCalls = g_inRelNonzero = g_inMouseState = 0;
        if (g_frame % 5 < 2 || g_frame < 600)
            logf("perf: %.1f game fps (each eye %.1f), headset wait %.1f ms/frame, frame %.1f ms", g_fps, g_dual ? g_fps : g_fps * 0.5f,
                 g_waitAvg, 1000.0 / (g_fps > 0 ? g_fps : 1));
        if (g_frame % 5 < 2 || g_frame < 600) tfSummary(vrxr::displayPeriodMs());
        g_perfT0 = now;
        g_perfFrames = 0;
        g_perfWait = 0.0;
    }
}

static void flatApply(bool on) {
    g_flat = on;
    g_stereo = !on;
    g_fpSkip = false;
    if (on) {
        g_xrFrameValid = false;
        if (g_panelOpen) { g_panelOpen = false; g_panelDirty = true; saveSettings(); }
        g_dual = false;
    }
    vrxr::setLoadingEnabled(on || g_loadScr);
    applyRenderScale();  // flat: 100 %; back in VR: the render scale setting
    if (on) setPresentMode((SDL_GPUPresentMode)g_gamePresent, "flat mode, as the game asked");
    else if (g_forceImmediate) setPresentMode(SDL_GPU_PRESENTMODE_IMMEDIATE, "VR mode");
    logf("flat mode: %s", on ? "ON (playing on the monitor; the VR / flat key or button returns to VR, the VR menu key shows the SimHub / FFB menu on the monitor)" : "OFF (back in VR)");
}

// v0.10.3 flat edition, once per frame: the parts of the VR frame step that read the game (cab tracking, SimHub, controllers and
// force feedback), the live settings reload, and a status file the launcher shows.
static void flatOnlyFrame() {
    clockFrame();
    { Lock l; labFrame(); simUpdate(); }
    memset(g_lockDbg, 0, sizeof g_lockDbg);
    controllersStep();
    static ULONGLONG next = 0;
    const ULONGLONG now = GetTickCount64();
    if (now < next) return;
    next = now + 500;
    static FILETIME seen = {0, 0};
    WIN32_FILE_ATTRIBUTE_DATA ad;
    if (GetFileAttributesExA(iniPath().c_str(), GetFileExInfoStandard, &ad)) {
        if (seen.dwLowDateTime | seen.dwHighDateTime) {
            if (CompareFileTime(&ad.ftLastWriteTime, &seen) != 0) {
                const bool s0 = g_simOn, f0 = g_ffbOn;
                loadSimFfb();
                logf("settings: SimHub / force feedback settings reloaded (SimHub %s, force feedback %s, wheel %d %%, joystick %d %%)%s", g_simOn ? "on" : "off",
                     g_ffbOn ? "on" : "off", g_ffbGain, g_ffbStickPct, (s0 != g_simOn || f0 != g_ffbOn) ? " - switched" : "");
            }
        }
        seen = ad.ftLastWriteTime;
    }
    const std::string req = std::string(g_dir) + "vrprobe_ffbtest.req";
    if (GetFileAttributesA(req.c_str()) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileA(req.c_str());
        g_ffbTestMs = g_ffbOn ? GetTickCount64() : 0;
        logf("ffb: test %s (launcher)", g_ffbOn ? "started" : "not started: force feedback is off");
    }
    if (FILE *f = fopen((std::string(g_dir) + "vrprobe_status.txt").c_str(), "w")) {
        const int v = vehEffective();
        fprintf(f, "simhub=%d\nin_vehicle=%d\nvehicle=%s\nffb=%s\ntest=%d\n", g_simStatus, vehCtl() ? 1 : 0, v >= 0 ? vehName(v) : "-", g_ffbStatus, g_ffbTestMs ? 1 : 0);
        fclose(f);
    }
}

// ---------------------------------------------------------------------------------------------------------------------------
// v1.0.28: spray can aim marker. The game sprays along its own camera's centre line from its own camera, not from where you see
// (see aim_math.h), so its crosshair on the HUD panel misleads. Each frame the mod reads the left eye's depth buffer at 64 points
// along that line (a small compute pass, 2-3 frames behind), finds where the line meets the scene and draws a ring there.
// The spray can is known from the game's own log ("tick N belt spray" when it is taken in hand, "belt none" / another tool after).
// ---------------------------------------------------------------------------------------------------------------------------
static void aimCapture(void *depth, Uint32 w, Uint32 h) {  // eye 0's scene camera block was just patched: its matrix and depth target
    if (g_aimCapFrame == g_frame) return;
    g_aimCapFrame = g_frame;
    memcpy(g_aimM, g_Mnew, sizeof g_aimM);
    memcpy(g_aimF, g_fpFw, sizeof g_aimF);
    memcpy(g_aimCam, g_fpCam, sizeof g_aimCam);
    g_aimDepth = depth;
    g_aimTW = w;
    g_aimTH = h;
}

static void sprayLogPoll() {  // follows the game's run log for the tool in hand
    static std::wstring path;
    static long long pos = -1;
    static bool caughtUp = false;
    static ULONGLONG next = 0;
    const ULONGLONG now = GetTickCount64();
    if (now < next) return;
    next = now + 50;
    if (path.empty()) {
        next = now + 2000;
        const wchar_t *ad = _wgetenv(L"APPDATA");
        if (!ad) return;
        FILE *f = _wfopen((std::wstring(ad) + L"\\Dirt Town\\dirttown.log").c_str(), L"rb");
        if (!f) return;
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            if (strncmp(line, "run log: ", 9) != 0) continue;
            std::string p(line + 9);
            while (!p.empty() && (p.back() == '\n' || p.back() == '\r')) p.pop_back();
            const int n = MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, nullptr, 0);
            if (n > 1) { path.resize(n - 1); MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, &path[0], n); }
            break;
        }
        fclose(f);
        if (path.empty()) return;
        logf("run log: following the game's run log (tool in hand, loading)");
        next = now;
    }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz;
    if (GetFileSizeEx(h, &sz)) {
        if (pos < 0 || sz.QuadPart < pos) pos = 0;
        if (sz.QuadPart > pos) {
            std::string buf((size_t)std::min<long long>(sz.QuadPart - pos, 1 << 20), '\0');
            LARGE_INTEGER at;
            at.QuadPart = pos;
            DWORD got = 0;
            if (SetFilePointerEx(h, at, nullptr, FILE_BEGIN) && ReadFile(h, &buf[0], (DWORD)buf.size(), &got, nullptr)) {
                buf.resize(got);
                const size_t lastNl = buf.rfind('\n');
                const bool atEnd = pos + (long long)got >= sz.QuadPart, catchUp = !atEnd || !caughtUp;  // catchUp: reading what the game wrote before
                if (lastNl != std::string::npos) {
                    pos += (long long)lastNl + 1;
                    size_t a = 0;
                    while (a <= lastNl) {
                        const size_t b = buf.find('\n', a);
                        const std::string ln = buf.substr(a, b - a);
                        a = b + 1;
                        if ((ln.find(" row(s) from ") != std::string::npos && ln.find("recipe") != std::string::npos) ||
                            (ln.compare(0, 6, "save: ") == 0 && ln.find(" was made on ") != std::string::npos)) {
                            if (!g_ldHold && g_loadScr && !g_flat) {
                                g_ldSiteDone = false;
                                g_ldT0 = GetTickCount64();
                                g_ldHold = true;
                                vrxr::setLoadingHold(true);
                                logf("loading screen: the game started loading a site; holding the VR loading screen");
                            }
                            continue;
                        }
                        if (ln.compare(0, 6, "site '") == 0 && ln.find("' loaded in ") != std::string::npos) {
                            if (g_ldHold && !g_ldSiteDone) { g_ldDoneT = GetTickCount64(); g_ldSiteDone = true; logf("loading screen: %s", ln.substr(0, 120).c_str()); }
                            continue;
                        }
                        const size_t k = ln.find(" belt ");
                        if (ln.compare(0, 5, "tick ") != 0 || k == std::string::npos) continue;
                        size_t e = k + 6;
                        while (e < ln.size() && (isalnum((unsigned char)ln[e]) || ln[e] == '_')) e++;
                        if (e < ln.size() && ln[e] == ':') continue;  // a note about the tool, not a change
                        const bool spray = ln.compare(k + 6, e - (k + 6), "spray") == 0;
                        if (spray != g_sprayHeld) { g_sprayHeld = spray; logf("aim marker: spray can %s (%s)", spray ? "in hand" : "put away", ln.substr(k + 1, e - k - 1).c_str()); }
                    }
                }
                if (catchUp && g_ldHold && g_ldSiteDone) { g_ldHold = false; vrxr::setLoadingHold(false); }  // an old load, already over
                if (atEnd) caughtUp = true;
            }
        }
    }
    CloseHandle(h);
}

static bool aimInitGpu() {
    if (g_aimInit) return g_aimInit > 0;
    g_aimInit = -1;
    if (!g_device || !(g_real.SDL_GetGPUShaderFormats(g_device) & SDL_GPU_SHADERFORMAT_DXIL)) { logf("aim marker: needs Direct3D 12 (DXIL shaders); off"); return false; }
    SDL_GPUComputePipelineCreateInfo pc;
    memset(&pc, 0, sizeof pc);
    pc.code = g_aimDepthDxil;
    pc.code_size = sizeof g_aimDepthDxil;
    pc.entrypoint = "main";
    pc.format = SDL_GPU_SHADERFORMAT_DXIL;
    pc.num_samplers = 1;
    pc.num_readwrite_storage_buffers = 1;
    pc.num_uniform_buffers = 1;
    pc.threadcount_x = 64;
    pc.threadcount_y = 1;
    pc.threadcount_z = 1;
    g_aimPipe = g_real.SDL_CreateGPUComputePipeline(g_device, &pc);
    SDL_GPUBufferCreateInfo bc;
    memset(&bc, 0, sizeof bc);
    bc.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
    bc.size = aim::kSamples * 4;
    g_aimBuf = g_real.SDL_CreateGPUBuffer(g_device, &bc);
    SDL_GPUSamplerCreateInfo sc;
    memset(&sc, 0, sizeof sc);
    sc.min_filter = sc.mag_filter = SDL_GPU_FILTER_NEAREST;
    sc.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    sc.address_mode_u = sc.address_mode_v = sc.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    g_aimSmp = g_real.SDL_CreateGPUSampler(g_device, &sc);
    bool ok = g_aimPipe && g_aimBuf && g_aimSmp;
    for (AimSlot &sl : g_aimSlot) {
        SDL_GPUTransferBufferCreateInfo tc;
        memset(&tc, 0, sizeof tc);
        tc.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        tc.size = aim::kSamples * 4;
        sl.tb = g_real.SDL_CreateGPUTransferBuffer(g_device, &tc);
        ok = ok && sl.tb;
    }
    logf("aim marker: depth reader %s%s", ok ? "ready" : "FAILED: ", ok ? "" : g_real.SDL_GetError());
    if (ok) {  // the ring: yellow with a dark rim, and a centre dot
        const int N = 64;
        g_aimPix.assign(N * N * 4, 0);
        for (int y = 0; y < N; y++)
            for (int x = 0; x < N; x++) {
                const float dx = x + 0.5f - N / 2.0f, dy = y + 0.5f - N / 2.0f, r = std::sqrt(dx * dx + dy * dy);
                const float ring = clampf(1.0f - std::fabs(r - 25.0f) / 3.5f, 0.0f, 1.0f), rim = clampf(1.0f - std::fabs(r - 25.0f) / 5.5f, 0.0f, 1.0f);
                const float dot = clampf(3.5f - r, 0.0f, 1.0f), dotRim = clampf(5.5f - r, 0.0f, 1.0f);
                const float col = std::fmax(ring, dot), a = std::fmax(rim, dotRim);
                unsigned char *px = &g_aimPix[(y * N + x) * 4];
                px[0] = (unsigned char)(255 * col); px[1] = (unsigned char)(215 * col); px[2] = (unsigned char)(40 * col);
                px[3] = (unsigned char)(255 * a);
            }
    }
    g_aimInit = ok ? 1 : -1;
    return ok;
}

static bool aimWanted() {
    return g_aimMode > 0 && (g_aimMode == 2 || g_sprayHeld) && g_xrOk && !g_flat && !g_inVeh && !g_panelOpen && g_window &&
           g_real.SDL_GetWindowRelativeMouseMode(g_window);
}

static void aimStep() {
    if (!g_aimInit && !aimWanted()) return;
    if (!aimInitGpu()) return;
    for (AimSlot &sl : g_aimSlot) {  // finished reads
        if (!sl.fence || !g_real.SDL_QueryGPUFence(g_device, sl.fence)) continue;
        g_real.SDL_ReleaseGPUFence(g_device, sl.fence);
        sl.fence = nullptr;
        const float *rd = (const float *)g_real.SDL_MapGPUTransferBuffer(g_device, sl.tb, false);
        if (!rd) continue;
        float read[aim::kSamples];
        memcpy(read, rd, sizeof read);
        g_real.SDL_UnmapGPUTransferBuffer(g_device, sl.tb);
        const float d = aim::findHit(sl.smp, read);
        if (d > 0.0f) { g_aimHitD = d; g_aimHitFrame = g_frame; g_aimHits++; } else g_aimMisses++;
    }
    if (!aimWanted() || g_aimCapFrame != g_frame || !g_aimDepth) return;
    {   // the depth target must be readable (made so at creation)
        auto it = g_tex.find(g_aimDepth);
        if (it == g_tex.end() || !(it->second.usage & SDL_GPU_TEXTUREUSAGE_SAMPLER)) {
            static int nLog = 0;
            if (nLog++ < 3) logf("aim marker: the scene's depth buffer was made before the mod could make it readable (restart the game)");
            return;
        }
    }
    AimSlot *sl = nullptr;
    for (AimSlot &x : g_aimSlot) if (!x.fence) { sl = &x; break; }
    if (!sl) return;
    float start = 0.4f;  // start past the character (in third person the line passes it)
    if (g_fpHave) {
        float d2 = 0;
        for (int j = 0; j < 3; j++) { const float d = g_fpWorld[j] - g_aimCam[j]; d2 += d * d; }
        start = std::fmax(start, std::sqrt(d2) + 0.4f);
    }
    aim::buildSamples(g_aimM, g_aimF, start, 80.0f, (float)g_aimTW, (float)g_aimTH, sl->smp);
    float pts[aim::kSamples * 2];
    for (int i = 0; i < aim::kSamples; i++) { pts[2 * i] = sl->smp.px[i]; pts[2 * i + 1] = sl->smp.py[i]; }
    SDL_GPUCommandBuffer *cmd = g_real.SDL_AcquireGPUCommandBuffer(g_device);
    if (!cmd) return;
    g_real.SDL_PushGPUComputeUniformData(cmd, 0, pts, sizeof pts);
    SDL_GPUStorageBufferReadWriteBinding sb;
    memset(&sb, 0, sizeof sb);
    sb.buffer = g_aimBuf;
    sb.cycle = true;
    SDL_GPUComputePass *cp = g_real.SDL_BeginGPUComputePass(cmd, nullptr, 0, &sb, 1);
    if (cp) {
        g_real.SDL_BindGPUComputePipeline(cp, g_aimPipe);
        SDL_GPUTextureSamplerBinding tsb;
        tsb.texture = (SDL_GPUTexture *)g_aimDepth;
        tsb.sampler = g_aimSmp;
        g_real.SDL_BindGPUComputeSamplers(cp, 0, &tsb, 1);
        g_real.SDL_DispatchGPUCompute(cp, 1, 1, 1);
        g_real.SDL_EndGPUComputePass(cp);
    }
    SDL_GPUCopyPass *cpy = g_real.SDL_BeginGPUCopyPass(cmd);
    if (cpy) {
        SDL_GPUBufferRegion src;
        src.buffer = g_aimBuf;
        src.offset = 0;
        src.size = aim::kSamples * 4;
        SDL_GPUTransferBufferLocation dst;
        dst.transfer_buffer = sl->tb;
        dst.offset = 0;
        g_real.SDL_DownloadFromGPUBuffer(cpy, &src, &dst);
        g_real.SDL_EndGPUCopyPass(cpy);
    }
    sl->fence = g_real.SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    g_aimDispatched++;
    if (g_aimDispatched == 1 || g_aimDispatched % 1800 == 0)
        logf("aim marker: %u reads, %u met the scene, %u did not (last hit %.1f m along the game's line)", g_aimDispatched, g_aimHits, g_aimMisses, g_aimHitD);
}

static void onFrameSubmitted() {
    const double tEntry = qpcNow();
    const int rendered = g_eye;
    const bool xr = g_xrOk && !g_flat;  // flat mode: the game does not talk to the headset at all (the loading-screen thread does)
    if (g_xrOk) { perfTick(); if (!g_presetDone && !g_flat) forceImmediatePresent(); }
    if (g_xrOk && !g_flatOnly) aimStep();
    if (xr) xrFrameEnd(rendered);
    if (xr) { vrxr::gpuMark(1, g_tfN); vrxr::endFrameTimes(g_efLast); }
    g_tfDraws = g_patchedDrawsThisFrame; g_tfOps = g_statOps;
    { Lock l; endFrame(); }
    if (xr) { const double P = vrxr::displayPeriodMs(); tfEnd(tEntry, qpcNow(), P); tfPoll(P); }
    if (g_flatOnly) flatOnlyFrame();
    if (g_xrOk && g_flatReq != g_flat) flatApply(g_flatReq);
    if (g_xrOk && !g_flat) { xrFrameStart(); tfBegin(); }
    else if (g_xrOk) {  // flat: gamepad / joystick bindings, force feedback and (v0.10.3) the SimHub output still run
        { Lock l; labFrame(); simUpdate(); }
        memset(g_lockDbg, 0, sizeof g_lockDbg);
        controllersStep();
    }
    vrsUpdate();
    if (g_dumpReq) { g_dumpReq = false; doDump(); }
    if (g_shotReq) { g_shotReq = false; doScreenshot(); }
    const bool wasDual = g_dual;
    g_dual = g_dualSetting && g_xrOk && g_xrFrameValid && g_eyeTex[0] && g_eyeTex[1];
    if (g_dual) g_eye = 0;  // left eye is the live render; the right eye is replayed from the recording
    if (g_dual != wasDual) logf("dual eye rendering %s", g_dual ? "ON (both eyes every frame)" : "off (alternate frames)");
}

// ---------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------
static void logDevice(SDL_GPUDevice *dev) {
    g_device = dev;
    const char *drv = dev ? g_real.SDL_GetGPUDeviceDriver(dev) : "(null)";
    g_isD3D12 = drv && strcmp(drv, "direct3d12") == 0;
    logf("GPU device created, driver=%s", drv ? drv : "?");
}

static SDL_GPUDevice *SDLCALL H_SDL_CreateGPUDevice(SDL_GPUShaderFormat a, bool b, const char *c) {
    SDL_GPUDevice *d = g_real.SDL_CreateGPUDevice(a, b, c);
    Lock l;
    logDevice(d);
    return d;
}

static SDL_GPUDevice *SDLCALL H_SDL_CreateGPUDeviceWithProperties(SDL_PropertiesID a) {
    SDL_GPUDevice *d = g_real.SDL_CreateGPUDeviceWithProperties(a);
    Lock l;
    logDevice(d);
    return d;
}

static SDL_GPUTexture *SDLCALL H_SDL_CreateGPUTexture(SDL_GPUDevice *a, const SDL_GPUTextureCreateInfo *b) {
    SDL_GPUTextureCreateInfo ci2;
    if (b && (b->usage & SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET) && !(b->usage & SDL_GPU_TEXTUREUSAGE_SAMPLER) && b->width >= 1024 &&
        b->sample_count == SDL_GPU_SAMPLECOUNT_1 && b->type == SDL_GPU_TEXTURETYPE_2D && g_xrOk && !g_flatOnly) {
        ci2 = *b;  // v1.0.28: the scene's depth buffer can be read by the aim marker's compute pass
        ci2.usage |= SDL_GPU_TEXTUREUSAGE_SAMPLER;
        b = &ci2;
    }
    SDL_GPUTexture *t = g_real.SDL_CreateGPUTexture(a, b);
    Lock l;
    if (t && b) {
        TexInfo ti{b->width, b->height, b->layer_count_or_depth, b->num_levels, (Uint32)b->usage,
                   (Uint32)b->sample_count, (int)b->format, (int)b->type};
        g_tex[t] = ti;
        g_texCI[t] = *b;
        if (g_texLogged < 250) {
            g_texLogged++;
            logf("texture %p: %ux%u layers/depth=%u mips=%u fmt=%d type=%d usage=0x%x samples=%u", (void *)t, ti.w, ti.h,
                 ti.layers, ti.levels, ti.fmt, ti.type, ti.usage, ti.samples);
        }
    }
    return t;
}

static void SDLCALL H_SDL_ReleaseGPUBuffer(SDL_GPUDevice *a, SDL_GPUBuffer *b) {
    {
        Lock l;
        rcWaterDrop(b);
        if (PartBuf *pb = b ? partBufFind(b) : nullptr) { pb->b = nullptr; pb->used = 0; }  // its address may come back as another buffer
        if (g_lastVsb == b) g_lastVsb = nullptr;
    }
    g_real.SDL_ReleaseGPUBuffer(a, b);
}
static void SDLCALL H_SDL_ReleaseGPUGraphicsPipeline(SDL_GPUDevice *a, SDL_GPUGraphicsPipeline *b) {
    { Lock l; rcWaterDrop(b); g_waterInfo.erase(b); g_waterPipe.erase(b); }
    g_real.SDL_ReleaseGPUGraphicsPipeline(a, b);
}
static void SDLCALL H_SDL_ReleaseGPUTexture(SDL_GPUDevice *a, SDL_GPUTexture *b) {
    SDL_GPUTexture *twin = nullptr;
    {
        Lock l;
        g_tex.erase(b);
        g_texCI.erase(b);
        rcWaterDrop(b);
        auto it = g_clone.find(b);
        if (it != g_clone.end()) { twin = it->second; g_clone.erase(it); }
    }
    if (twin) g_real.SDL_ReleaseGPUTexture(a, twin);
    g_real.SDL_ReleaseGPUTexture(a, b);
}

static SDL_GPUCommandBuffer *SDLCALL H_SDL_AcquireGPUCommandBuffer(SDL_GPUDevice *a) {
    SDL_GPUCommandBuffer *c = g_real.SDL_AcquireGPUCommandBuffer(a);
    Lock l;
    g_cmd[c] = CmdState{};
    return c;
}

static void noteSwap(SDL_GPUCommandBuffer *a, SDL_Window *w, SDL_GPUTexture **c, Uint32 *d, Uint32 *e) {
    Lock l;
    g_window = w;
    g_cmd[a].acquiredSwap = true;
    g_cmd[a].swapTex = c ? *c : nullptr;
    if (c && *c) {
        g_swapTex = *c;
        if (d) g_swapW = *d;
        if (e) g_swapH = *e;
        ensureEyeTextures();
    }
}

static void scaleSwapReport(SDL_GPUTexture **c, Uint32 *d, Uint32 *e) {  // render scale: tell the game the swapchain is smaller/larger
    if (!(c && *c)) return;
    if (d) g_realSwapW = *d;
    if (e) g_realSwapH = *e;
    reportSize(d, e);
}

static bool SDLCALL H_SDL_AcquireGPUSwapchainTexture(SDL_GPUCommandBuffer *a, SDL_Window *b, SDL_GPUTexture **c, Uint32 *d,
                                                 Uint32 *e) {
    const double t0 = qpcNow();
    bool r = g_real.SDL_AcquireGPUSwapchainTexture(a, b, c, d, e);
    g_tfAcq += qpcToMs(qpcNow() - t0);
    if (r) { scaleSwapReport(c, d, e); noteSwap(a, b, c, d, e); maybeInitXr(); }
    return r;
}

static bool SDLCALL H_SDL_WaitAndAcquireGPUSwapchainTexture(SDL_GPUCommandBuffer *a, SDL_Window *b, SDL_GPUTexture **c,
                                                        Uint32 *d, Uint32 *e) {
    const double t0 = qpcNow();
    bool r = g_real.SDL_WaitAndAcquireGPUSwapchainTexture(a, b, c, d, e);
    g_tfAcq += qpcToMs(qpcNow() - t0);
    if (r) { scaleSwapReport(c, d, e); noteSwap(a, b, c, d, e); maybeInitXr(); }
    return r;
}

static SDL_GPURenderPass *SDLCALL H_SDL_BeginGPURenderPass(SDL_GPUCommandBuffer *a, const SDL_GPUColorTargetInfo *b,
                                                       Uint32 c, const SDL_GPUDepthStencilTargetInfo *d) {
    bool uiRedirect = false;
    SDL_GPUColorTargetInfo redirected[8];
    const SDL_GPUColorTargetInfo *use = b;
    if (g_stereo && g_eyeTex[0] && b && c > 0 && c <= 8 && g_eyeW == g_swapW && g_eyeH == g_swapH) {
        memcpy(redirected, b, c * sizeof redirected[0]);
        bool hit = false;
        // Headset mode: the game's final swapchain pass (load = LOAD, no depth) is the ImGui overlay. Draw it into its
        // own cleared texture so it can be shown as a floating panel instead of being stretched over the eye image.
        if (g_xrOk && g_xrFrameValid && g_uiTex && c == 1 && !d && redirected[0].texture == g_swapTex &&
            redirected[0].load_op == SDL_GPU_LOADOP_LOAD) {
            redirected[0].texture = g_uiTex;
            redirected[0].load_op = SDL_GPU_LOADOP_CLEAR;
            redirected[0].clear_color.r = redirected[0].clear_color.g = redirected[0].clear_color.b = 0.0f;
            redirected[0].clear_color.a = 0.0f;
            redirected[0].cycle = false;
            hit = true;
            uiRedirect = true;
        } else {
            for (Uint32 i = 0; i < c; i++)
                if (redirected[i].texture == g_swapTex) { redirected[i].texture = g_eyeTex[g_eye]; hit = true; }
        }
        if (hit) use = redirected;
    }
    SDL_GPURenderPass *p = g_real.SDL_BeginGPURenderPass(a, use, c, d);
    Lock l;
    g_hudFitPass = !uiRedirect && sizeChanged() && g_hudW && (g_hudW != g_swapW || g_hudH != g_swapH) && b && c == 1 && !d &&
                   b[0].texture == g_swapTex && b[0].load_op == SDL_GPU_LOADOP_LOAD ? p : nullptr;
    if (uiRedirect) { g_uiPassesThisFrame++; g_uiPassPtr = p; g_hudN = 0; g_uiScis = SDL_Rect{0, 0, (int)hudW(), (int)hudH()}; }
    else if (observeOnly() && b && c == 1 && !d && b[0].texture == g_swapTex && b[0].load_op == SDL_GPU_LOADOP_LOAD) {  // flat edition: watch the HUD (vehicle panel), leave it on screen
        g_uiPassPtr = p; g_hudN = 0; g_uiScis = SDL_Rect{0, 0, (int)hudW(), (int)hudH()};
    }
    PassRec rec;
    rec.cmd = a;
    rec.index = (int)g_passes.size();
    rec.ncolor = c;
    if (c > 0 && b) {
        rec.swapTarget = (b[0].texture == g_swapTex);
        rec.loadOp = (int)b[0].load_op;
        auto it = g_tex.find(b[0].texture);
        if (it != g_tex.end()) { rec.w = it->second.w; rec.h = it->second.h; rec.fmt = it->second.fmt; }
        else if (rec.swapTarget) { rec.w = g_swapW; rec.h = g_swapH; }
    }
    if (d) {
        rec.hasDepth = true;
        rec.depthTex = d->texture;
        auto it = g_tex.find(d->texture);
        if (it != g_tex.end()) rec.depthFmt = it->second.fmt;
    }
    if (sizeChanged() && d && c > 0 && rec.w >= 1100 && g_swapW && !g_flat) {  // safety net: the 3D view must come at the reported size (mirrors and shadow maps are smaller or have no colour)
        if (rec.w == g_swapW && rec.h == g_swapH) g_scaleMiss = 0;
        else if (++g_scaleMiss >= 400) {
            logf("render scale: the game still renders at %u x %u (reported %u x %u) - back to the monitor's size", (unsigned)rec.w, (unsigned)rec.h, (unsigned)g_swapW, (unsigned)g_swapH);
            g_hmdRes = false;
            g_fixW = g_fixH = 0;
            g_scaleApplied = 100;
            g_rsPct[0] = 100;
            g_scaleMiss = 0;
            g_panelDirty = true;
        }
    }
    g_passes.push_back(rec);
    g_passByPtr[p] = rec.index;
    g_cmd[a].curPass = rec.index;
    g_cmd[a].pipeline = nullptr;
    g_cmd[a].recIdx = -1;
    g_fpSkip = false;
    if (g_dual && p && b && c <= 8 && !uiRedirect && !rec.swapTarget && passIsSceneSized(rec)) {
        RecPass rp;
        rp.ncol = c;
        memcpy(rp.col, b, c * sizeof(SDL_GPUColorTargetInfo));
        if (d) { rp.hasDepth = true; rp.ds = *d; }
        CmdState &cs = g_cmd[a];
        for (int st = 0; st < 2; st++)  // uniform state the pass starts with
            for (int sl = 0; sl < 4; sl++)
                if (!cs.last[st][sl].empty()) {
                    RecOp &o = recOp(rp, st ? OP_PUSH_F : OP_PUSH_V);
                    o.a = sl;
                    o.n = (uint32_t)cs.last[st][sl].size();
                    o.off = arenaPut(rp, cs.last[st][sl].data(), o.n);
                }
        g_replay.push_back(std::move(rp));
        g_recByPass[p] = (int)g_replay.size() - 1;
        cs.recIdx = (int)g_replay.size() - 1;
    }
    if (g_rcWant && g_dual && p && b && c > 0 && c <= 8 && !uiRedirect && !rec.swapTarget && !passIsSceneSized(rec) && rec.w == rec.h && rec.w >= 64 &&
        rec.w <= 1024 && (d ? (g_rcDepthPass < 0 && g_rcDepthSeen++ == (g_rcSlot > 0 ? g_rcSlot : 0)) : (g_rcDepthPass >= 0 && rec.index == g_rcDepthPass + 1 && c == 1))) {  // v1.1.6-test1: the mirror passes, for the reverse camera
        RecPass rp;
        rp.ncol = c;
        rp.rear = d ? 1 : 2;
        memcpy(rp.col, b, c * sizeof(SDL_GPUColorTargetInfo));
        if (d) { rp.hasDepth = true; rp.ds = *d; g_rcDepthPass = rec.index; g_rcSt.mirrorPasses++; }
        CmdState &cs = g_cmd[a];
        for (int st = 0; st < 2; st++)
            for (int sl = 0; sl < 4; sl++)
                if (!cs.last[st][sl].empty()) {
                    RecOp &o = recOp(rp, st ? OP_PUSH_F : OP_PUSH_V);
                    o.a = sl;
                    o.n = (uint32_t)cs.last[st][sl].size();
                    o.off = arenaPut(rp, cs.last[st][sl].data(), o.n);
                }
        g_replay.push_back(std::move(rp));
        g_recByPass[p] = (int)g_replay.size() - 1;
        cs.recIdx = (int)g_replay.size() - 1;
    }
    if (p && vrsActive() && !g_flat && !uiRedirect && !rec.swapTarget && rec.hasDepth && passIsSceneSized(rec) && vrxr::vrsImage(g_eye & 1) && g_vrsSet(a, vrxr::vrsImage(g_eye & 1)))
        g_vrsPass[p] = a;
    if (traceOn())
        tracef("BEGIN_PASS %d cmd=%p color0=%ux%u fmt=%d%s ncolor=%u load=%d depth=%d", rec.index, (void *)a, rec.w, rec.h,
               rec.fmt, rec.swapTarget ? " [SWAPCHAIN]" : "", c, rec.loadOp, rec.hasDepth);
    return p;
}

static void SDLCALL H_SDL_EndGPURenderPass(SDL_GPURenderPass *a) {
    int ridx = -1;
    void *rcmd = nullptr;
    if (g_collect || g_dual) {
        Lock l;
        if (traceOn()) tracef("END_PASS");
        if (g_dual) {
            auto it = g_recByPass.find(a);
            if (it != g_recByPass.end()) {
                ridx = it->second;
                g_recByPass.erase(it);
                if (g_recPassPtr == a) { g_recPassPtr = nullptr; g_recIdx = -1; }
                auto pi = g_passByPtr.find(a);
                if (pi != g_passByPtr.end() && pi->second < (int)g_passes.size()) {
                    rcmd = g_passes[pi->second].cmd;
                    g_cmd[rcmd].recIdx = -1;
                }
            }
        }
    }
    g_real.SDL_EndGPURenderPass(a);
    if (!g_vrsPass.empty()) {
        SDL_GPUCommandBuffer *vc = nullptr;
        {
            Lock l;
            auto vi = g_vrsPass.find(a);
            if (vi != g_vrsPass.end()) { vc = vi->second; g_vrsPass.erase(vi); }
        }
        if (vc && g_vrsSet) g_vrsSet(vc, nullptr);
    }
    if (ridx >= 0 && rcmd) {
        Lock l;
        if (ridx < (int)g_replay.size()) {
            const double t0 = qpcNow();
            if (g_replay[ridx].rear) rcReplay((SDL_GPUCommandBuffer *)rcmd, g_replay[ridx]);
            else {
                rcWaterTake(g_replay[ridx]);
                const AirPass ap = airLook(g_replay[ridx]);
                replayOne((SDL_GPUCommandBuffer *)rcmd, g_replay[ridx]);
                if (ap.on) airDraw((SDL_GPUCommandBuffer *)rcmd, ap);
            }
            g_tfRep += qpcToMs(qpcNow() - t0);
        }
    }
}

// One of the game's shader files (shaders\\name.dxil), empty when it is not there.
static std::vector<unsigned char> gameShader(const char *name) {
    std::vector<unsigned char> v;
    char dir[MAX_PATH], path[MAX_PATH + 64];
    GetModuleFileNameA(nullptr, dir, MAX_PATH);
    if (char *sl = strrchr(dir, '\\')) sl[1] = 0;
    snprintf(path, sizeof path, "%sshaders\\%s.dxil", dir, name);
    if (FILE *fp = fopen(path, "rb")) {
        fseek(fp, 0, SEEK_END); const long n = ftell(fp); fseek(fp, 0, SEEK_SET);
        if (n > 0 && n < (1 << 24)) { v.resize((size_t)n); if (fread(v.data(), 1, (size_t)n, fp) != (size_t)n) v.clear(); }
        fclose(fp);
    }
    return v;
}
static SDL_GPUShader *SDLCALL H_SDL_CreateGPUShader(SDL_GPUDevice *dev, const SDL_GPUShaderCreateInfo *ci) {
    if (ci && ci->stage == SDL_GPU_SHADERSTAGE_VERTEX && ci->code && ci->format == SDL_GPU_SHADERFORMAT_DXIL && !g_flatOnly) {  // trees that sway
        const tree::Code t = tree::replacement(ci->code, ci->code_size);
        if (t.code) {
            SDL_GPUShaderCreateInfo mine = *ci;
            mine.code = t.code;
            mine.code_size = t.size;
            SDL_GPUShader *sh = g_real.SDL_CreateGPUShader(dev, &mine);
            Lock l;
            if (sh) { g_treeVs |= t.code == g_tree_vs; logf("trees: %s replaced by the one with sway", t.name); return sh; }
            logf("trees: %s could not be replaced (%s), the game's own is used", t.name, g_real.SDL_GetError());
        }
    }
    SDL_GPUShader *sh = g_real.SDL_CreateGPUShader(dev, ci);
    if (sh && ci) {
        Lock l;
        g_flakeVs.erase(sh);
        if (ci->stage == SDL_GPU_SHADERSTAGE_VERTEX && ci->code && ci->code_size) {
            static const std::vector<unsigned char> flakes = gameShader("snow_vs");
            if (flakes.size() == ci->code_size && memcmp(flakes.data(), ci->code, ci->code_size) == 0) {
                g_flakeVs.insert(sh);
                logf("rain: the game's shader for rain and snow recognised");
            }
        }
    }
    if (!sh || !ci || ci->stage != SDL_GPU_SHADERSTAGE_FRAGMENT || !ci->code || ci->code_size == 0) return sh;
    static const char *kWater[] = {"water_fs", "water_patch_fs", "water_flow_fs", "water_patch_culvert_fs", "sky_fs", "outline_fs", "terrain_fs", "terrain_fs_sheet", "terrain_culvert_fs",
        "part_fs", "part_fade_fs", "mesh_fs", "mesh_fade_fs", "mesh_paint_fs", "mesh_paint_fade_fs", "mesh_glass_paint_fs",
        "tree_fs", "tree_fade_fs", "grass_fs", "grass_tuft_fs"};
    static const int kFiles = (int)(sizeof kWater / sizeof kWater[0]);
    static std::vector<unsigned char> files[sizeof kWater / sizeof kWater[0]];
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        for (int i = 0; i < kFiles; i++) files[i] = gameShader(kWater[i]);
    }
    { Lock l; g_lookFs.erase(sh); }  // the address of a released one
    for (int i = 0; i < kFiles; i++)
        if (files[i].size() == ci->code_size && memcmp(files[i].data(), ci->code, ci->code_size) == 0) {
            Lock l;
            if (i >= 6) { g_lookFs[sh] = i < 9 ? 1 : i < 16 ? 2 : i < 18 ? 3 : 4; logf("looks: shader %s recognised", kWater[i]); break; }
            if (i >= 4) { (i == 4 ? g_skyFs : g_outlineFs) = sh; logf("clouds and water: shader %s recognised", kWater[i]); break; }
            g_waterFs.insert(sh);
            g_waterFsKind[sh] = i;
            logf("water: shader %s recognised", kWater[i]);
            break;
        }
    return sh;
}
static SDL_GPUGraphicsPipeline *SDLCALL H_SDL_CreateGPUGraphicsPipeline(SDL_GPUDevice *dev, const SDL_GPUGraphicsPipelineCreateInfo *ci) {
    SDL_GPUGraphicsPipelineCreateInfo mci;
    SDL_GPUColorTargetDescription mct[2];
    bool mark = false;
    int look = 0;
    if (ci && ci->target_info.num_color_targets == 2 && ci->target_info.color_target_descriptions) {  // the water: so that its pixels can be told from the ground's
        Lock l;
        auto k = g_waterFsKind.find(ci->fragment_shader);
        if (k != g_waterFsKind.end() && k->second != 2) {  // 2: the arrows of the flow view
            memcpy(mct, ci->target_info.color_target_descriptions, sizeof mct);
            mark = air::markWater(mct[1]);
            if (!mark) logf("water: this pipeline cannot be marked (format %d, blend %d), no reflections on it", (int)mct[1].format, (int)mct[1].blend_state.enable_blend);
        }
        auto f = g_lookFs.find(ci->fragment_shader);
        if (f != g_lookFs.end()) {
            memcpy(mct, ci->target_info.color_target_descriptions, sizeof mct);
            mark = f->second == 1 ? air::markWater(mct[1]) : air::markKind(mct[0]);
            if (mark) look = f->second;
            else logf("looks: a pipeline of kind %d cannot be marked (write mask %d %x, formats %d %d, blend %d %d)", f->second, (int)mct[0].blend_state.enable_color_write_mask, (unsigned)mct[0].blend_state.color_write_mask, (int)mct[0].format, (int)mct[1].format, (int)mct[0].blend_state.enable_blend, (int)mct[1].blend_state.enable_blend);
        }
    }
    SDL_GPUGraphicsPipeline *pl = nullptr;
    if (mark) {
        mci = *ci;
        mci.target_info.color_target_descriptions = mct;
        pl = g_real.SDL_CreateGPUGraphicsPipeline(dev, &mci);
        if (!pl) { mark = false; logf("water: marked pipeline failed (%s)", g_real.SDL_GetError()); }
    }
    if (!pl) pl = g_real.SDL_CreateGPUGraphicsPipeline(dev, ci);
    if (pl && ci) {
        Lock l;
        if (mark && look) (look == 1 ? g_groundPipe : look == 2 ? g_machPipe : look == 3 ? g_treePipe : g_grassPipe).insert(pl);
        else if (mark) { g_markPipe.insert(pl); logf("water: pipeline %p marked", (void *)pl); }
        g_flakePipe.erase(pl);
        if (g_flakeVs.count(ci->vertex_shader)) g_flakePipe.insert(pl);
        if (g_skyFs && ci->fragment_shader == g_skyFs) g_skyPipe.insert(pl);
        if (g_outlineFs && ci->fragment_shader == g_outlineFs) g_outlinePipe.insert(pl);
        if (g_waterFs.count(ci->fragment_shader)) {
            g_waterPipe.insert(pl);
            WaterPipeInfo wi;
            wi.kind = g_waterFsKind[ci->fragment_shader];
            wi.cull = ci->rasterizer_state.cull_mode != SDL_GPU_CULLMODE_NONE;
            wi.ncol = ci->target_info.num_color_targets;
            for (Uint32 i = 0; i < wi.ncol && i < 4; i++) wi.col[i] = ci->target_info.color_target_descriptions[i].format;
            if (ci->target_info.has_depth_stencil_target) wi.depth = ci->target_info.depth_stencil_format;
            g_waterInfo[pl] = wi;
            logf("water: pipeline %p uses a water shader (%d, %u targets, cull %d)", (void *)pl, wi.kind, (unsigned)wi.ncol, (int)ci->rasterizer_state.cull_mode);
        }
    }
    return pl;
}
static void SDLCALL H_SDL_BindGPUGraphicsPipeline(SDL_GPURenderPass *a, SDL_GPUGraphicsPipeline *b) {
    if (g_collect) {
        Lock l;
        auto it = g_passByPtr.find(a);
        if (it != g_passByPtr.end()) g_passes[it->second].pipelineBinds++;
        if (traceOn()) tracef("  PIPELINE %p", (void *)b);
    }
    if (g_dual) { Lock l; if (RecPass *rp = recFor(a)) recOp(*rp, OP_PIPE).p = (void *)b; }
    g_real.SDL_BindGPUGraphicsPipeline(a, b);
    if (g_stereo && g_air.any()) {
        Lock l;
        if (const SDL_FColor *m = airMark((void *)b)) g_real.SDL_SetGPUBlendConstants(a, *m);
    }
    // First person hides the character by skipping draws after its bone palette until the next draw block arrives. Draws that
    // push no draw block (water, trees, instanced parts) were skipped too when the game drew them right after the character
    // (water vanished at random). A pipeline the character has never been drawn with ends the hiding.
    g_lastPipe = (void *)b;
    if (g_fpSkip && !g_skinPipe.count((void *)b)) g_fpSkip = false;
    if (g_stereo && (!g_waterPipe.empty())) {  // water: rebase the fragment camera block onto the eye while a water pipeline is bound
        Lock l;
        auto pit = g_passByPtr.find(a);
        if (pit != g_passByPtr.end() && pit->second < (int)g_passes.size()) {
            SDL_GPUCommandBuffer *cmd = (SDL_GPUCommandBuffer *)g_passes[pit->second].cmd;
            auto cit = g_cmd.find(cmd);
            const bool w = g_waterPipe.count(b) != 0;
            const std::vector<float> &fc = g_fragCam[g_eye & 1];
            if (cit != g_cmd.end() && !fc.empty() && g_xrOk && g_xrFrameValid && (w || cit->second.waterOn)) {
                float wb[kCamMax / 4];
                if (w) waterBlock(fc.data(), fc.size(), g_eye, wb); else memcpy(wb, fc.data(), fc.size() * sizeof(float));
                g_real.SDL_PushGPUFragmentUniformData(cmd, 0, wb, (Uint32)(fc.size() * sizeof(float)));
            }
            if (cit != g_cmd.end()) cit->second.waterOn = w && !fc.empty();
        }
    }
    if (g_stereo && !g_skyPipe.empty() && g_air.clouds) {  // the sky without the game's flat clouds while ours are drawn
        Lock l;
        auto pit = g_passByPtr.find(a);
        if (pit != g_passByPtr.end() && pit->second < (int)g_passes.size()) {
            const PassRec &pr = g_passes[pit->second];
            auto cit = g_cmd.find(pr.cmd);
            const std::vector<float> &fc = g_fragCam[g_eye & 1];
            const bool sky = airOwnClouds() && g_dual && pr.hasDepth && passIsSceneSized(pr) && g_skyPipe.count((void *)b) != 0;
            if (cit != g_cmd.end() && fc.size() > (size_t)kCloudCover && g_xrOk && g_xrFrameValid && (sky || cit->second.skyOn)) {
                float wb[kCamMax / 4];
                memcpy(wb, fc.data(), fc.size() * sizeof(float));
                if (sky) wb[kCloudCover] = 0.0f;
                if (sky || !cit->second.waterOn) g_real.SDL_PushGPUFragmentUniformData((SDL_GPUCommandBuffer *)pr.cmd, 0, wb, (Uint32)(fc.size() * sizeof(float)));
                cit->second.skyOn = sky;
            }
        }
    }
    if (!g_waterPipe.empty()) {
        if (g_waterPipe.count(b)) {
            g_waterPass = a;
            g_fpSkip = false;  // never the character (see above)
        } else if (g_waterPass == a) g_waterPass = nullptr;
    }
}

static void SDLCALL H_SDL_SetGPUViewport(SDL_GPURenderPass *a, const SDL_GPUViewport *b) {
    if (g_collect) {
        Lock l;
        auto it = g_passByPtr.find(a);
        if (b && it != g_passByPtr.end()) {
            PassRec &p = g_passes[it->second];
            p.vp[0] = b->x; p.vp[1] = b->y; p.vp[2] = b->w; p.vp[3] = b->h; p.vpSet = true;
        }
        if (b && traceOn())
            tracef("  VIEWPORT x=%.1f y=%.1f w=%.1f h=%.1f z=[%.3f,%.3f]", b->x, b->y, b->w, b->h, b->min_depth, b->max_depth);
    }
    if (!g_fixW && g_scaleApplied < 100 && b && g_swapW && !g_hudW) {  // safety net: the game ignored the reported (smaller) size -> back to 100 %
        Lock l;
        auto it = g_passByPtr.find(a);
        if (it != g_passByPtr.end() && it->second < (int)g_passes.size() && g_passes[it->second].swapTarget && b->w > (float)g_swapW * 1.05f) {
            if (++g_scaleMiss >= 3) {
                logf("render scale: the game still renders at %.0f px wide (reported %u) - ignoring the scale, back to 100 %%", b->w, (unsigned)g_swapW);
                g_scaleApplied = 100;
                g_renderScale = 100;
                g_scaleMiss = 0;
                g_panelDirty = true;
            }
        }
    }
    SDL_GPUViewport fit;
    if (b && a == g_hudFitPass && g_hudW && g_hudH) {
        const float kx = (float)g_swapW / (float)g_hudW, ky = (float)g_swapH / (float)g_hudH;
        fit = *b;
        fit.x *= kx; fit.w *= kx; fit.y *= ky; fit.h *= ky;
        b = &fit;
    }
    if (g_dual && b) { Lock l; if (RecPass *rp = recFor(a)) { RecOp &o = recOp(*rp, OP_VP); o.off = arenaPut(*rp, b, sizeof *b); } }
    g_real.SDL_SetGPUViewport(a, b);
}

static void SDLCALL H_SDL_SetGPUScissor(SDL_GPURenderPass *a, const SDL_Rect *b) {
    if (a == g_uiPassPtr && b) g_uiScis = *b;
    SDL_Rect fit;
    if (b && a == g_hudFitPass && g_hudW && g_hudH) {
        const int x1 = (int)((long long)(b->x + b->w) * g_swapW / g_hudW), y1 = (int)((long long)(b->y + b->h) * g_swapH / g_hudH);
        fit.x = (int)((long long)b->x * g_swapW / g_hudW); fit.y = (int)((long long)b->y * g_swapH / g_hudH);
        fit.w = x1 - fit.x; fit.h = y1 - fit.y;
        b = &fit;
    }
    if (g_dual && b) { Lock l; if (RecPass *rp = recFor(a)) { RecOp &o = recOp(*rp, OP_SCISSOR); o.off = arenaPut(*rp, b, sizeof *b); } }
    g_real.SDL_SetGPUScissor(a, b);
}
static void SDLCALL H_SDL_SetGPUBlendConstants(SDL_GPURenderPass *a, SDL_FColor b) {
    if (g_dual) { Lock l; if (RecPass *rp = recFor(a)) { RecOp &o = recOp(*rp, OP_BLEND); o.off = arenaPut(*rp, &b, sizeof b); } }
    g_real.SDL_SetGPUBlendConstants(a, b);
}
static void SDLCALL H_SDL_SetGPUStencilReference(SDL_GPURenderPass *a, Uint8 b) {
    if (g_dual) { Lock l; if (RecPass *rp = recFor(a)) recOp(*rp, OP_STENCIL).a = b; }
    g_real.SDL_SetGPUStencilReference(a, b);
}
static void SDLCALL H_SDL_BindGPUVertexBuffers(SDL_GPURenderPass *a, Uint32 b, const SDL_GPUBufferBinding *c, Uint32 d) {
    recArr(a, OP_VBUF, b, c, d, sizeof *c);
    g_real.SDL_BindGPUVertexBuffers(a, b, c, d);
}
static void SDLCALL H_SDL_BindGPUIndexBuffer(SDL_GPURenderPass *a, const SDL_GPUBufferBinding *b, SDL_GPUIndexElementSize c) {
    if (g_dual && b) {
        Lock l;
        if (RecPass *rp = recFor(a)) { RecOp &o = recOp(*rp, OP_IBUF); o.a = (uint32_t)c; o.off = arenaPut(*rp, b, sizeof *b); }
    }
    g_real.SDL_BindGPUIndexBuffer(a, b, c);
}
static void SDLCALL H_SDL_BindGPUVertexSamplers(SDL_GPURenderPass *a, Uint32 b, const SDL_GPUTextureSamplerBinding *c, Uint32 d) {
    recArr(a, OP_SAMP_V, b, c, d, sizeof *c);
    g_real.SDL_BindGPUVertexSamplers(a, b, c, d);
}
static void SDLCALL H_SDL_BindGPUFragmentSamplers(SDL_GPURenderPass *a, Uint32 b, const SDL_GPUTextureSamplerBinding *c, Uint32 d) {
    recArr(a, OP_SAMP_F, b, c, d, sizeof *c);
    g_real.SDL_BindGPUFragmentSamplers(a, b, c, d);
}
static void SDLCALL H_SDL_BindGPUVertexStorageTextures(SDL_GPURenderPass *a, Uint32 b, SDL_GPUTexture *const *c, Uint32 d) {
    recArr(a, OP_STEX_V, b, c, d, sizeof *c);
    g_real.SDL_BindGPUVertexStorageTextures(a, b, c, d);
}
static void SDLCALL H_SDL_BindGPUFragmentStorageTextures(SDL_GPURenderPass *a, Uint32 b, SDL_GPUTexture *const *c, Uint32 d) {
    recArr(a, OP_STEX_F, b, c, d, sizeof *c);
    g_real.SDL_BindGPUFragmentStorageTextures(a, b, c, d);
}
static void SDLCALL H_SDL_BindGPUVertexStorageBuffers(SDL_GPURenderPass *a, Uint32 b, SDL_GPUBuffer *const *c, Uint32 d) {
    recArr(a, OP_SBUF_V, b, c, d, sizeof *c);
    if (b == 0 && d > 0 && c) { Lock l; g_lastVsb = c[0]; }
    g_real.SDL_BindGPUVertexStorageBuffers(a, b, c, d);
}
// ---------------------------------------------------------------------------
// Tool probe (diagnostics, v0.9.65): the game simulates the soil on the GPU (g_toolstep, apply_events, ...). To find a signal for
// "the bucket / blade touches the ground or an object" this records which compute kernels write which buffers, and the contents of
// small buffers the game reads back to the CPU (vrprobe_tool_trace.csv), to be matched against digging in a test drive.
// ---------------------------------------------------------------------------
struct ToolDl { SDL_GPUBuffer *buf; Uint32 srcOff, size, dstOff; };
static std::unordered_map<void *, std::string> g_cpName;                    // compute pipeline -> shader file name
static std::unordered_map<SDL_GPUTransferBuffer *, std::vector<ToolDl>> g_dlPend;
static std::unordered_map<void *, int> g_bufIdx;                             // buffer -> short number for the trace
static std::unordered_map<int, std::string> g_bufWriters;                    // number -> kernels that had it bound read-write
static std::unordered_map<int, unsigned> g_dlCount;                          // number -> downloads
static std::unordered_map<int, Uint32> g_dlSize;
static std::unordered_map<int, double> g_dlLastRow;
static std::vector<SDL_GPUBuffer *> g_cpRW;                                   // read-write buffers of the open compute pass
static std::string g_cpSeq;                                                   // kernels of one frame (logged once in a vehicle)
static bool g_cpSeqWant = false;
static double qpcSeconds();
static int toolBufIdx(void *b) { auto it = g_bufIdx.find(b); if (it != g_bufIdx.end()) return it->second; const int n = (int)g_bufIdx.size() + 1; g_bufIdx[b] = n; return n; }

static SDL_GPUComputePipeline *SDLCALL H_SDL_CreateGPUComputePipeline(SDL_GPUDevice *dev, const SDL_GPUComputePipelineCreateInfo *ci) {
    SDL_GPUComputePipeline *pl = g_real.SDL_CreateGPUComputePipeline(dev, ci);
    if (!pl || !ci || !ci->code || !ci->code_size) return pl;
    static std::vector<std::pair<std::string, std::vector<unsigned char>>> files;
    static bool loaded = false;
    Lock l;
    if (!loaded) {
        loaded = true;
        char dir[MAX_PATH];
        GetModuleFileNameA(nullptr, dir, MAX_PATH);
        if (char *sl = strrchr(dir, '\\')) sl[1] = 0;
        WIN32_FIND_DATAA fd;
        HANDLE fh = FindFirstFileA((std::string(dir) + "shaders\\*.dxil").c_str(), &fd);
        if (fh != INVALID_HANDLE_VALUE) {
            do {
                if (fd.nFileSizeLow == 0 || fd.nFileSizeLow > (1u << 22)) continue;
                FILE *fp = fopen((std::string(dir) + "shaders\\" + fd.cFileName).c_str(), "rb");
                if (!fp) continue;
                std::vector<unsigned char> v(fd.nFileSizeLow);
                if (fread(v.data(), 1, v.size(), fp) == v.size()) { std::string n = fd.cFileName; n.resize(n.size() - 5); files.push_back({n, std::move(v)}); }
                fclose(fp);
            } while (FindNextFileA(fh, &fd));
            FindClose(fh);
        }
    }
    std::string nm = "?";
    for (auto &f : files) if (f.second.size() == ci->code_size && !memcmp(f.second.data(), ci->code, ci->code_size)) { nm = f.first; break; }
    g_cpName[(void *)pl] = nm;
    logf("tool probe: compute pipeline %s (%u bytes, %u rw buffers, %u ro buffers, %u uniforms)", nm.c_str(), (unsigned)ci->code_size,
         (unsigned)ci->num_readwrite_storage_buffers, (unsigned)ci->num_readonly_storage_buffers, (unsigned)ci->num_uniform_buffers);
    return pl;
}
static SDL_GPUComputePass *SDLCALL H_SDL_BeginGPUComputePass(SDL_GPUCommandBuffer *cb, const SDL_GPUStorageTextureReadWriteBinding *tx, Uint32 ntx,
                                                             const SDL_GPUStorageBufferReadWriteBinding *bf, Uint32 nbf) {
    if (g_diag || g_ffbOn) { Lock l; g_cpRW.clear(); for (Uint32 i = 0; bf && i < nbf; i++) g_cpRW.push_back(bf[i].buffer); }
    return g_real.SDL_BeginGPUComputePass(cb, tx, ntx, bf, nbf);
}
static void SDLCALL H_SDL_BindGPUComputePipeline(SDL_GPUComputePass *p, SDL_GPUComputePipeline *pl) {
    if (g_diag || g_ffbOn) {
        Lock l;
        auto it = g_cpName.find((void *)pl);
        const std::string &nm = it != g_cpName.end() ? it->second : std::string("?");
        for (SDL_GPUBuffer *b : g_cpRW) {
            std::string &w = g_bufWriters[toolBufIdx(b)];
            if (w.find(nm) == std::string::npos && w.size() < 400) { if (!w.empty()) w += ","; w += nm; }
        }
        if (g_cpSeqWant && g_cpSeq.size() < 3000) { g_cpSeq += " "; g_cpSeq += nm; }
    }
    g_real.SDL_BindGPUComputePipeline(p, pl);
}
static void SDLCALL H_SDL_DownloadFromGPUBuffer(SDL_GPUCopyPass *cp, const SDL_GPUBufferRegion *src, const SDL_GPUTransferBufferLocation *dst) {
    if ((g_diag || g_ffbOn) && src && dst && dst->transfer_buffer) {
        Lock l;
        auto &v = g_dlPend[dst->transfer_buffer];
        if (v.size() < 64) v.push_back(ToolDl{src->buffer, src->offset, src->size, dst->offset});
        const int k = toolBufIdx(src->buffer);
        g_dlCount[k]++;
        g_dlSize[k] = src->size;
    }
    g_real.SDL_DownloadFromGPUBuffer(cp, src, dst);
}
// Called from the transfer-buffer map hook (lock held): the game reads back a download, so its data is ready.
static void toolOnMap(SDL_GPUTransferBuffer *tb, const void *p) {
    auto it = g_dlPend.find(tb);
    if (it == g_dlPend.end()) return;
    static FILE *f = nullptr;
    static unsigned rows = 0;
    const double now = qpcSeconds();
    for (const ToolDl &d : it->second) {
        if (!g_tbSize.holds(tb, d.dstOff, (std::uint64_t)d.dstOff + d.size)) continue;
        if (d.size >= 49152) {  // tool force readback (v0.9.66 test): int3 + pad per entry in the first 49152 bytes, all zero while the tool is free
            const int k = toolBufIdx(d.buf);
            auto w = g_bufWriters.find(k);
            if (w != g_bufWriters.end() && w->second.find("g_toolstep") != std::string::npos && w->second.find("g_solve") != std::string::npos) {
                const uint32_t *u = (const uint32_t *)((const unsigned char *)p + d.dstOff);
                int n = 0;
                for (int i = 0; i < 3072; i++) if (u[i * 4] | u[i * 4 + 1] | u[i * 4 + 2]) n++;
                g_toolSlots = (float)n;
                g_toolT = now;
            }
        }
        if (!g_diag) continue;
        if (d.size > 4096) {  // big readbacks written by the tool kernel (tool / contact forces?): sparse dump, 10 a second per buffer
            const int k = toolBufIdx(d.buf);
            auto w = g_bufWriters.find(k);
            if (w == g_bufWriters.end() || w->second.find("g_toolstep") == std::string::npos || d.size > (1u << 20)) continue;
            static FILE *ff = nullptr;
            static unsigned frows = 0;
            static std::unordered_map<int, double> lastF;
            if (now - lastF[k] < 0.1 || frows > 40000) continue;
            lastF[k] = now;
            if (!ff) {
                ff = fopen((std::string(g_dir) + "vrprobe_tool_force.csv").c_str(), "w");
                if (!ff) continue;
                fprintf(ff, "t,frame,veh,in_veh,speed_kmh,buf,size,nonzero_words,word=value (first 200 nonzero 32-bit words; f = float, i = integer)\n");
            }
            const unsigned char *b = (const unsigned char *)p + d.dstOff;
            const unsigned nw = d.size / 4;
            unsigned nz = 0;
            for (unsigned i = 0; i < nw; i++) { uint32_t u; memcpy(&u, b + i * 4, 4); if (u) nz++; }
            fprintf(ff, "%.3f,%llu,%d,%d,%.1f,%d,%u,%u", now, (unsigned long long)g_frame, vehEffective(), g_inVeh ? 1 : 0, g_liveSpeed, k, (unsigned)d.size, nz);
            unsigned shown = 0;
            for (unsigned i = 0; i < nw && shown < 200; i++) {
                uint32_t u; memcpy(&u, b + i * 4, 4);
                if (!u) continue;
                float fv; int32_t iv; memcpy(&fv, &u, 4); memcpy(&iv, &u, 4);
                if (iv > -1000000 && iv < 1000000 && std::fabs(fv) < 1e-30f) fprintf(ff, ",%u=i%d", i, iv); else fprintf(ff, ",%u=f%.5g", i, fv);
                shown++;
            }
            fprintf(ff, "\n");
            if ((++frows % 50) == 0) fflush(ff);
            continue;
        }
        if (d.size == 0 || rows > 300000) continue;
        const int k = toolBufIdx(d.buf);
        double &last = g_dlLastRow[k];
        if (now - last < 0.02) continue;  // at most 50 rows a second per buffer
        last = now;
        if (!f) {
            f = fopen((std::string(g_dir) + "vrprobe_tool_trace.csv").c_str(), "w");
            if (!f) return;
            fprintf(f, "t,frame,veh,in_veh,speed_kmh,buf,size,values (first 48 as float; ints shown as i:N when they look like integers)\n");
        }
        const unsigned char *b = (const unsigned char *)p + d.dstOff;
        fprintf(f, "%.3f,%llu,%d,%d,%.1f,%d,%u", now, (unsigned long long)g_frame, vehEffective(), g_inVeh ? 1 : 0, g_liveSpeed, k, (unsigned)d.size);
        const int n = (int)(d.size / 4) < 48 ? (int)(d.size / 4) : 48;
        for (int i = 0; i < n; i++) {
            float fv; int32_t iv;
            memcpy(&fv, b + i * 4, 4); memcpy(&iv, b + i * 4, 4);
            const bool asInt = (iv != 0 && iv > -1000000 && iv < 1000000 && (std::fabs(fv) < 1e-30f));
            if (asInt) fprintf(f, ",i:%d", iv); else fprintf(f, ",%.5g", fv);
        }
        fprintf(f, "\n");
        if ((++rows % 200) == 0) fflush(f);
    }
    it->second.clear();
}
// Once every 20 s (lock held): which buffers are read back, how big, and which kernels wrote them.
static void toolSummary() {
    static ULONGLONG next = 0;
    const ULONGLONG now = GetTickCount64();
    if (!g_diag) return;
    if (g_inVeh && !g_cpSeqWant && g_cpSeq.empty()) g_cpSeqWant = true;
    else if (g_cpSeqWant) { g_cpSeqWant = false; logf("tool probe: compute kernels in one frame:%s", g_cpSeq.c_str()); }
    if (now < next) return;
    next = now + 20000;  // (lock already held: called from endFrame)
    if (g_dlCount.empty()) return;
    logf("tool probe: buffers read back by the game (last 20 s):");
    for (auto &c : g_dlCount) logf("  buffer #%d: %u bytes, %u reads, written by %s", c.first, (unsigned)g_dlSize[c.first], c.second, g_bufWriters.count(c.first) ? g_bufWriters[c.first].c_str() : "(no compute kernel seen)");
    g_dlCount.clear();
}

// v1.1.8: what is remembered about a transfer buffer goes with it. SDL gives the address of a freed one to the next, which can be
// smaller: the range remembered for the old one was then read past the new one's end (crash while the game drew pictures of mods).
static SDL_GPUTransferBuffer *SDLCALL H_SDL_CreateGPUTransferBuffer(SDL_GPUDevice *dev, const SDL_GPUTransferBufferCreateInfo *ci) {
    SDL_GPUTransferBuffer *tb = g_real.SDL_CreateGPUTransferBuffer(dev, ci);
    if (tb && ci) { Lock l; g_tbPtr.erase(tb); g_tbPart.erase(tb); g_dlPend.erase(tb); g_tbSize.created(tb, ci->size); }
    return tb;
}
static void SDLCALL H_SDL_ReleaseGPUTransferBuffer(SDL_GPUDevice *dev, SDL_GPUTransferBuffer *tb) {
    if (tb) { Lock l; g_tbPtr.erase(tb); g_tbPart.erase(tb); g_dlPend.erase(tb); g_tbSize.released(tb); }
    g_real.SDL_ReleaseGPUTransferBuffer(dev, tb);
}
static void *SDLCALL H_SDL_MapGPUTransferBuffer(SDL_GPUDevice *dev, SDL_GPUTransferBuffer *tb, bool cycle) {
    void *p = g_real.SDL_MapGPUTransferBuffer(dev, tb, cycle);
    if (p) { Lock l; g_tbPtr[tb] = p; toolOnMap(tb, p); }
    return p;
}
// v1.0.32: an upload transfer buffer lives in write-combined memory on D3D12, which ordinary CPU reads crawl through (each read
// goes to memory uncached). Streaming loads (SSE4.1 MOVNTDQA) read it a cache line at a time, many times faster.
static void copyFromWc(unsigned char *dst, const unsigned char *src, size_t n) {
    const size_t head = (16 - ((uintptr_t)src & 15)) & 15;
    if (head >= n) { memcpy(dst, src, n); return; }
    memcpy(dst, src, head);
    dst += head; src += head; n -= head;
    _mm_mfence();
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m128i a = _mm_stream_load_si128((__m128i *)(src + i)), b = _mm_stream_load_si128((__m128i *)(src + i + 16));
        __m128i c = _mm_stream_load_si128((__m128i *)(src + i + 32)), d = _mm_stream_load_si128((__m128i *)(src + i + 48));
        _mm_storeu_si128((__m128i *)(dst + i), a); _mm_storeu_si128((__m128i *)(dst + i + 16), b);
        _mm_storeu_si128((__m128i *)(dst + i + 32), c); _mm_storeu_si128((__m128i *)(dst + i + 48), d);
    }
    for (; i + 16 <= n; i += 16) _mm_storeu_si128((__m128i *)(dst + i), _mm_stream_load_si128((__m128i *)(src + i)));
    if (i < n) memcpy(dst + i, src + i, n - i);
}
static bool SDLCALL H_SDL_WaitForGPUFences(SDL_GPUDevice *dev, bool all, SDL_GPUFence *const *f, Uint32 n) {
    const double t0 = qpcNow();
    const bool r = g_real.SDL_WaitForGPUFences(dev, all, f, n);
    g_tfGWait += qpcToMs(qpcNow() - t0);
    g_tfGWaitN++;
    return r;
}
static bool SDLCALL H_SDL_WaitForGPUIdle(SDL_GPUDevice *dev) {
    const double t0 = qpcNow();
    const bool r = g_real.SDL_WaitForGPUIdle(dev);
    g_tfGWait += qpcToMs(qpcNow() - t0);
    g_tfGWaitN++;
    return r;
}
// v1.1.8-test18: grade sticks flickered where their colour bands and the ribbon's knot lie in one plane (box_stack.h). Only the rows the graphics
// card gets are changed: the copy keeps the game's sizes, by which the cab lock knows its parts.
static void spreadBoxes(const TbSpan &sp, unsigned char *mapped) {
    static std::vector<boxes::Box> work;
    const Uint32 skip = ((Uint32)sp.phase + 96 - sp.snapLo % 96) % 96;
    if (sp.snap.size() < skip + 96u || (sp.snapLo + skip) % 4) return;
    const double t0 = qpcNow();
    const float *rows = (const float *)(sp.snap.data() + skip);
    const int n = (int)((sp.snap.size() - skip) / 96);
    const int wide = boxes::spread(rows, n, work, [&](int row, const float *m) { memcpy(mapped + sp.snapLo + skip + (size_t)row * 96, m, 48); });
    static int most = 0, logs = 0;
    static double slow = 0.0;
    const double ms = qpcToMs(qpcNow() - t0);
    static size_t thin = 0;
    if ((logs == 0 || wide > most || work.size() > 2 * thin || ms > slow * 1.5 + 0.2) && logs < 30) {
        logs++;
        thin = (std::max)(thin, work.size());
        most = (std::max)(most, wide); slow = (std::max)(slow, ms);
        logf("grade sticks: %d boxes with shared faces set apart (%d thin ones among %d parts, %.2f ms)", wide, (int)work.size(), n, ms);
    }
}
static void SDLCALL H_SDL_UnmapGPUTransferBuffer(SDL_GPUDevice *dev, SDL_GPUTransferBuffer *tb) {
    {
        Lock l;
        auto it = g_tbPtr.find(tb);
        if (it != g_tbPtr.end()) {
            auto pt = g_tbPart.find(tb);
            if (pt != g_tbPart.end() && pt->second.hi > pt->second.lo && pt->second.hi - pt->second.lo <= (32u << 20) && g_tbSize.holds(tb, pt->second.lo, pt->second.hi)) {
                TbSpan &sp = pt->second;
                const double t0 = qpcNow();
                sp.snap.resize(sp.hi - sp.lo);
                copyFromWc(sp.snap.data(), (const unsigned char *)it->second + sp.lo, sp.hi - sp.lo);
                g_tfCopy += qpcToMs(qpcNow() - t0);
                g_tfCopyB += (double)(sp.hi - sp.lo);
                sp.snapLo = sp.lo;
                sp.snapOk = true;
                if (g_boxSpread && sp.phase >= 0) spreadBoxes(sp, (unsigned char *)it->second);
            }
            g_tbPtr.erase(it);
        }
    }
    g_real.SDL_UnmapGPUTransferBuffer(dev, tb);
}
static void SDLCALL H_SDL_UploadToGPUBuffer(SDL_GPUCopyPass *cp, const SDL_GPUTransferBufferLocation *src, const SDL_GPUBufferRegion *dst, bool cycle) {
    PartBuf *pb = nullptr;
    if (src && dst && src->transfer_buffer) { Lock l; pb = partBufFind(dst->buffer); }
    if (pb) {
        Lock l;
        TbSpan &sp = g_tbPart[src->transfer_buffer];
        const Uint32 lo = src->offset, hi = src->offset + dst->size;
        const int ph = dst->offset % 96 == 0 && dst->size % 96 == 0 ? (int)(lo % 96) : -2;
        if (sp.phase >= 0 && ph != sp.phase) { static int told = 0; if (told++ < 3) logf("grade sticks: the rows do not keep their place in the buffer (%d, %d), left as they are", sp.phase, ph); }
        sp.phase = sp.phase == -1 || sp.phase == ph ? ph : -2;
        if (sp.snapOk && lo >= sp.snapLo && hi <= sp.snapLo + (Uint32)sp.snap.size() && (dst->offset % 96) == 0 && (dst->size % 96) == 0) {
            const size_t first = dst->offset / 96, cnt = dst->size / 96;
            if (pb->frame != g_frame) { pb->rows.clear(); pb->frame = g_frame; }
            if (pb->rows.size() < (first + cnt) * 24) pb->rows.resize((first + cnt) * 24, 0.0f);
            memcpy(&pb->rows[first * 24], &sp.snap[lo - sp.snapLo], dst->size);
        }
        if (lo < sp.lo) sp.lo = lo;  // remembered for the next unmap of this transfer buffer
        if (hi > sp.hi) sp.hi = hi;
    }
    g_real.SDL_UploadToGPUBuffer(cp, src, dst, cycle);
}
static void SDLCALL H_SDL_BindGPUFragmentStorageBuffers(SDL_GPURenderPass *a, Uint32 b, SDL_GPUBuffer *const *c, Uint32 d) {
    recArr(a, OP_SBUF_F, b, c, d, sizeof *c);
    g_real.SDL_BindGPUFragmentStorageBuffers(a, b, c, d);
}

static void noteDraw(SDL_GPURenderPass *a, const char *kind, Uint32 n) {
    if (!g_collect) return;
    Lock l;
    auto it = g_passByPtr.find(a);
    if (it != g_passByPtr.end()) g_passes[it->second].draws++;
    if (traceOn()) tracef("  DRAW %s count=%u", kind, n);
}

static void SDLCALL H_SDL_DrawGPUPrimitives(SDL_GPURenderPass *a, Uint32 b, Uint32 c, Uint32 d, Uint32 e) {
    if (g_fpSkip) { g_fpHidden++; if (g_skinPipe.size() < 64) g_skinPipe.insert(g_lastPipe); return; }
    waterDraw(a, c);
    if (!g_flakePipe.empty() && g_flakePipe.count(g_lastPipe)) {
        g_rain.drawn(g_flake, c);
        static int told = 0;
        if (told < 6 && air::Rain::falls(g_flake) && (told == 0 || g_frame % 1200 == 0)) { told++; logf("rain: %u drops (most seen %.0f), opacity %.2f, streaks %.2f m, box %.0f x %.0f m", c, g_rain.most, g_flake[7], g_flake[11], g_flake[0], g_flake[1]); }
    }
    noteDraw(a, "prim", b);
    if (g_dual) { Lock l; if (RecPass *rp = recFor(a)) { RecOp &o = recOp(*rp, OP_DRAW); o.a = b; o.b = c; o.c = d; o.d = e; } }
    g_real.SDL_DrawGPUPrimitives(a, b, c, d, e);
}
static void SDLCALL H_SDL_DrawGPUIndexedPrimitives(SDL_GPURenderPass *a, Uint32 b, Uint32 c, Uint32 d, Sint32 e, Uint32 f) {
    if (g_fpSkip) { g_fpHidden++; if (g_skinPipe.size() < 64) g_skinPipe.insert(g_lastPipe); return; }
    waterDraw(a, c);
    noteDraw(a, "indexed", b);
    if (a == g_uiPassPtr && g_hudN < 512) g_hud[g_hudN++] = HudDraw{g_uiScis, b, c};
    if (g_dual) {
        Lock l;
        if (RecPass *rp = recFor(a)) { RecOp &o = recOp(*rp, OP_DRAWI); o.a = b; o.b = c; o.c = d; o.d = (uint32_t)e; o.e = f; }
    }
    g_real.SDL_DrawGPUIndexedPrimitives(a, b, c, d, e, f);
}
static void SDLCALL H_SDL_DrawGPUPrimitivesIndirect(SDL_GPURenderPass *a, SDL_GPUBuffer *b, Uint32 c, Uint32 d) {
    if (g_fpSkip) { g_fpHidden++; if (g_skinPipe.size() < 64) g_skinPipe.insert(g_lastPipe); return; }
    noteDraw(a, "indirect", d);
    waterDraw(a, 0);
    if (g_dual) { Lock l; if (RecPass *rp = recFor(a)) { RecOp &o = recOp(*rp, OP_DRAWIND); o.p = b; o.a = c; o.b = d; } }
    g_real.SDL_DrawGPUPrimitivesIndirect(a, b, c, d);
}
static void SDLCALL H_SDL_DrawGPUIndexedPrimitivesIndirect(SDL_GPURenderPass *a, SDL_GPUBuffer *b, Uint32 c, Uint32 d) {
    if (g_fpSkip) { g_fpHidden++; if (g_skinPipe.size() < 64) g_skinPipe.insert(g_lastPipe); return; }
    noteDraw(a, "indexed-indirect", d);
    waterDraw(a, 0);
    if (g_dual) { Lock l; if (RecPass *rp = recFor(a)) { RecOp &o = recOp(*rp, OP_DRAWIIND); o.p = b; o.a = c; o.b = d; } }
    g_real.SDL_DrawGPUIndexedPrimitivesIndirect(a, b, c, d);
}


static void SDLCALL H_SDL_BlitGPUTexture(SDL_GPUCommandBuffer *a, const SDL_GPUBlitInfo *b) {
    if (g_stereo && b && g_eyeTex[0] && b->destination.texture == g_swapTex && g_eyeW == g_swapW && g_eyeH == g_swapH) {
        SDL_GPUBlitInfo bi = *b;
        bi.destination.texture = g_eyeTex[g_eye];  // the game's LDR->swapchain blit lands in this frame's eye image
        g_real.SDL_BlitGPUTexture(a, &bi);
        if (g_dual && g_eyeTex[1] && !g_replayOk && g_statPasses > 0) {  // right eye: same blit from the right-eye twin
            Lock l;
            SDL_GPUBlitInfo b2 = *b;
            b2.source.texture = cloneOf(b->source.texture, false);
            b2.destination.texture = g_eyeTex[1];
            g_real.SDL_BlitGPUTexture(a, &b2);
            g_replayOk = true;
        }
        return;
    }
    g_real.SDL_BlitGPUTexture(a, b);
}

static void SDLCALL H_SDL_PushGPUVertexUniformData(SDL_GPUCommandBuffer *a, Uint32 b, const void *c, Uint32 d) {
    float buf[kCamMax / 4], plants[532];
    if (b == 1 && c && d == sizeof g_flake) memcpy(g_flake, c, sizeof g_flake);
    if (b == 0 && c && d == sizeof plants && g_xrOk && !g_flat && !g_flatOnly && g_air.graphics) {  // grass and trees: in every pass alike (picture, shadows, mirrors)
        memcpy(plants, c, sizeof plants);
        const air::Settings now = g_air.active();
        air::grassBlock(plants, now.grassTall, now.grassSway);
        plants[tree::kSway] = g_treeVs ? now.treeSway : 0.0f;
        c = plants;
        static bool told = false;
        static float at[4] = {};
        const float *p = plants + 64;
        if (!told && g_treeVs && g_frame > 600) {  // the wind is worked out from these: they must be alike in all passes of a frame
            static unsigned long long f0 = ~0ull;
            static unsigned n = 0;
            if (f0 != g_frame) { if (n > 1) { told = true; logf("trees: %u passes of a frame agree on place and time", n); } f0 = g_frame; n = 0; }
            if (n && (std::fabs(at[0] - p[0]) > 0.001f || std::fabs(at[1] - p[2]) > 0.001f || at[2] != p[6])) { told = true; logf("trees: passes of a frame differ: place %.3f %.3f / %.3f %.3f, time %.3f / %.3f", at[0], at[1], p[0], p[2], at[2], p[6]); }
            at[0] = p[0]; at[1] = p[2]; at[2] = p[6]; n++;
        }
    }
    const void *use = c;
    { Lock l; if (c) { if (g_collect) scanUniform("VERT", a, b, c, d); if (g_dual) recPush(a, 0, b, c, d); 
        if (b == 0) {  // the next object: the hiding ends
            g_fpSkip = false;
            if (d == 240) { memcpy(g_last240Any, (const float *)c + 28, sizeof g_last240Any); memcpy(g_ride240, (const float *)c + 16, sizeof g_ride240); }
        }
        if (b == 1 && d == 5120 && !g_flat) { fpOnSkinned(a); }
        use = maybePatch(a, c, d, buf, 0, b);
        if (g_rcCapFrom != ~0ull && b < 4 && d <= 65536) g_cmd[a].sent[0][b].assign((const unsigned char *)use, (const unsigned char *)use + d); } }
    g_real.SDL_PushGPUVertexUniformData(a, b, use, d);
}
static void SDLCALL H_SDL_PushGPUFragmentUniformData(SDL_GPUCommandBuffer *a, Uint32 b, const void *c, Uint32 d) {
    float buf[kCamMax / 4], lit[532];
    if (b == 0 && c && d == sizeof lit && g_xrOk && !g_flat && !g_flatOnly) {  // the shadows of our clouds: in the picture and the mirrors alike
        g_cloudLit = airOwnClouds();
        if (g_cloudLit) { memcpy(lit, c, sizeof lit); air::cloudLight(lit, g_air.active()); c = lit; }
    }
    const void *use = c;
    { Lock l; if (c) { if (g_collect) scanUniform("FRAG", a, b, c, d); if (g_dual) recPush(a, 1, b, c, d); use = maybePatch(a, c, d, buf, 1, b);
        if (g_rcCapFrom != ~0ull && b < 4 && d <= 65536) g_cmd[a].sent[1][b].assign((const unsigned char *)use, (const unsigned char *)use + d); } }
    g_real.SDL_PushGPUFragmentUniformData(a, b, use, d);
}

static bool finishSubmit(SDL_GPUCommandBuffer *a, SDL_GPUTexture **swapTex = nullptr) {
    Lock l;
    auto it = g_cmd.find(a);
    const bool swap = (it != g_cmd.end()) && it->second.acquiredSwap;
    if (swapTex) *swapTex = swap ? it->second.swapTex : nullptr;
    if (it != g_cmd.end()) g_cmd.erase(it);
    return swap;
}

// v1.0.29: the game's crosshair sits in the middle of its HUD. While the aim marker is up, a small transparent square is copied
// over the middle of the HUD picture (after the game drew it, before it goes to the headset), so only the marker shows.
static void hideCrosshair(SDL_GPUCommandBuffer *cmd) {
    if (!g_aimHideCross || g_aimInit <= 0 || !g_uiTex || g_uiPassesThisFrame == 0 || !aimWanted()) return;
    static SDL_GPUTexture *clear = nullptr;
    static SDL_GPUTextureFormat fmt = SDL_GPU_TEXTUREFORMAT_INVALID;
    static Uint32 side = 0;
    const Uint32 want = (std::max)(16u, (Uint32)std::lround(0.045f * (float)g_uiTexH));
    if (!clear || fmt != g_uiTexFmt || side != want) {
        if (clear) g_real.SDL_ReleaseGPUTexture(g_device, clear);
        SDL_GPUTextureCreateInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.type = SDL_GPU_TEXTURETYPE_2D;
        ci.format = g_uiTexFmt;
        ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = ci.height = want;
        ci.layer_count_or_depth = 1;
        ci.num_levels = 1;
        clear = g_real.SDL_CreateGPUTexture(g_device, &ci);
        fmt = g_uiTexFmt;
        side = want;
        if (!clear) return;
        SDL_GPUColorTargetInfo ct;
        memset(&ct, 0, sizeof ct);
        ct.texture = clear;
        ct.load_op = SDL_GPU_LOADOP_CLEAR;
        ct.store_op = SDL_GPU_STOREOP_STORE;
        SDL_GPURenderPass *rp = g_real.SDL_BeginGPURenderPass(cmd, &ct, 1, nullptr);  // transparent black
        if (rp) g_real.SDL_EndGPURenderPass(rp);
        logf("aim marker: the game's crosshair is hidden under a %ux%u clear square in the middle of the HUD (%ux%u)", want, want, g_uiTexW, g_uiTexH);
    }
    if (side > g_uiTexW || side > g_uiTexH) return;
    SDL_GPUCopyPass *cp = g_real.SDL_BeginGPUCopyPass(cmd);
    if (!cp) return;
    SDL_GPUTextureLocation src, dst;
    memset(&src, 0, sizeof src);
    memset(&dst, 0, sizeof dst);
    src.texture = clear;
    dst.texture = g_uiTex;
    dst.x = (g_uiTexW - side) / 2;
    dst.y = (g_uiTexH - side) / 2;
    g_real.SDL_CopyGPUTextureToTexture(cp, &src, &dst, side, side, 1, false);
    g_real.SDL_EndGPUCopyPass(cp);
}

// Flat menu: the panel image goes into a texture of its own and is blitted over the game's picture, in the middle of the window.
static void flatMenuDraw(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *swap) {
    if (!flatMenu() || !g_panelOpen || !swap || !g_device || !g_window) return;
    if (g_panelDirty || g_panelPix.empty()) drawPanel();
    if (g_panelPix.size() != (size_t)PANEL_W * PANEL_H * 4) return;
    static SDL_GPUTexture *tex = nullptr;
    static SDL_GPUTransferBuffer *tb = nullptr;
    static SDL_GPUTextureFormat texFmt = SDL_GPU_TEXTUREFORMAT_INVALID;
    static unsigned ver = ~0u;
    const SDL_GPUTextureFormat sf = g_real.SDL_GetGPUSwapchainTextureFormat(g_device, g_window);
    const bool srgb = sf == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB || sf == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
    const SDL_GPUTextureFormat want = srgb ? SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    if (!tex || texFmt != want) {
        if (tex) g_real.SDL_ReleaseGPUTexture(g_device, tex);
        SDL_GPUTextureCreateInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.type = SDL_GPU_TEXTURETYPE_2D;
        ci.format = want;
        ci.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = PANEL_W;
        ci.height = PANEL_H;
        ci.layer_count_or_depth = 1;
        ci.num_levels = 1;
        tex = g_real.SDL_CreateGPUTexture(g_device, &ci);
        texFmt = want;
        ver = ~0u;
        logf("flat menu: panel texture %dx%d %s (swapchain format %d)", PANEL_W, PANEL_H, tex ? "ok" : "FAILED", (int)sf);
        if (!tex) return;
    }
    if (!tb) {
        SDL_GPUTransferBufferCreateInfo tci;
        memset(&tci, 0, sizeof tci);
        tci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        tci.size = (Uint32)g_panelPix.size();
        tb = g_real.SDL_CreateGPUTransferBuffer(g_device, &tci);
        if (!tb) return;
    }
    if (ver != g_panelVer) {
        void *m = g_real.SDL_MapGPUTransferBuffer(g_device, tb, true);
        if (!m) return;
        memcpy(m, g_panelPix.data(), g_panelPix.size());
        g_real.SDL_UnmapGPUTransferBuffer(g_device, tb);
        SDL_GPUCopyPass *cp = g_real.SDL_BeginGPUCopyPass(cmd);
        if (!cp) return;
        SDL_GPUTextureTransferInfo src;
        memset(&src, 0, sizeof src);
        src.transfer_buffer = tb;
        src.pixels_per_row = PANEL_W;
        src.rows_per_layer = PANEL_H;
        SDL_GPUTextureRegion dst;
        memset(&dst, 0, sizeof dst);
        dst.texture = tex;
        dst.w = PANEL_W;
        dst.h = PANEL_H;
        dst.d = 1;
        g_real.SDL_UploadToGPUTexture(cp, &src, &dst, false);
        g_real.SDL_EndGPUCopyPass(cp);
        ver = g_panelVer;
    }
    const Uint32 W = g_realSwapW ? g_realSwapW : g_swapW, H = g_realSwapH ? g_realSwapH : g_swapH;
    if (W < 64 || H < 64) return;
    const float k = std::fmin(std::fmin(0.85f * (float)H / (float)PANEL_H, 0.7f * (float)W / (float)PANEL_W), 2.5f);
    SDL_GPUBlitInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.source.texture = tex;
    bi.source.w = PANEL_W;
    bi.source.h = PANEL_H;
    bi.destination.texture = swap;
    bi.destination.w = (Uint32)(PANEL_W * k);
    bi.destination.h = (Uint32)(PANEL_H * k);
    bi.destination.x = (W - bi.destination.w) / 2;
    bi.destination.y = (H - bi.destination.h) / 2;
    bi.load_op = SDL_GPU_LOADOP_LOAD;
    bi.filter = SDL_GPU_FILTER_LINEAR;
    g_real.SDL_BlitGPUTexture(cmd, &bi);
}

static bool SDLCALL H_SDL_SubmitGPUCommandBuffer(SDL_GPUCommandBuffer *a) {
    SDL_GPUTexture *st = nullptr;
    const bool swap = finishSubmit(a, &st);
    if (swap) { hideCrosshair(a); compositeSBS(a); flatMenuDraw(a, st); }
    const double t0 = qpcNow();
    bool r = g_real.SDL_SubmitGPUCommandBuffer(a);
    g_tfSub += qpcToMs(qpcNow() - t0);
    if (swap) onFrameSubmitted();
    return r;
}

static SDL_GPUFence *SDLCALL H_SDL_SubmitGPUCommandBufferAndAcquireFence(SDL_GPUCommandBuffer *a) {
    SDL_GPUTexture *st = nullptr;
    const bool swap = finishSubmit(a, &st);
    if (swap) { hideCrosshair(a); compositeSBS(a); flatMenuDraw(a, st); }
    const double t0 = qpcNow();
    SDL_GPUFence *r = g_real.SDL_SubmitGPUCommandBufferAndAcquireFence(a);
    g_tfSub += qpcToMs(qpcNow() - t0);
    if (swap) onFrameSubmitted();
    return r;
}

static bool SDLCALL H_SDL_SetGPUSwapchainParameters(SDL_GPUDevice *a, SDL_Window *b, SDL_GPUSwapchainComposition c,
                                                    SDL_GPUPresentMode d) {
    g_gamePresent = (int)d;
    if (g_flat) return g_real.SDL_SetGPUSwapchainParameters(a, b, c, d);  // flat mode: as the game wants it
    if (g_xrOk && g_forceImmediate && d != SDL_GPU_PRESENTMODE_IMMEDIATE &&
        g_real.SDL_WindowSupportsGPUPresentMode(a, b, SDL_GPU_PRESENTMODE_IMMEDIATE)) {
        logf("game set present mode %d -> forcing IMMEDIATE", (int)d);
        d = SDL_GPU_PRESENTMODE_IMMEDIATE;
    }
    return g_real.SDL_SetGPUSwapchainParameters(a, b, c, d);
}

// Is the caller the HUD's frame start (ImGui_ImplSDL3_NewFrame)? It is the one function of the game that calls SDL_GetWindowSize,
// SDL_GetWindowSizeInPixels and SDL_WarpMouseInWindow. Its calls go through small jump stubs to the SDL function table, so the
// function's code says which SDL functions it calls; no address is built in and a game update does not matter.
static JumpTable *g_gameTable = nullptr;
static bool hudFunction(const unsigned char *ret) {
    DWORD64 base = 0;
    const RUNTIME_FUNCTION *rf = RtlLookupFunctionEntry((DWORD64)ret, &base, nullptr);
    if (!rf || !g_gameTable || base != (DWORD64)GetModuleHandleA(nullptr)) return false;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + ((const IMAGE_DOS_HEADER *)base)->e_lfanew);
    const unsigned char *lo = (const unsigned char *)base, *hi = lo + nt->OptionalHeader.SizeOfImage;
    const unsigned char *p = lo + rf->BeginAddress, *end = lo + rf->EndAddress;
    if (end - p > 0x4000) return false;
    const void *want[3] = {&g_gameTable->SDL_GetWindowSize, &g_gameTable->SDL_GetWindowSizeInPixels, &g_gameTable->SDL_WarpMouseInWindow};
    unsigned got = 0;
    for (; p + 5 <= end; p++) {
        if (*p != 0xE8) continue;
        int32_t rel;
        memcpy(&rel, p + 1, 4);
        const unsigned char *t = p + 5 + rel;
        if (t < lo + 0x1000 || t + 16 > lo + nt->OptionalHeader.BaseOfCode + nt->OptionalHeader.SizeOfCode) continue;
        if (*t == 0x48) t++;  // jmp qword ptr [rip + x], with or without the prefix
        if (t[0] != 0xFF || t[1] != 0x25) continue;
        memcpy(&rel, t + 2, 4);
        const unsigned char *slot = t + 6 + rel;
        if (slot < lo || slot >= hi) continue;
        for (int i = 0; i < 3; i++) if (slot == want[i]) got |= 1u << i;
    }
    return got == 7;
}
static bool hudCaller(const void *ret) {
    static std::mutex mx;
    static std::unordered_map<const void *, bool> known;
    std::lock_guard<std::mutex> g(mx);
    auto it = known.find(ret);
    if (it != known.end()) return it->second;
    const bool hud = hudFunction((const unsigned char *)ret);
    if (hud) logf("hud: the game's HUD asks for the window size at %p; it gets its own", ret);
    return known[ret] = hud;
}

static bool SDLCALL H_SDL_GetWindowSizeInPixels(SDL_Window *a, int *w, int *h) {
    const bool r = g_real.SDL_GetWindowSizeInPixels(a, w, h);
    if (r && w && h && *w > 0 && *h > 0 && hudCaller(_ReturnAddress())) {
        Uint32 uw = (Uint32)*w, uh = (Uint32)*h;
        if (!g_hudOwn && sizeChanged()) reportSize(&uw, &uh);
        g_hudW = uw; g_hudH = uh;
        *w = (int)uw; *h = (int)uh;
        return r;
    }
    if (r && sizeChanged()) {
        Uint32 uw = w && *w > 0 ? (Uint32)*w : 0, uh = h && *h > 0 ? (Uint32)*h : 0;
        reportSize(&uw, &uh);
        if (w && uw) *w = (int)uw;
        if (h && uh) *h = (int)uh;
    }
    return r;
}

// v0.9.88 steady game clock. The game moves its vehicles by the time its last frame took, measured when its loop starts. That
// moment shifts by a few ms from frame to frame (waits for the GPU and the headset), while the headset shows the frames at a fixed
// rate, so a turning vehicle turned 0.6 deg in one frame and 1.1 deg in the next (the head, predicted by the headset, stays smooth).
// The game's SDL clock is shifted so that at each frame start it has moved on exactly as far as the headset's display time
// (one display period, two after a missed frame). It runs at real speed in between and never goes backwards.
static std::atomic<long long> g_clkOff{0};      // added to the real clock (ns)
static std::atomic<long long> g_clkLastNs{0}, g_clkLastPc{0}, g_clkLastMs{0};  // last values handed out (never go back)
static unsigned long long g_clkCalls[3] = {0, 0, 0};
// v0.9.92: the game reads SDL_GetPerformanceCounter once per frame (its frame timer), but late in the frame, after a varying
// amount of its own work (4..7 ms). With the clock running at real speed after the frame start, the time it measured still
// followed the real frame lengths (12.2 / 16.6 ms in a 6-frame cycle on a busy PC), so a turning excavator moved 0.8x then
// 1.2x per frame. The performance counter is now held at the frame start's value; it only runs on if no new frame comes
// within CLK_HOLD_NS (loading), so code that waits for time to pass cannot hang.
static std::atomic<long long> g_clkFrameNs{0};   // real SDL_GetTicksNS at the last frame start (0 = not holding)
static const long long CLK_HOLD_NS = 40000000LL;
// v0.9.94: the hold is off again. In the headset test (4 vehicles, 90 Hz) it made turning less even than with no steady clock
// at all (turn step jitter 15..26 % against 6..12 % off) and the steps followed the real frame length the wrong way round
// (correlation -0.64..-0.87): the game uses another clock as well, so holding only this one splits the two apart.
static const bool g_clkHold = false;
static long long clkMono(std::atomic<long long> &last, long long v) {
    long long p = last.load(std::memory_order_relaxed);
    while (v > p && !last.compare_exchange_weak(p, v, std::memory_order_relaxed)) {}
    return v > p ? v : p;
}
static void clockFrame() {
    static long long lastPdt = 0, anchor = 0;
    static int nResync = 0, nLog = 0;
    const long long now = (long long)g_real.SDL_GetTicksNS();
    long long off = g_clkOff.load();
    const long long pdt = g_xrFrameValid ? vrxr::displayTimeNs() : 0;
    if (!g_gameClock || pdt <= 0) {
        if (off != 0 && !g_gameClock) logf("game clock: steady clock off");
        // keep the clock continuous when switching off: fold the offset in slowly is not needed, the monotonic guard holds it
        g_clkOff = 0; lastPdt = 0; anchor = 0;
        g_clkFrameNs = 0;
        return;
    }
    const long long cur = now + off;  // the game's clock now, if nothing changes
    long long want = lastPdt > 0 ? anchor + (pdt - lastPdt) : cur;
    const long long err = want - cur;
    if (lastPdt <= 0 || pdt - lastPdt <= 0 || pdt - lastPdt > 100000000LL || err > 30000000LL || err < -30000000LL) {
        if (lastPdt > 0 && nResync++ < 20) logf("game clock: resynced (display step %.1f ms, clock off by %.1f ms)", (pdt - lastPdt) * 1e-6, err * 1e-6);
        want = cur;
    } else want -= err / 50;  // keep the long-term rate equal to real time (2 % of the difference per frame)
    anchor = want;
    lastPdt = pdt;
    g_clkOff = want - now;
    g_clkFrameNs = now;
    if ((g_frame % 1800) == 900 && nLog++ < 40)
        logf("game clock: steady, offset %.2f ms; the game read SDL_GetTicksNS %llu, SDL_GetTicks %llu, SDL_GetPerformanceCounter %llu times so far", (want - now) * 1e-6,
             g_clkCalls[0], g_clkCalls[1], g_clkCalls[2]);
}
static Uint64 SDLCALL H_SDL_GetTicksNS(void) {
    g_clkCalls[0]++;
    const long long v = (long long)g_real.SDL_GetTicksNS() + g_clkOff.load(std::memory_order_relaxed);
    return (Uint64)clkMono(g_clkLastNs, v < 0 ? 0 : v);
}
static Uint64 SDLCALL H_SDL_GetTicks(void) {
    g_clkCalls[1]++;
    const long long v = ((long long)g_real.SDL_GetTicksNS() + g_clkOff.load(std::memory_order_relaxed)) / 1000000LL;
    return (Uint64)clkMono(g_clkLastMs, v < 0 ? 0 : v);
}
static Uint64 SDLCALL H_SDL_GetPerformanceCounter(void) {
    g_clkCalls[2]++;
    static const long long freq = (long long)g_real.SDL_GetPerformanceFrequency();
    long long off = g_clkOff.load(std::memory_order_relaxed);
    const long long fns = g_clkFrameNs.load(std::memory_order_relaxed);
    if (fns > 0 && g_clkHold) {  // held at the frame start: subtract the real time since then (up to CLK_HOLD_NS)
        const long long el = (long long)g_real.SDL_GetTicksNS() - fns;
        off -= el < 0 ? 0 : (el > CLK_HOLD_NS ? CLK_HOLD_NS : el);
    }
    const long long v = (long long)g_real.SDL_GetPerformanceCounter() + (freq > 0 ? (long long)((double)off * (double)freq * 1e-9) : 0);
    return (Uint64)clkMono(g_clkLastPc, v);
}
static SDL_Gamepad *SDLCALL H_SDL_OpenGamepad(SDL_JoystickID a) {
    SDL_Gamepad *p = g_real.SDL_OpenGamepad(a);
    logf("game: SDL_OpenGamepad(%u) -> %p (%s)", (unsigned)a, (void *)p, p && g_real.SDL_GetGamepadName ? g_real.SDL_GetGamepadName(p) : "?");
    return p;
}
static Sint16 SDLCALL H_SDL_GetGamepadAxis(SDL_Gamepad *a, SDL_GamepadAxis b) {
    g_padAxisCalls++;
    if (g_panelOpen) return 0;
    return g_real.SDL_GetGamepadAxis(a, b);
}
static bool SDLCALL H_SDL_GetGamepadButton(SDL_Gamepad *a, SDL_GamepadButton b) {
    g_padBtnCalls++;
    if (g_panelOpen) return false;
    return g_real.SDL_GetGamepadButton(a, b);
}

// ---------------------------------------------------------------------------
// Diagnostics for force feedback: log what the game itself does with joysticks, rumble and haptic (force feedback) effects.
// The first 25 calls of each kind are logged, then every 500th.
// ---------------------------------------------------------------------------
static unsigned g_dgN[16];
static bool dgShould(int k) { const unsigned n = ++g_dgN[k]; return n <= 25 || n % 500 == 0; }
static SDL_Joystick *SDLCALL H_SDL_OpenJoystick(SDL_JoystickID a) {
    SDL_Joystick *p = g_real.SDL_OpenJoystick(a);
    if (dgShould(0)) { Lock l; logf("game: SDL_OpenJoystick(%u) -> %p (%s)", (unsigned)a, (void *)p, p && g_real.SDL_GetJoystickName ? g_real.SDL_GetJoystickName(p) : "?"); }
    return p;
}
static Sint16 SDLCALL H_SDL_GetJoystickAxis(SDL_Joystick *a, int b) {
    g_diagGameAxisCalls++;
    return g_real.SDL_GetJoystickAxis(a, b);
}
static bool SDLCALL H_SDL_RumbleJoystick(SDL_Joystick *a, Uint16 lo, Uint16 hi, Uint32 ms) {
    if (dgShould(1)) { Lock l; logf("game: SDL_RumbleJoystick(low %u, high %u, %u ms)", (unsigned)lo, (unsigned)hi, (unsigned)ms); }
    return g_real.SDL_RumbleJoystick(a, lo, hi, ms);
}
static bool SDLCALL H_SDL_RumbleGamepad(SDL_Gamepad *a, Uint16 lo, Uint16 hi, Uint32 ms) {
    if (dgShould(2)) { Lock l; logf("game: SDL_RumbleGamepad(low %u, high %u, %u ms)", (unsigned)lo, (unsigned)hi, (unsigned)ms); }
    return g_real.SDL_RumbleGamepad(a, lo, hi, ms);
}
static SDL_Haptic *SDLCALL H_SDL_OpenHaptic(SDL_HapticID a) {
    SDL_Haptic *p = g_real.SDL_OpenHaptic(a);
    if (dgShould(3)) { Lock l; logf("game: SDL_OpenHaptic(%u) -> %p", (unsigned)a, (void *)p); }
    return p;
}
static SDL_Haptic *SDLCALL H_SDL_OpenHapticFromJoystick(SDL_Joystick *a) {
    SDL_Haptic *p = g_real.SDL_OpenHapticFromJoystick(a);
    if (dgShould(4)) { Lock l; logf("game: SDL_OpenHapticFromJoystick -> %p", (void *)p); }
    return p;
}
static SDL_HapticEffectID SDLCALL H_SDL_CreateHapticEffect(SDL_Haptic *a, const SDL_HapticEffect *e) {
    const SDL_HapticEffectID id = g_real.SDL_CreateHapticEffect(a, e);
    if (dgShould(5)) {
        Lock l;
        logf("game: SDL_CreateHapticEffect type 0x%x -> id %d%s", e ? (unsigned)e->type : 0u, (int)id,
             e && e->type == SDL_HAPTIC_CONSTANT ? "" : "");
        if (e && e->type == SDL_HAPTIC_CONSTANT) logf("  constant: level %d length %u ms", (int)e->constant.level, (unsigned)e->constant.length);
        else if (e && e->type >= SDL_HAPTIC_SINE && e->type <= SDL_HAPTIC_SAWTOOTHDOWN) logf("  periodic: magnitude %d period %u ms length %u ms", (int)e->periodic.magnitude, (unsigned)e->periodic.period, (unsigned)e->periodic.length);
    }
    return id;
}
static bool SDLCALL H_SDL_UpdateHapticEffect(SDL_Haptic *a, SDL_HapticEffectID id, const SDL_HapticEffect *e) {
    if (dgShould(6)) { Lock l; logf("game: SDL_UpdateHapticEffect id %d type 0x%x", (int)id, e ? (unsigned)e->type : 0u); }
    return g_real.SDL_UpdateHapticEffect(a, id, e);
}
static bool SDLCALL H_SDL_RunHapticEffect(SDL_Haptic *a, SDL_HapticEffectID id, Uint32 it) {
    if (dgShould(7)) { Lock l; logf("game: SDL_RunHapticEffect id %d iterations %u", (int)id, (unsigned)it); }
    return g_real.SDL_RunHapticEffect(a, id, it);
}
static bool SDLCALL H_SDL_PlayHapticRumble(SDL_Haptic *a, float str, Uint32 ms) {
    if (dgShould(8)) { Lock l; logf("game: SDL_PlayHapticRumble(strength %.2f, %u ms)", str, (unsigned)ms); }
    return g_real.SDL_PlayHapticRumble(a, str, ms);
}
static bool SDLCALL H_SDL_SetHapticGain(SDL_Haptic *a, int g) {
    if (dgShould(9)) { Lock l; logf("game: SDL_SetHapticGain(%d)", g); }
    return g_real.SDL_SetHapticGain(a, g);
}

// The block only acts in the vehicle cockpit view; in third person and on foot the mouse stays active.
static bool mouseBlockNow() { return !g_flat && !g_flatOnly && g_mouseBlock && g_inVeh && g_cplMode == 2 && !menuCursorNow(); }

// v1.0.8: render scale. The game is told the window has more (or fewer) pixels, and it aims its mouse ray (spray can, drill) with
// the mouse position against that size, while SDL gives the mouse in the real window's units: with 115 % the aim landed short
// of the cursor, towards the top left. Now the whole window looks scaled to the game: its size in window units, the mouse
// positions in events and SDL_GetMouseState, and warps back. Mouse movement (xrel / yrel) is not scaled, so turning stays the same.
static void mouseScaleK(float &kx, float &ky) {  // v1.0.19: the headset's shape is not the window's, so across and down differ
    kx = ky = g_fixW ? 1.0f : (float)g_scaleApplied / 100.0f;
    if (g_realSwapW && g_realSwapH && g_window) {  // the real pixels per window unit stay as they were; only the scale is applied on top
        Uint32 w = g_realSwapW, h = g_realSwapH;
        reportSize(&w, &h);
        kx = (float)w / (float)g_realSwapW;
        ky = (float)h / (float)g_realSwapH;
    }
}
static void mouseK(float &kx, float &ky) {  // the mouse position belongs to the HUD: menus and tools use it against the HUD's size
    if (g_hudW && g_hudH && g_realSwapW && g_realSwapH) { kx = (float)g_hudW / (float)g_realSwapW; ky = (float)g_hudH / (float)g_realSwapH; }
    else mouseScaleK(kx, ky);
}
static bool pollEventInner(SDL_Event *a);
static bool SDLCALL H_SDL_PollEvent(SDL_Event *a) {
    const bool r = pollEventInner(a);
    if (r && a && sizeChanged()) {
        float kx, ky;
        if (a->type == SDL_EVENT_WINDOW_RESIZED) mouseScaleK(kx, ky); else mouseK(kx, ky);
        switch (a->type) {
            case SDL_EVENT_MOUSE_MOTION: a->motion.x *= kx; a->motion.y *= ky; break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: a->button.x *= kx; a->button.y *= ky; break;
            case SDL_EVENT_MOUSE_WHEEL: a->wheel.mouse_x *= kx; a->wheel.mouse_y *= ky; break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:  // a real one (alt-tab, monitor change) carries the window's own size
                if (g_fixW) { a->window.data1 = (Sint32)g_fixW; a->window.data2 = (Sint32)g_fixH; }
                break;
            case SDL_EVENT_WINDOW_RESIZED:
                a->window.data1 = (Sint32)std::lround(a->window.data1 * kx);
                a->window.data2 = (Sint32)std::lround(a->window.data2 * ky);
                break;
            default: break;
        }
    }
    return r;
}
static bool SDLCALL H_SDL_GetWindowSize(SDL_Window *a, int *w, int *h) {
    const bool r = g_real.SDL_GetWindowSize(a, w, h);
    if (r && sizeChanged() && !(g_hudOwn && hudCaller(_ReturnAddress()))) {
        float kx, ky;
        mouseScaleK(kx, ky);
        if (w) *w = (int)std::lround(*w * kx);
        if (h) *h = (int)std::lround(*h * ky);
    }
    return r;
}
static bool pollEventInner(SDL_Event *a) {
    if (a) {  // injected mouse movement for the head-coupled camera
        Lock l;
        if ((std::fabs(g_cplPend[0]) > 0.01f || std::fabs(g_cplPend[1]) > 0.01f || std::fabs(g_msOut[0]) > 0.001f || std::fabs(g_msOut[1]) > 0.001f) && menuCursorNow()) { g_cplPend[0] = g_cplPend[1] = 0; g_msOut[0] = g_msOut[1] = g_msAcc[0] = g_msAcc[1] = 0; }
        if (std::fabs(g_cplPend[0]) > 0.01f || std::fabs(g_cplPend[1]) > 0.01f || std::fabs(g_msOut[0]) > 0.001f || std::fabs(g_msOut[1]) > 0.001f) {
            memset(a, 0, sizeof *a);
            a->type = SDL_EVENT_MOUSE_MOTION;
            a->motion.timestamp = g_real.SDL_GetTicksNS();
            SDL_Window *fw = g_real.SDL_GetKeyboardFocus();
            a->motion.windowID = fw ? g_real.SDL_GetWindowID(fw) : 0;
            { float mx = 0, my = 0; g_real.SDL_GetMouseState(&mx, &my); a->motion.x = mx; a->motion.y = my; }  // keep the cursor where it is
            a->motion.xrel = g_cplPend[0] + g_msOut[0];
            a->motion.yrel = g_cplPend[1] + g_msOut[1];
            g_cplRealPx[0] += g_msOut[0];  // smoothed real mouse counts count as real movement once they reach the game
            g_cplRealPx[1] += g_msOut[1];
            g_cplPend[0] = g_cplPend[1] = 0;
            g_msOut[0] = g_msOut[1] = 0;
            return true;
        }
    }
    bool r = g_real.SDL_PollEvent(a);
    while (r && a) {
        bool drop = false;
        if (g_panelOpen && a->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) drop = true;  // menu open: presses stay in the menu
        else if (g_panelOpen && a->type == SDL_EVENT_MOUSE_MOTION) {  // menu open: the mouse moves the menu cursor, not the game
            if (g_menuDrag) {  // dragging by the title: the menu moves, the cursor stays on it (1 panel pixel = 0.8 / PANEL_W of the distance)
                const float k = 1.2f * 0.8f / (float)PANEL_W;
                g_menuX = clampf(g_menuX + a->motion.xrel * k, -1.2f, 1.2f);
                g_menuY = clampf(g_menuY - a->motion.yrel * k, -0.9f, 0.9f);
            } else {
                g_mcx = clampf(g_mcx + a->motion.xrel * 1.2f, 0.0f, (float)PANEL_W - 1.0f);
                g_mcy = clampf(g_mcy + a->motion.yrel * 1.2f, 0.0f, (float)PANEL_H - 1.0f);
                g_panelDirty = true;
            }
            drop = true;
        } else if (g_panelOpen && a->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            const bool title = g_mcy < 124.0f && !flatMenu();  // the "VR OPTIONS" title bar (the tabs start below it)
            if (a->button.button == SDL_BUTTON_LEFT) { if (title) { g_menuDrag = true; g_panelDirty = true; } else g_mcClick = 1; }
            else if (a->button.button == SDL_BUTTON_RIGHT && title) g_menuReset = 1;
            drop = true;
        } else if (g_panelOpen && (a->type == SDL_EVENT_MOUSE_BUTTON_UP)) {
            if (a->button.button == SDL_BUTTON_LEFT && g_menuDrag) { g_menuDrag = false; g_panelDirty = true; g_menuReset = 2; }  // 2 = save the new place
            drop = true;
        }
        else if (g_panelOpen && a->type == SDL_EVENT_MOUSE_WHEEL) { g_mcWheel += a->wheel.y > 0 ? 1 : (a->wheel.y < 0 ? -1 : 0); drop = true; }
        else if ((a->type == SDL_EVENT_MOUSE_MOTION || a->type == SDL_EVENT_MOUSE_WHEEL) && mouseBlockNow()) drop = true;
        else if ((a->type == SDL_EVENT_KEY_DOWN || a->type == SDL_EVENT_KEY_UP) && a->key.raw &&
                 ((g_keyMouseBlk && (int)MapVirtualKeyW(a->key.raw, MAPVK_VSC_TO_VK) == g_keyMouseBlk) ||
                  (g_keyShot && g_xrOk && (int)MapVirtualKeyW(a->key.raw, MAPVK_VSC_TO_VK) == g_keyShot) ||
                  (g_keyFlat && g_xrOk && (int)MapVirtualKeyW(a->key.raw, MAPVK_VSC_TO_VK) == g_keyFlat) ||
                  [&] { const int vk = (int)MapVirtualKeyW(a->key.raw, MAPVK_VSC_TO_VK); for (int m = 0; m < 5; m++) if (g_keyMus[m] && vk == g_keyMus[m]) return true; return false; }())) drop = true;  // the toggle / screenshot keys are not passed on to the game
        if (!drop) break;
        r = g_real.SDL_PollEvent(a);
    }
    if (r && a && g_panelOpen && a->type == SDL_EVENT_GAMEPAD_AXIS_MOTION) a->gaxis.value = 0;
    g_inPoll++;
    bool swallow = false;
    if (r && a && a->type == SDL_EVENT_MOUSE_MOTION) {
        g_inMotion++;
        Lock l;
        if (g_fpAct && g_fpOver != 0.0f && g_kP != 0.0f) {  // looking back from the extra pitch: use it up before the game camera moves
            const float k = curK(1), dp = k * a->motion.yrel;
            if (g_fpOver * dp < 0.0f) {
                const float sgn = g_fpOver > 0.0f ? 1.0f : -1.0f, cut = std::fmin(std::fabs(g_fpOver), std::fabs(dp));
                g_fpOver -= sgn * cut;
                a->motion.yrel = (dp + sgn * cut) / k;
            }
        }
        if (g_msSmoothMs > 0 && g_xrOk && !g_panelOpen && !menuCursorNow()) {  // not in the game's own menus (visible cursor): the cursor needs the raw events
             // keep the counts, hand them to the game spread over the next frames
            g_msAcc[0] += a->motion.xrel;
            g_msAcc[1] += a->motion.yrel;
            swallow = true;
        } else {
            g_cplRealPx[0] += a->motion.xrel;
            g_cplRealPx[1] += a->motion.yrel;
        }
    }
    if (swallow) { g_inMotion--; g_inPoll--; return pollEventInner(a); }
    return r;
}
static SDL_MouseButtonFlags SDLCALL H_SDL_GetRelativeMouseState(float *a, float *b) {
    const SDL_MouseButtonFlags r = g_real.SDL_GetRelativeMouseState(a, b);
    g_inRelCalls++;
    if (mouseBlockNow()) { if (a) *a = 0.0f; if (b) *b = 0.0f; return r; }
    if ((a && *a != 0.0f) || (b && *b != 0.0f)) g_inRelNonzero++;
    return r;
}
static SDL_MouseButtonFlags SDLCALL H_SDL_GetMouseState(float *a, float *b) {
    g_inMouseState++;
    const SDL_MouseButtonFlags r = g_real.SDL_GetMouseState(a, b);
    if (sizeChanged()) { float kx, ky; mouseK(kx, ky); if (a) *a *= kx; if (b) *b *= ky; }
    return r;
}
static void SDLCALL H_SDL_WarpMouseInWindow(SDL_Window *w, float x, float y) {
    float kx = 1.0f, ky = 1.0f;
    if (sizeChanged()) mouseK(kx, ky);
    g_real.SDL_WarpMouseInWindow(w, x / kx, y / ky);
}

static bool SDLCALL H_SDL_CancelGPUCommandBuffer(SDL_GPUCommandBuffer *a) {
    finishSubmit(a);
    return g_real.SDL_CancelGPUCommandBuffer(a);
}


// ---------------------------------------------------------------------------
// Diagnostics: which rendering path does the game actually use?
// ---------------------------------------------------------------------------
static std::unordered_set<std::string> g_glNames;
static unsigned long long g_glSwaps = 0, g_rendererPresents = 0;

static void logWindow(const char *how, SDL_Window *w) {
    if (!w) { logf("%s -> NULL window", how); return; }
    const Uint64 f = g_real.SDL_GetWindowFlags ? g_real.SDL_GetWindowFlags(w) : 0;
    logf("%s -> window %p flags=0x%llx%s%s%s%s%s", how, (void *)w, (unsigned long long)f,
         (f & SDL_WINDOW_OPENGL) ? " OPENGL" : "", (f & SDL_WINDOW_VULKAN) ? " VULKAN" : "",
         (f & SDL_WINDOW_FULLSCREEN) ? " FULLSCREEN" : "", (f & SDL_WINDOW_RESIZABLE) ? " RESIZABLE" : "",
         (f & SDL_WINDOW_HIGH_PIXEL_DENSITY) ? " HIDPI" : "");
}

static SDL_Window *SDLCALL H_SDL_CreateWindow(const char *a, int b, int c, SDL_WindowFlags d) {
    SDL_Window *w = g_real.SDL_CreateWindow(a, b, c, d);
    Lock l;
    logf("SDL_CreateWindow(\"%s\", %d x %d, flags=0x%llx)", a ? a : "", b, c, (unsigned long long)d);
    logWindow("  result", w);
    return w;
}

static SDL_Window *SDLCALL H_SDL_CreateWindowWithProperties(SDL_PropertiesID a) {
    SDL_Window *w = g_real.SDL_CreateWindowWithProperties(a);
    Lock l;
    logf("SDL_CreateWindowWithProperties");
    logWindow("  result", w);
    return w;
}

static bool SDLCALL H_SDL_GL_SetAttribute(SDL_GLAttr a, int b) {
    { Lock l; logf("SDL_GL_SetAttribute(attr=%d, value=%d)", (int)a, b); }
    return g_real.SDL_GL_SetAttribute(a, b);
}

static SDL_GLContext SDLCALL H_SDL_GL_CreateContext(SDL_Window *a) {
    SDL_GLContext c = g_real.SDL_GL_CreateContext(a);
    Lock l;
    logf("SDL_GL_CreateContext -> %p  (GAME USES OPENGL)", (void *)c);
    return c;
}

static SDL_FunctionPointer SDLCALL H_SDL_GL_GetProcAddress(const char *a) {
    SDL_FunctionPointer r = g_real.SDL_GL_GetProcAddress(a);
    Lock l;
    if (a && g_glNames.size() < 1500 && g_glNames.insert(a).second) logf("GL proc: %s%s", a, r ? "" : "  (NOT FOUND)");
    return r;
}

static bool SDLCALL H_SDL_GL_SwapWindow(SDL_Window *a) {
    bool r = g_real.SDL_GL_SwapWindow(a);
    Lock l;
    g_glSwaps++;
    if (g_glSwaps <= 3 || g_glSwaps % 1800 == 0) logf("SDL_GL_SwapWindow #%llu", g_glSwaps);
    return r;
}

static SDL_Renderer *SDLCALL H_SDL_CreateRenderer(SDL_Window *a, const char *b) {
    SDL_Renderer *r = g_real.SDL_CreateRenderer(a, b);
    Lock l;
    logf("SDL_CreateRenderer(name=%s) -> %p backend=%s  (GAME USES SDL_Renderer)", b ? b : "(auto)", (void *)r,
         (r && g_real.SDL_GetRendererName) ? g_real.SDL_GetRendererName(r) : "?");
    return r;
}

static SDL_Renderer *SDLCALL H_SDL_CreateRendererWithProperties(SDL_PropertiesID a) {
    SDL_Renderer *r = g_real.SDL_CreateRendererWithProperties(a);
    Lock l;
    logf("SDL_CreateRendererWithProperties -> %p backend=%s  (GAME USES SDL_Renderer)", (void *)r,
         (r && g_real.SDL_GetRendererName) ? g_real.SDL_GetRendererName(r) : "?");
    return r;
}

static bool SDLCALL H_SDL_RenderPresent(SDL_Renderer *a) {
    bool r = g_real.SDL_RenderPresent(a);
    Lock l;
    g_rendererPresents++;
    if (g_rendererPresents <= 3 || g_rendererPresents % 1800 == 0) logf("SDL_RenderPresent #%llu", g_rendererPresents);
    return r;
}

static bool SDLCALL H_SDL_Vulkan_CreateSurface(SDL_Window *a, VkInstance b, const struct VkAllocationCallbacks *c,
                                               VkSurfaceKHR *d) {
    bool r = g_real.SDL_Vulkan_CreateSurface(a, b, c, d);
    Lock l;
    logf("SDL_Vulkan_CreateSurface -> %d  (game owns a raw Vulkan instance)", (int)r);
    return r;
}

// ---------------------------------------------------------------------------
// Entry point called by the game's statically linked SDL
// ---------------------------------------------------------------------------
typedef Sint32(SDLCALL *EntryFn)(Uint32, void *, Uint32);

#define HOOK(fn)                                                                      \
    do {                                                                              \
        if (offsetof(JumpTable, fn) + sizeof(void *) <= tablesize) {                  \
            g_real.fn = t->fn;                                                        \
            t->fn = H_##fn;                                                           \
            hooked++;                                                                 \
        } else {                                                                      \
            logf("skip hook %s: not in game's SDL table (game SDL is older)", #fn);   \
        }                                                                             \
    } while (0)

extern "C" __declspec(dllexport) Sint32 SDLCALL SDL_DYNAPI_entry(Uint32 apiver, void *table, Uint32 tablesize) {
    // The real SDL3 must not try to load this shim again through the env var.
    SetEnvironmentVariableA("SDL3_DYNAMIC_API", nullptr);

    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&SDL_DYNAPI_entry, &self);
    GetModuleFileNameA(self, g_dir, MAX_PATH);
    char *slash = strrchr(g_dir, '\\');
    if (slash) slash[1] = 0;

    char logPath[MAX_PATH + 32];
    snprintf(logPath, sizeof logPath, "%svrprobe.log", g_dir);
    {   // v1.0.26: keep the previous run's log (a quick restart no longer wipes the run being reported)
        char prevPath[MAX_PATH + 32];
        snprintf(prevPath, sizeof prevPath, "%svrprobe.prev.log", g_dir);
        MoveFileExA(logPath, prevPath, MOVEFILE_REPLACE_EXISTING);
    }
    g_log = fopen(logPath, "w");
    logf("vrprobe " VR_VERSION " (built %s %s)", __DATE__, __TIME__);
    logf("vrprobe starting. apiver=%u tablesize=%u (our table=%zu)", apiver, tablesize, sizeof(JumpTable));
    {   // v0.9.90: older versions wrote steam_appid.txt next to the exe so the game would not restart through Steam without the mod.
        // With that file the game takes itself for a developer build and keeps its saves in <game>\out\home instead of
        // %APPDATA%\Dirt Town: players' saves seemed gone. Remove our file (marked by vrprobe_appid.created) and say so; the
        // launcher now starts the game with SteamAppId / SteamGameId set instead, as Steam does.
        char exeDir[MAX_PATH];
        GetModuleFileNameA(nullptr, exeDir, MAX_PATH);
        char *es = strrchr(exeDir, '\\');
        if (es) es[1] = 0;
        char idPath[MAX_PATH + 32], mk[MAX_PATH + 32];
        snprintf(idPath, sizeof idPath, "%ssteam_appid.txt", exeDir);
        snprintf(mk, sizeof mk, "%svrprobe_appid.created", exeDir);
        // Nothing is moved or deleted here: the game may already have picked its save folder for this run, and saves made now would
        // be left behind. The launcher does it (INSTALL AND UPDATE / LAUNCH) while the game is closed.
        if (GetFileAttributesA(mk) != INVALID_FILE_ATTRIBUTES)
            logf("steam: WARNING: the steam_appid.txt an older version of the mod wrote is still here, so the game keeps its saves in out\\home "
                 "instead of %%APPDATA%%\\Dirt Town. Close the game and press INSTALL AND UPDATE in the launcher to move them back.");
        const char *envId = getenv("SteamAppId");
        logf("steam: SteamAppId %s, steam_appid.txt %s", envId && envId[0] ? envId : "not set", GetFileAttributesA(idPath) != INVALID_FILE_ATTRIBUTES ? "present (the game keeps its saves in out\\home)" : "absent");
    }

    {
        const char *fo = getenv("DTVR_FLAT");
        g_flatOnly = fo && fo[0] == '1';
        SetEnvironmentVariableA("DTVR_FLAT", nullptr);
        const char *sf = getenv("DTVR_START_FLAT");  // v1.0.25: the launcher's LAUNCH FLAT button: start in flat mode (the VR / flat key goes to VR)
        if (sf && sf[0] == '1' && !g_flatOnly) { g_flatReq = true; logf("flat mode: on requested (launched flat)"); }
        SetEnvironmentVariableA("DTVR_START_FLAT", nullptr);
    }
    loadSettings();
    if (g_flatOnly) {
        g_stereo = false;
        g_fpOn = false;
        g_mouseBlock = false;  // the saved cockpit_mouse_lock stays as it is for the VR edition
        for (int i = 0; i < 2; i++) {  // a still "headset" at the game camera: the shared VR code then reads the game as it is
            XrEyeData &x = g_xe[i];
            memset(&x, 0, sizeof x);
            x.Q[0] = x.Q[4] = x.Q[8] = 1.0f;
            x.tanH = x.tanV = 1.0f;
            x.tL = -1.0f; x.tR = 1.0f; x.tU = 1.0f; x.tD = -1.0f;
        }
        logf("flat edition: no VR. The game draws as it is; the mod reads the vehicle for SimHub (%s) and force feedback (%s). "
             "Changes to vrprobe.ini (the launcher) apply while the game runs.", g_simOn ? "on" : "off", g_ffbOn ? "on" : "off");
    }
    logf("settings: diagnostics %s", g_diag ? "on (CSV traces, frame reports)" : "off");
    logf("settings: recenter key=%s panel key=%s pitch_offset=%.0f height=%.2f cursor=%d mirror=%d",
         vkToText(g_keyRecenter).c_str(), vkToText(g_keyPanel).c_str(), g_pitchOff, g_heightOff,
         g_cursorMode, g_mirror);

    InitializeCriticalSection(&g_simCs);
    g_simCsInit = true;
    memset(&g_simSh, 0, sizeof g_simSh);
    simRegister();
    CreateThread(nullptr, 0, simThread, nullptr, 0, nullptr);
    CreateThread(nullptr, 0, ffbThread, nullptr, 0, nullptr);

    char realPath[MAX_PATH + 32];
    snprintf(realPath, sizeof realPath, "%sSDL3_real.dll", g_dir);
    HMODULE real = LoadLibraryA(realPath);
    if (!real) {
        logf("FAILED to load %s (error %lu)", realPath, GetLastError());
        return -1;
    }
    g_realMod = real;
    {
        char dllPath[MAX_PATH] = {0};
        GetModuleFileNameA(real, dllPath, MAX_PATH);
        WIN32_FILE_ATTRIBUTE_DATA fad;
        SYSTEMTIME st;
        if (GetFileAttributesExA(dllPath, GetFileExInfoStandard, &fad) && FileTimeToSystemTime(&fad.ftLastWriteTime, &st))
            logf("loaded %s (%lu bytes, modified %04d-%02d-%02d %02d:%02d UTC)", dllPath, (unsigned long)fad.nFileSizeLow,
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
        else
            logf("loaded %s", dllPath);
    }
    EntryFn realEntry = (EntryFn)GetProcAddress(real, "SDL_DYNAPI_entry");
    if (!realEntry) { logf("SDL3_real.dll has no SDL_DYNAPI_entry"); return -1; }

    Sint32 rc = realEntry(apiver, table, tablesize);
    if (rc < 0) {
        logf("real SDL_DYNAPI_entry refused (rc=%d). Game's SDL is newer than SDL3_real.dll or API version differs.", rc);
        return rc;
    }

    JumpTable *t = (JumpTable *)table;
    g_gameTable = t;
    memcpy(&g_real, table, tablesize < sizeof(JumpTable) ? tablesize : sizeof(JumpTable));
    int hooked = 0;
    HOOK(SDL_CreateWindow);
    HOOK(SDL_CreateGPUTransferBuffer);
    HOOK(SDL_ReleaseGPUTransferBuffer);
    HOOK(SDL_MapGPUTransferBuffer);
    HOOK(SDL_UnmapGPUTransferBuffer);
    HOOK(SDL_UploadToGPUBuffer);
    HOOK(SDL_WaitForGPUFences);
    HOOK(SDL_WaitForGPUIdle);
    HOOK(SDL_CreateGPUComputePipeline);
    HOOK(SDL_BeginGPUComputePass);
    HOOK(SDL_BindGPUComputePipeline);
    HOOK(SDL_DownloadFromGPUBuffer);
    HOOK(SDL_CreateWindowWithProperties);
    HOOK(SDL_GL_SetAttribute);
    HOOK(SDL_GL_CreateContext);
    HOOK(SDL_GL_GetProcAddress);
    HOOK(SDL_GL_SwapWindow);
    HOOK(SDL_CreateRenderer);
    HOOK(SDL_CreateRendererWithProperties);
    HOOK(SDL_RenderPresent);
    HOOK(SDL_Vulkan_CreateSurface);
    HOOK(SDL_CreateGPUDevice);
    HOOK(SDL_CreateGPUDeviceWithProperties);
    HOOK(SDL_CreateGPUTexture);
    HOOK(SDL_ReleaseGPUTexture);
    HOOK(SDL_ReleaseGPUBuffer);
    HOOK(SDL_ReleaseGPUGraphicsPipeline);
    HOOK(SDL_AcquireGPUCommandBuffer);
    HOOK(SDL_AcquireGPUSwapchainTexture);
    HOOK(SDL_WaitAndAcquireGPUSwapchainTexture);
    HOOK(SDL_BeginGPURenderPass);
    HOOK(SDL_EndGPURenderPass);
    HOOK(SDL_BindGPUGraphicsPipeline);
    HOOK(SDL_CreateGPUShader);
    HOOK(SDL_CreateGPUGraphicsPipeline);
    HOOK(SDL_SetGPUViewport);
    HOOK(SDL_GetWindowSizeInPixels);
    HOOK(SDL_GetWindowSize);
    HOOK(SDL_WarpMouseInWindow);
    HOOK(SDL_OpenGamepad);
    HOOK(SDL_GetTicksNS);
    HOOK(SDL_GetTicks);
    HOOK(SDL_GetPerformanceCounter);
    HOOK(SDL_OpenJoystick);
    HOOK(SDL_GetJoystickAxis);
    HOOK(SDL_RumbleJoystick);
    HOOK(SDL_RumbleGamepad);
    HOOK(SDL_OpenHaptic);
    HOOK(SDL_OpenHapticFromJoystick);
    HOOK(SDL_CreateHapticEffect);
    HOOK(SDL_UpdateHapticEffect);
    HOOK(SDL_RunHapticEffect);
    HOOK(SDL_PlayHapticRumble);
    HOOK(SDL_SetHapticGain);
    HOOK(SDL_GetGamepadAxis);
    HOOK(SDL_GetGamepadButton);
    HOOK(SDL_DrawGPUPrimitives);
    HOOK(SDL_DrawGPUIndexedPrimitives);
    HOOK(SDL_DrawGPUPrimitivesIndirect);
    HOOK(SDL_DrawGPUIndexedPrimitivesIndirect);
    HOOK(SDL_PushGPUVertexUniformData);
    HOOK(SDL_PushGPUFragmentUniformData);
    HOOK(SDL_BlitGPUTexture);
    HOOK(SDL_SubmitGPUCommandBuffer);
    HOOK(SDL_SubmitGPUCommandBufferAndAcquireFence);
    HOOK(SDL_CancelGPUCommandBuffer);
    HOOK(SDL_SetGPUSwapchainParameters);
    HOOK(SDL_PollEvent);
    HOOK(SDL_GetRelativeMouseState);
    HOOK(SDL_GetMouseState);
    HOOK(SDL_SetGPUScissor);
    HOOK(SDL_SetGPUBlendConstants);
    HOOK(SDL_SetGPUStencilReference);
    HOOK(SDL_BindGPUVertexBuffers);
    HOOK(SDL_BindGPUIndexBuffer);
    HOOK(SDL_BindGPUVertexSamplers);
    HOOK(SDL_BindGPUFragmentSamplers);
    HOOK(SDL_BindGPUVertexStorageTextures);
    HOOK(SDL_BindGPUFragmentStorageTextures);
    HOOK(SDL_BindGPUVertexStorageBuffers);
    HOOK(SDL_BindGPUFragmentStorageBuffers);

    int ver = g_real.SDL_GetVersion ? g_real.SDL_GetVersion() : 0;
    logf("SDL3_real.dll version %d.%d.%d, %d hooks installed. F9 = trace one frame, F10 = VR / flat on the monitor, F11 = swap eyes, recenter and VR menu keys: see vrprobe.ini or the launcher, F5/F6 = UI panel smaller/larger, PgUp/PgDn = IPD preview / headset world scale.", ver / 1000000,
         (ver / 1000) % 1000, ver % 1000, hooked);
    gamedata::setLogger(xrLogSink);
    if (g_seatStill && !g_flatOnly) gamedata::holdSeatsStill();  // before the game loads its vehicles
    if (!g_flatOnly) gamedata::hookMirrors(&rcFillMirror, &rcPlaced, &rideParts);
    if (!g_flatOnly) gamedata::hookMachines();
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
