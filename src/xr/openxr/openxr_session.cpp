// openxr_session.cpp - init() for both backends, OpenXR instance / session setup, event polling and beginFrame().
// Part of the vrxr module (see vrxr.h); state shared between its files is declared in xr_internal.h.
#include "../xr_internal.h"

namespace vrxr {

bool initD3dCopy() {
    // D3D12 copy machinery (runs on SDL's queue, so it is ordered after SDL's own submissions)
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) {
        logf("CreateFence failed");
        return false;
    }
    g_fenceEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    for (int i = 0; i < 3; i++) {
        if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_alloc[i])))) {
            logf("CreateCommandAllocator failed");
            return false;
        }
    }
    if (FAILED(
            g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0], nullptr, IID_PPV_ARGS(&g_list)))) {
        logf("CreateCommandList failed");
        return false;
    }
    g_list->Close();
    return true;
}

bool init(void *d3d12Device, void *d3d12Queue) {
    if (g_inited) {
        return true;
    }
    g_dev = static_cast<ID3D12Device *>(d3d12Device);
    g_queue = static_cast<ID3D12CommandQueue *>(d3d12Queue);
    if (!g_dev || !g_queue) {
        logf("OpenXR: no D3D12 device/queue");
        return false;
    }

    logHardware();
    if (g_ovr) {
        if (ovrInit()) {
            return true;
        }
        logf("OpenVR: backend failed, falling back to OpenXR");
        g_ovr = false;
    }
    logApiLayers();

    uint32_t n = 0;
    CHECK(xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr));
    std::vector<XrExtensionProperties> exts(n, {XR_TYPE_EXTENSION_PROPERTIES});
    CHECK(xrEnumerateInstanceExtensionProperties(nullptr, n, &n, exts.data()));
    bool hasD3D12 = false;
    for (auto &e : exts) {
        if (strcmp(e.extensionName, XR_KHR_D3D12_ENABLE_EXTENSION_NAME) == 0) {
            hasD3D12 = true;
        }
    }
    if (!hasD3D12) {
        logf("OpenXR: runtime has no XR_KHR_D3D12_enable (is SteamVR the active OpenXR runtime?)");
        return false;
    }

    for (auto &e : exts) {
        if (strcmp(e.extensionName, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0) {
            g_gazeExt = true;
        }
    }
    logf("OpenXR extension %s: %s", XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME,
         g_gazeExt ? "available" : "not offered by the runtime");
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

    XrSystemGetInfo const sgi{XR_TYPE_SYSTEM_GET_INFO, nullptr, XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY};
    CHECK(xrGetSystem(g_inst, &sgi, &g_sys));
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
    XrSystemEyeGazeInteractionPropertiesEXT gazeProps{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
    if (g_gazeExt) {
        sp.next = &gazeProps;
    }
    xrGetSystemProperties(g_inst, g_sys, &sp);
    logf("OpenXR system: %s", sp.systemName);
    if (g_gazeExt) {
        g_gazeSupported = gazeProps.supportsEyeGazeInteraction != 0;
        logf("OpenXR eye tracking: system %s eye gaze interaction", g_gazeSupported ? "SUPPORTS" : "does NOT support");
    }

    PFN_xrGetD3D12GraphicsRequirementsKHR getReq = nullptr;
    CHECK(xrGetInstanceProcAddr(g_inst, "xrGetD3D12GraphicsRequirementsKHR", (PFN_xrVoidFunction *)&getReq));
    XrGraphicsRequirementsD3D12KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR, nullptr, {}, D3D_FEATURE_LEVEL_11_0};
    CHECK(getReq(g_inst, g_sys, &req));
    logf("OpenXR wants adapter LUID %08x:%08x, min feature level 0x%x", static_cast<unsigned>(req.adapterLuid.HighPart),
         static_cast<unsigned>(req.adapterLuid.LowPart), static_cast<unsigned>(req.minFeatureLevel));

    XrGraphicsBindingD3D12KHR gb{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    gb.device = g_dev;
    gb.queue = g_queue;
    XrSessionCreateInfo si{XR_TYPE_SESSION_CREATE_INFO};
    si.next = &gb;
    si.systemId = g_sys;
    CHECK(xrCreateSession(g_inst, &si, &g_sess));

    const XrPosef identity{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    XrReferenceSpaceCreateInfo const rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO, nullptr, XR_REFERENCE_SPACE_TYPE_LOCAL,
                                        identity};
    CHECK(xrCreateReferenceSpace(g_sess, &rs, &g_space));
    gazeInit();
    {  // head-locked space for the loading screen (best effort)
        XrReferenceSpaceCreateInfo const vs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO, nullptr, XR_REFERENCE_SPACE_TYPE_VIEW,
                                            identity};
        if (XR_FAILED(xrCreateReferenceSpace(g_sess, &vs, &g_viewSpace))) {
            g_viewSpace = XR_NULL_HANDLE;
        }
    }

    uint32_t vn = 0;
    xrEnumerateViewConfigurationViews(g_inst, g_sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &vn, nullptr);
    std::vector<XrViewConfigurationView> cv(vn, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    if ((vn != 0u) && XR_SUCCEEDED(xrEnumerateViewConfigurationViews(
                          g_inst, g_sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, vn, &vn, cv.data()))) {
        for (uint32_t i = 0; i < vn; i++) {
            logf("OpenXR view %u: recommended %ux%u, max %ux%u", i, cv[i].recommendedImageRectWidth,
                 cv[i].recommendedImageRectHeight, cv[i].maxImageRectWidth, cv[i].maxImageRectHeight);
        }
    }

    if (!initD3dCopy()) {
        return false;
    }

    g_inited = true;
    g_lastActive = GetTickCount64();
    wdStart();
    logf("OpenXR session created, waiting for READY");
    return true;
}

static int g_sessState = 0;
static ULONGLONG g_sessStateT = 0;
static bool g_syncWarned = false;

void pollEvents() {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(g_inst, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const XrEventDataSessionStateChanged *s = reinterpret_cast<const XrEventDataSessionStateChanged *>(&ev);
            logf("OpenXR session state -> %d", static_cast<int>(s->state));
            g_sessState = static_cast<int>(s->state);
            g_sessStateT = GetTickCount64();
            g_syncWarned = false;
            if (s->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo const bi{XR_TYPE_SESSION_BEGIN_INFO, nullptr,
                                            XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
                if (XR_SUCCEEDED(xrBeginSession(g_sess, &bi))) {
                    g_running = true;
                    logf("OpenXR session running");
                }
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
    std::lock_guard<std::mutex> const lk(g_mx);
    g_lastActive = GetTickCount64();
    g_viewsValid = false;
    if (!g_inited || g_dead) {
        return false;
    }
    if (g_ovr) {
        return ovrBeginFrame();
    }
    pollEvents();
    if (!g_running) {
        return false;
    }
    if (g_sessState == XR_SESSION_STATE_SYNCHRONIZED && !g_syncWarned && GetTickCount64() - g_sessStateT > 6000) {
        g_syncWarned = true;
        logf(
            "OpenXR: SteamVR has not shown the game in the headset (session still 'synchronized' after 6 s). The SteamVR dashboard or Home may be in front, or the headset is asleep / not worn. Click 'Resume Game' in the dashboard, or put the headset on. The state should then change to 4 (visible) and 5 (focused).");
    }

    XrFrameWaitInfo const wi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    LARGE_INTEGER q0;
    LARGE_INTEGER q1;
    LARGE_INTEGER qf;
    QueryPerformanceCounter(&q0);
    if (XR_FAILED(xrWaitFrame(g_sess, &wi, &fs))) {
        return false;
    }
    QueryPerformanceCounter(&q1);
    QueryPerformanceFrequency(&qf);
    g_waitMs = static_cast<double>(q1.QuadPart - q0.QuadPart) * 1000.0 / static_cast<double>(qf.QuadPart);
    XrFrameBeginInfo const bi{XR_TYPE_FRAME_BEGIN_INFO};
    if (XR_FAILED(xrBeginFrame(g_sess, &bi))) {
        return false;
    }
    g_frameBegun = true;
    g_displayTime = fs.predictedDisplayTime;
    if (fs.predictedDisplayPeriod > 0) {
        g_periodMs = static_cast<double>(fs.predictedDisplayPeriod) / 1.0e6;
    }
    g_shouldRender = fs.shouldRender != 0;
    gazePoll();

    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    XrViewLocateInfo const li{XR_TYPE_VIEW_LOCATE_INFO, nullptr, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                              g_displayTime, g_space};
    XrViewState vs{XR_TYPE_VIEW_STATE};
    uint32_t cnt = 0;
    if (XR_FAILED(xrLocateViews(g_sess, &li, &vs, 2, &cnt, views)) || cnt < 2) {
        return false;
    }
    if ((vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) == 0u) {
        return false;
    }

    for (int i = 0; i < 2; i++) {
        const XrPosef &p = views[i].pose;
        g_eye[i].q[0] = p.orientation.x;
        g_eye[i].q[1] = p.orientation.y;
        g_eye[i].q[2] = p.orientation.z;
        g_eye[i].q[3] = p.orientation.w;
        g_eye[i].p[0] = p.position.x;
        g_eye[i].p[1] = p.position.y;
        g_eye[i].p[2] = p.position.z;
        g_eye[i].tanL = std::tan(views[i].fov.angleLeft);
        g_eye[i].tanR = std::tan(views[i].fov.angleRight);
        g_eye[i].tanU = std::tan(views[i].fov.angleUp);
        g_eye[i].tanD = std::tan(views[i].fov.angleDown);
    }
    g_viewsValid = true;
    return true;
}

}  // namespace vrxr
