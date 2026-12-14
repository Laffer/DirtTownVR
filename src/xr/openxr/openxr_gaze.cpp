// openxr_gaze.cpp - eye gaze through XR_EXT_eye_gaze_interaction (logged, and read by the foveation code).
// Part of the vrxr module (see vrxr.h); state shared between its files is declared in xr_internal.h.
#include "../xr_internal.h"

namespace vrxr {

// ---- eye gaze (XR_EXT_eye_gaze_interaction): logging only for now ----
bool g_gazeExt = false, g_gazeSupported = false, g_gazeReady = false;
static XrActionSet g_gazeSet = XR_NULL_HANDLE;
static XrAction g_gazeAct = XR_NULL_HANDLE;
static XrSpace g_gazeSpace = XR_NULL_HANDLE;
static float g_gazeYaw = 0.0f, g_gazePitch = 0.0f, g_gazeDir[3] = {0, 0, -1};
static bool g_gazeLive = false;
static unsigned g_gazeSamples = 0, g_gazeActive = 0;
static ULONGLONG g_gazeLogT = 0;

void gazeInit() {
    if (!g_gazeExt) {
        return;
    }
    XrActionSetCreateInfo asi{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(asi.actionSetName, "gaze");
    strcpy(asi.localizedActionSetName, "Eye gaze");
    if (XR_FAILED(xrCreateActionSet(g_inst, &asi, &g_gazeSet))) {
        logf("OpenXR gaze: xrCreateActionSet failed");
        return;
    }
    XrActionCreateInfo const ai{
        XR_TYPE_ACTION_CREATE_INFO, nullptr, "gaze_pose", XR_ACTION_TYPE_POSE_INPUT, 0, nullptr, "Gaze pose"};
    if (XR_FAILED(xrCreateAction(g_gazeSet, &ai, &g_gazeAct))) {
        logf("OpenXR gaze: xrCreateAction failed");
        return;
    }
    XrPath prof = 0;
    XrPath pose = 0;
    xrStringToPath(g_inst, "/interaction_profiles/ext/eye_gaze_interaction", &prof);
    xrStringToPath(g_inst, "/user/eyes_ext/input/gaze_ext/pose", &pose);
    XrActionSuggestedBinding const sb{g_gazeAct, pose};
    XrInteractionProfileSuggestedBinding ib{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    ib.interactionProfile = prof;
    ib.countSuggestedBindings = 1;
    ib.suggestedBindings = &sb;
    XrResult r = xrSuggestInteractionProfileBindings(g_inst, &ib);
    if (XR_FAILED(r)) {
        logf("OpenXR gaze: suggest bindings failed (%d)", static_cast<int>(r));
        return;
    }
    XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    at.countActionSets = 1;
    at.actionSets = &g_gazeSet;
    r = xrAttachSessionActionSets(g_sess, &at);
    if (XR_FAILED(r)) {
        logf("OpenXR gaze: attach action sets failed (%d)", static_cast<int>(r));
        return;
    }
    XrActionSpaceCreateInfo si{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    si.action = g_gazeAct;
    si.poseInActionSpace.orientation.w = 1.0f;
    r = xrCreateActionSpace(g_sess, &si, &g_gazeSpace);
    if (XR_FAILED(r)) {
        logf("OpenXR gaze: create action space failed (%d)", static_cast<int>(r));
        return;
    }
    g_gazeReady = true;
    logf("OpenXR gaze: action ready (reading /user/eyes_ext/input/gaze_ext/pose)");
}

void gazePoll() {
    if (!g_gazeReady) {
        return;
    }
    XrActiveActionSet const as{g_gazeSet, XR_NULL_PATH};
    XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
    sync.countActiveActionSets = 1;
    sync.activeActionSets = &as;
    xrSyncActions(g_sess, &sync);
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = g_gazeAct;
    XrActionStatePose st{XR_TYPE_ACTION_STATE_POSE};
    g_gazeSamples++;
    g_gazeLive = false;
    if (XR_SUCCEEDED(xrGetActionStatePose(g_sess, &gi, &st)) && (st.isActive != 0u)) {
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        XrSpace base = g_space;  // LOCAL: the same space the eye poses are in
        if (XR_SUCCEEDED(xrLocateSpace(g_gazeSpace, base, g_displayTime, &loc)) &&
            ((loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0u)) {
            const XrQuaternionf q = loc.pose.orientation;  // gaze looks down -z of this pose
            const float x = -2.0f * (q.x * q.z + q.w * q.y);
            const float y = -2.0f * (q.y * q.z - q.w * q.x);
            const float z = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
            g_gazeDir[0] = x;
            g_gazeDir[1] = y;
            g_gazeDir[2] = z;
            g_gazeYaw = atan2f(x, -z) * 57.29578f;
            g_gazePitch = atan2f(y, sqrtf(x * x + z * z)) * 57.29578f;
            g_gazeLive = true;
            g_gazeActive++;
        }
    }
    const ULONGLONG now = GetTickCount64();
    if (now - g_gazeLogT > 5000) {
        g_gazeLogT = now;
        if (g_gazeLive) {
            logf("OpenXR gaze: live (LOCAL space)  yaw %+.1f deg  pitch %+.1f deg  (valid samples %u of %u)", g_gazeYaw,
                 g_gazePitch, g_gazeActive, g_gazeSamples);
        } else {
            logf("OpenXR gaze: no data (action %s, valid samples %u of %u)",
                 (st.isActive != 0u) ? "active but pose invalid" : "inactive", g_gazeActive, g_gazeSamples);
        }
    }
}

int gazeStatus() {
    return !g_gazeExt ? 0 : (g_gazeLive ? 2 : 1);
}

bool gazeDir(float d[3]) {
    if (!g_gazeLive) {
        return false;
    }
    for (int i = 0; i < 3; i++) {
        d[i] = g_gazeDir[i];
    }
    return true;
}

bool gazeAngles(float *yawDeg, float *pitchDeg) {
    if (!g_gazeLive) {
        return false;
    }
    if (yawDeg) {
        *yawDeg = g_gazeYaw;
    }
    if (pitchDeg) {
        *pitchDeg = g_gazePitch;
    }
    return true;
}

}  // namespace vrxr
