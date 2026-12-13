// openvr_end_frame.cpp - OpenVR frame submission and loading-screen frame.
// Part of the vrxr module (see vrxr.h); state shared between its files is declared in xr_internal.h.
#include "../xr_internal.h"

namespace vrxr {

void ovrEndFrame(int renderedEye, void *eyeResource, uint32_t w, uint32_t h, int dxgiFormat, float tH, float tV,
                 const Overlay &ov) {
    auto const copyEye = [&](int e, void *res, float th, float tv) {
        if (!(g_shouldRender && g_viewsValid && (e == 0 || e == 1) && res)) {
            return;
        }
        if (!ovrEnsureTex(g_ovrEye[e], w, h, dxgiFormat)) {
            return;
        }
        ovrCopyTex(g_ovrEye[e], static_cast<ID3D12Resource *>(res));
        memcpy(g_ovrHead[e], g_ovrHeadNow, sizeof g_ovrHeadNow);
        g_ovrTH[e] = th;
        g_ovrTV[e] = tv;
        g_ovrExact[e] = ov.exactFov;
        g_ovrRendered[e] = true;
    };
    copyEye(renderedEye, eyeResource, tH, tV);
    copyEye(ov.eye2, ov.eye2Res, ov.eye2TanH, ov.eye2TanV);

    if (g_shouldRender && g_viewsValid && g_ovrRendered[0] && g_ovrRendered[1]) {
        for (int i = 0; i < 2; i++) {
            vr::D3D12TextureData_t td{};
            td.m_pResource = g_ovrEye[i].res;
            td.m_pCommandQueue = g_queue;
            td.m_nNodeMask = 0;
            vr::VRTextureWithPose_t tex{};
            tex.handle = &td;
            tex.eType = vr::TextureType_DirectX12;
            tex.eColorSpace = vr::ColorSpace_Auto;
            for (int r = 0; r < 3; r++) {
                for (int c = 0; c < 4; c++) {
                    tex.mDeviceToAbsoluteTracking.m[r][c] = g_ovrHead[i][r * 4 + c];
                }
            }
            vr::VRTextureBounds_t b = {0.0f, 0.0f, 1.0f, 1.0f};
            if (!g_ovrExact[i]) {  // the image covers a symmetric frustum: crop it to what this eye's lens actually
                                   // shows
                const Eye &E = g_eye[i];
                const float th = g_ovrTH[i];
                const float tv = g_ovrTV[i];
                auto const cl = [](float x) {
                    return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
                };
                b.uMin = cl((E.tanL + th) / (2.0f * th));
                b.uMax = cl((E.tanR + th) / (2.0f * th));
                b.vMin = cl((tv - E.tanU) / (2.0f * tv));
                b.vMax = cl((tv - E.tanD) / (2.0f * tv));
            }
            const vr::EVRCompositorError se =
                g_vrc->Submit((i != 0) ? vr::Eye_Right : vr::Eye_Left, &tex, &b, vr::Submit_TextureWithPose);
            if (se != vr::VRCompositorError_None && ++g_ovrErrs <= 10) {
                logf("OpenVR: Submit eye %d failed (%d)", i, static_cast<int>(se));
            }
        }
    }

    ovrOvHide(g_ovLoad);  // the game is rendering again
    if (g_vro) {
        ovrVignette(ov);
        bool uiOk = false;
        if (g_shouldRender && ov.uiRes && ovrEnsureTex(g_ovrUi, ov.uiW, ov.uiH, ov.uiFmt) &&
            ovrOvEnsure(g_ovUi, "dirttown.vr.ui", "Dirt Town VR UI", 10)) {
            ovrCopyTex(g_ovrUi, static_cast<ID3D12Resource *>(ov.uiRes));
            vr::D3D12TextureData_t td{};
            td.m_pResource = g_ovrUi.res;
            td.m_pCommandQueue = g_queue;
            td.m_nNodeMask = 0;
            vr::Texture_t tex{};
            tex.handle = &td;
            tex.eType = vr::TextureType_DirectX12;
            tex.eColorSpace = vr::ColorSpace_Auto;
            g_vro->SetOverlayFlag(g_ovUi.h, vr::VROverlayFlags_IsPremultiplied, true);
            g_vro->SetOverlayTexture(g_ovUi.h, &tex);
            ovrOvShow(g_ovUi, ov.ui);
            uiOk = true;
        }
        if (!uiOk) {
            ovrOvHide(g_ovUi);
        }

        if (g_shouldRender && ov.panelPix && (ov.panelW != 0u) && (ov.panelH != 0u) &&
            ovrOvEnsure(g_ovPanel, "dirttown.vr.panel", "Dirt Town VR Menu", 20)) {
            ovrOvImage(g_ovPanel, ov.panelPix, ov.panelW, ov.panelH);
            ovrOvShow(g_ovPanel, ov.panel);
        } else {
            ovrOvHide(g_ovPanel);
        }

        if (g_shouldRender && ov.hudPix && (ov.hudW != 0u) && (ov.hudH != 0u) &&
            ovrOvEnsure(g_ovHud, "dirttown.vr.perf", "Dirt Town VR Performance", 25)) {
            ovrOvImage(g_ovHud, ov.hudPix, ov.hudW, ov.hudH);
            ovrOvShow(g_ovHud, ov.hud);
        } else {
            ovrOvHide(g_ovHud);
        }
        if (g_shouldRender && ov.musPix && (ov.musW != 0u) && (ov.musH != 0u) &&
            ovrOvEnsure(g_ovMus, "dirttown.vr.music", "Dirt Town VR Music", 26)) {
            ovrOvImage(g_ovMus, ov.musPix, ov.musW, ov.musH);
            ovrOvShow(g_ovMus, ov.mus);
        } else {
            ovrOvHide(g_ovMus);
        }

        if (g_shouldRender && uiOk && ov.cursor &&
            ovrOvEnsure(g_ovCur, "dirttown.vr.cursor", "Dirt Town VR Cursor", 30)) {
            if (!g_curMade) {
                makeCursor();
                g_curMade = true;
            }
            ovrOvImage(g_ovCur, g_curPix, 64, 64);
            ovrOvShow(g_ovCur, ov.cur);
        } else {
            ovrOvHide(g_ovCur);
        }
    }
    g_frameBegun = false;
    g_framesSubmitted++;
    if (g_framesSubmitted == 1 || g_framesSubmitted % 1800 == 0) {
        logf("OpenVR frames submitted: %u (shouldRender %d, submit errors %u)", g_framesSubmitted,
             g_shouldRender ? 1 : 0, g_ovrErrs);
    }
}

// Loading screen: a head-locked overlay (the scene keeps its last frame) while WaitGetPoses keeps the compositor loop
// alive.
void ovrLoadingFrame(double t) {
    if (!g_running || !g_vrc) {
        return;
    }
    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
    g_vrc->WaitGetPoses(poses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
    ovrOvHide(g_ovVig);  // no vignette over the loading screen
    if (!g_loadFn || !g_vro || !ovrOvEnsure(g_ovLoad, "dirttown.vr.loading", "Dirt Town VR Loading", 40)) {
        return;
    }
    static std::vector<uint8_t> pix;
    pix.resize(static_cast<size_t>(LOAD_W) * LOAD_H * 4);
    g_loadFn(t, pix.data(), LOAD_W, LOAD_H);
    ovrOvImage(g_ovLoad, pix.data(), LOAD_W, LOAD_H);
    vr::HmdMatrix34_t const m = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -1.6f}}};
    g_vro->SetOverlayWidthInMeters(g_ovLoad.h, 1.2f);
    g_vro->SetOverlayTransformTrackedDeviceRelative(g_ovLoad.h, vr::k_unTrackedDeviceIndex_Hmd, &m);
    if (!g_ovLoad.shown) {
        g_vro->ShowOverlay(g_ovLoad.h);
        g_ovLoad.shown = true;
    }
}

}  // namespace vrxr
