// headset/xr_state.inl - stereo preview and OpenXR bridge state, per-eye data.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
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
// v0.9.97 flat mode: the game plays on the monitor as without the mod (own camera and FOV, render scale 100 %, vsync,
// no headset rendering) while the headset shows a "flat mode" panel. F10, the VR menu key or the gamepad menu gesture
// returns to VR.
static bool g_flat = false, g_flatReq = false;  // current state; wanted state (applied between frames)
// v0.10.3: flat edition ("Dirt Town SimHub FFB" launcher, env DTVR_FLAT=1): no headset at all. The game draws as it is;
// the mod only reads the vehicle from the game's camera and part data for SimHub and force feedback, and reloads those
// settings live.
static bool g_flatOnly = false;
static bool g_xrOk = false;
static bool observeOnly();     // flat edition, or the VR edition's flat mode: read the game, change nothing
static int g_gamePresent = 0;  // present mode the game last asked for (0 = SDL_GPU_PRESENTMODE_VSYNC until it calls)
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

static bool observeOnly() {
    return g_flatOnly || (g_xrOk && g_flat);
}

static float g_xrScale = 1.0f;  // world units per metre of head movement
static bool g_recenter = true, g_haveRef = false, g_keyF7 = false;
static float g_qref[4] = {0, 0, 0, 1}, g_pref[3] = {0, 0, 0};

struct XrEyeData {
    float Q[9];        // rotation eye -> recentered head frame (row-major)
    float ev[3];       // eye position in the recentered head frame (scaled)
    float tanH, tanV;  // symmetric frustum used for rendering
    float tL, tR, tU,
        tD;  // the headset's own (asymmetric) view frustum tangents, used when "match headset projection" is on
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
