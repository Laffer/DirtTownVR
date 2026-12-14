// openvr_session.cpp - OpenVR backend state, start-up and per-frame pose wait.
// Part of the vrxr module (see vrxr.h); state shared between its files is declared in xr_internal.h.
#include "../xr_internal.h"

namespace vrxr {

// ---------------------------------------------------------------------------------------------------------------------------
// OpenVR backend (vrprobe.ini backend_openvr=1): same frame contract as the OpenXR path, talking to SteamVR through
// openvr_api.dll. Scene: the two eye images are copied into private D3D12 textures and handed to IVRCompositor::Submit
// with the head pose they were rendered at. UI / options panel / cursor / loading screen are IVROverlay overlays. No
// eye gaze, no per-eye debug quads.
// ---------------------------------------------------------------------------------------------------------------------------
vr::IVRSystem *g_vrs = nullptr;
vr::IVRCompositor *g_vrc = nullptr;
vr::IVROverlay *g_vro = nullptr;

OvrTex g_ovrEye[2], g_ovrUi;
float g_ovrHead[2][12];  // head pose (row-major 3x4) each eye image was rendered at
float g_ovrHeadNow[12];
bool g_ovrRendered[2] = {false, false}, g_ovrExact[2] = {false, false};
float g_ovrTH[2] = {1, 1}, g_ovrTV[2] = {1, 1};

OvrOv g_ovUi, g_ovPanel, g_ovCur, g_ovLoad, g_ovHud, g_ovVig, g_ovMus;
std::vector<uint8_t> g_ovVigLast;  // the vignette image last sent (uploaded again only when it changes)
unsigned g_ovrErrs = 0;
static int g_ovrLastErr = 0;

static void mul34(const float a[12], const float b[12], float o[12]) {  // o = a * b (both row-major 3x4, affine)
    for (int r = 0; r < 3; r++) {
        for (std::size_t c = 0; c < 3; c++) {
            o[static_cast<std::size_t>(r) * 4 + c] = a[static_cast<std::size_t>(r) * 4] * b[c] +
                                                     a[static_cast<std::size_t>(r) * 4 + 1] * b[4 + c] +
                                                     a[static_cast<std::size_t>(r) * 4 + 2] * b[8 + c];
        }
        o[static_cast<std::size_t>(r) * 4 + 3] =
            a[static_cast<std::size_t>(r) * 4] * b[3] + a[static_cast<std::size_t>(r) * 4 + 1] * b[7] +
            a[static_cast<std::size_t>(r) * 4 + 2] * b[11] + a[static_cast<std::size_t>(r) * 4 + 3];
    }
}

static void matToQuat(const float m[12], float q[4]) {  // rotation part of a row-major 3x4 -> quaternion x,y,z,w
    const float r00 = m[0];
    const float r01 = m[1];
    const float r02 = m[2];
    const float r10 = m[4];
    const float r11 = m[5];
    const float r12 = m[6];
    const float r20 = m[8];
    const float r21 = m[9];
    const float r22 = m[10];
    const float tr = r00 + r11 + r22;
    if (tr > 0.0f) {
        const float s = std::sqrt(tr + 1.0f) * 2.0f;
        q[3] = 0.25f * s;
        q[0] = (r21 - r12) / s;
        q[1] = (r02 - r20) / s;
        q[2] = (r10 - r01) / s;
    } else if (r00 > r11 && r00 > r22) {
        const float s = std::sqrt(1.0f + r00 - r11 - r22) * 2.0f;
        q[3] = (r21 - r12) / s;
        q[0] = 0.25f * s;
        q[1] = (r01 + r10) / s;
        q[2] = (r02 + r20) / s;
    } else if (r11 > r22) {
        const float s = std::sqrt(1.0f + r11 - r00 - r22) * 2.0f;
        q[3] = (r02 - r20) / s;
        q[0] = (r01 + r10) / s;
        q[1] = 0.25f * s;
        q[2] = (r12 + r21) / s;
    } else {
        const float s = std::sqrt(1.0f + r22 - r00 - r11) * 2.0f;
        q[3] = (r10 - r01) / s;
        q[0] = (r02 + r20) / s;
        q[1] = (r12 + r21) / s;
        q[2] = 0.25f * s;
    }
    const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (n > 0.0f) {
        for (int i = 0; i < 4; i++) {
            q[i] /= n;
        }
    }
}

void quadToMat34(const Quad &q, vr::HmdMatrix34_t &o) {
    float R[9];
    quatToMat(q.q, R);
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            o.m[r][c] = R[3 * r + c];
        }
        o.m[r][3] = q.p[r];
    }
}

static void logTrackedString(const char *label, vr::ETrackedDeviceProperty prop) {
    char buf[256] = {};
    vr::ETrackedPropertyError pe = vr::TrackedProp_Success;
    g_vrs->GetStringTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, prop, buf, sizeof buf, &pe);
    if (pe == vr::TrackedProp_Success) {
        logf("OpenVR %s: %s", label, buf);
    }
}

bool ovrInit() {
    if (!LoadLibraryA("openvr_api.dll")) {
        logf("OpenVR: openvr_api.dll not found next to vrprobe.dll (press INSTALL AND UPDATE in the launcher)");
        return false;
    }
    if (!vr::VR_IsRuntimeInstalled()) {
        logf("OpenVR: no SteamVR runtime installed");
        return false;
    }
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
    uint32_t rw = 0;
    uint32_t rh = 0;
    g_vrs->GetRecommendedRenderTargetSize(&rw, &rh);
    logf("OpenVR recommended render target per eye: %ux%u", rw, rh);
    {
        vr::ETrackedPropertyError pe = vr::TrackedProp_Success;
        const float hz =
            g_vrs->GetFloatTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_DisplayFrequency_Float, &pe);
        if (pe == vr::TrackedProp_Success && hz > 20.0f) {
            g_periodMs = 1000.0 / static_cast<double>(hz);
            logf("OpenVR display refresh: %.1f Hz", hz);
        }
    }
    g_vrc->SetTrackingSpace(vr::TrackingUniverseSeated);
    if (!initD3dCopy()) {
        vr::VR_Shutdown();
        g_vrs = nullptr;
        return false;
    }
    g_inited = true;
    g_running = true;
    g_lastActive = GetTickCount64();
    wdStart();
    logf("OpenVR backend running");
    return true;
}

bool ovrBeginFrame() {
    vr::VREvent_t ev{};
    while (g_vrs->PollNextEvent(&ev, sizeof ev)) {
        if (ev.eventType == vr::VREvent_Quit) {
            logf("OpenVR: SteamVR asked the application to quit");
            g_vrs->AcknowledgeQuit_Exiting();
            g_running = false;
            g_dead = true;
        }
    }
    if (!g_running) {
        return false;
    }
    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
    LARGE_INTEGER q0;
    LARGE_INTEGER q1;
    LARGE_INTEGER qf;
    QueryPerformanceCounter(&q0);
    const vr::EVRCompositorError ce = g_vrc->WaitGetPoses(poses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
    QueryPerformanceCounter(&q1);
    QueryPerformanceFrequency(&qf);
    g_waitMs = static_cast<double>(q1.QuadPart - q0.QuadPart) * 1000.0 / static_cast<double>(qf.QuadPart);
    g_frameBegun = true;
    g_shouldRender = (ce == vr::VRCompositorError_None);
    {  // display time for the steady game clock: SteamVR's vsync counter x refresh period, so it moves in exact display
       // steps
        float sinceVs = 0.0f;
        uint64_t vsN = 0;
        if (g_periodMs > 0.0 && g_vrs->GetTimeSinceLastVsync(&sinceVs, &vsN)) {
            g_displayTime = static_cast<XrTime>(static_cast<double>(vsN + 2) * g_periodMs * 1e6);
        } else {  // no vsync info: wall clock (the steady clock then follows real time, like before)
            g_displayTime =
                static_cast<XrTime>(static_cast<double>(q1.QuadPart) * 1e9 / static_cast<double>(qf.QuadPart));
        }
    }
    if (static_cast<int>(ce) != g_ovrLastErr) {
        g_ovrLastErr = static_cast<int>(ce);
        logf("OpenVR: WaitGetPoses result %d%s", static_cast<int>(ce),
             ce == vr::VRCompositorError_None ? " (ok)"
                                              : (ce == vr::VRCompositorError_DoNotHaveFocus
                                                     ? " (do not have focus: dashboard or another app is in front)"
                                                     : ""));
    }
    const vr::TrackedDevicePose_t &hp = poses[vr::k_unTrackedDeviceIndex_Hmd];
    if (!hp.bPoseIsValid || !hp.bDeviceIsConnected) {
        return false;
    }
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 4; c++) {
            g_ovrHeadNow[r * 4 + c] = hp.mDeviceToAbsoluteTracking.m[r][c];
        }
    }
    for (int i = 0; i < 2; i++) {
        const vr::HmdMatrix34_t t = g_vrs->GetEyeToHeadTransform((i != 0) ? vr::Eye_Right : vr::Eye_Left);
        float T[12];
        float E[12];
        for (int r = 0; r < 3; r++) {
            for (int c = 0; c < 4; c++) {
                T[r * 4 + c] = t.m[r][c];
            }
        }
        mul34(g_ovrHeadNow, T, E);
        matToQuat(E, g_eye[i].q);
        g_eye[i].p[0] = E[3];
        g_eye[i].p[1] = E[7];
        g_eye[i].p[2] = E[11];
        float l;
        float r;
        float tp;
        float bt;
        g_vrs->GetProjectionRaw((i != 0) ? vr::Eye_Right : vr::Eye_Left, &l, &r, &tp, &bt);
        // OpenVR reports top/bottom with y pointing down (top is negative); normalise to up-positive tangents
        g_eye[i].tanL = l;
        g_eye[i].tanR = r;
        g_eye[i].tanU = std::fmax(-tp, -bt);
        g_eye[i].tanD = std::fmin(-tp, -bt);
    }
    g_viewsValid = true;
    return true;
}

}  // namespace vrxr
