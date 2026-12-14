// openvr_overlays.cpp - OpenVR eye textures, IVROverlay overlays and the comfort vignette.
// Part of the vrxr module (see vrxr.h); state shared between its files is declared in xr_internal.h.
#include "../xr_internal.h"

namespace vrxr {

bool ovrEnsureTex(OvrTex &t, uint32_t w, uint32_t h, int fmt) {
    if (t.res && t.w == w && t.h == h && t.fmt == fmt) {
        return true;
    }
    if (t.res) {
        gpuIdle();
        t.res->Release();
        t.res = nullptr;
    }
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
    d.Format = static_cast<DXGI_FORMAT>(fmt);
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, (D3D12_RESOURCE_STATES)0x80, nullptr,
                                              IID_PPV_ARGS(&t.res)))) {
        logf("OpenVR: could not create a %ux%u texture (format %d)", w, h, fmt);
        t.res = nullptr;
        return false;
    }
    t.w = w;
    t.h = h;
    t.fmt = fmt;
    logf("OpenVR: created %ux%u texture (format %d)", w, h, fmt);
    return true;
}

void ovrCopyTex(OvrTex const &t,
                ID3D12Resource *src) {  // t.res is kept in PIXEL_SHADER_RESOURCE, as Submit / SetOverlayTexture want
    const D3D12_RESOURCE_STATES PSR = static_cast<D3D12_RESOURCE_STATES>(0x80);
    const D3D12_RESOURCE_STATES SRV = static_cast<D3D12_RESOURCE_STATES>(0xC0);
    const int a = beginList();
    D3D12_RESOURCE_BARRIER pre[2] = {transition(t.res, PSR, D3D12_RESOURCE_STATE_COPY_DEST),
                                     transition(src, SRV, D3D12_RESOURCE_STATE_COPY_SOURCE)};
    g_list->ResourceBarrier(2, pre);
    g_list->CopyResource(t.res, src);
    D3D12_RESOURCE_BARRIER post[2] = {transition(t.res, D3D12_RESOURCE_STATE_COPY_DEST, PSR),
                                      transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, SRV)};
    g_list->ResourceBarrier(2, post);
    endList(a);
}

bool ovrOvEnsure(OvrOv &o, const char *key, const char *name, uint32_t sort) {
    if (!g_vro) {
        return false;
    }
    if (o.h != vr::k_ulOverlayHandleInvalid) {
        return true;
    }
    if (g_vro->CreateOverlay(key, name, &o.h) != vr::VROverlayError_None) {
        o.h = vr::k_ulOverlayHandleInvalid;
        return false;
    }
    g_vro->SetOverlaySortOrder(o.h, sort);
    g_vro->SetOverlayAlpha(o.h, 1.0f);
    return true;
}

void ovrOvHide(OvrOv &o) {
    if (o.shown && g_vro && o.h != vr::k_ulOverlayHandleInvalid) {
        g_vro->HideOverlay(o.h);
    }
    o.shown = false;
}

void ovrOvShow(OvrOv &o, const Quad &q) {
    vr::HmdMatrix34_t m{};
    quadToMat34(q, m);
    g_vro->SetOverlayWidthInMeters(o.h, q.w);
    g_vro->SetOverlayTransformAbsolute(o.h, vr::TrackingUniverseSeated, &m);
    if (!o.shown) {
        g_vro->ShowOverlay(o.h);
        o.shown = true;
    }
}

// CPU image (RGBA8, straight alpha) -> private GPU texture -> SetOverlayTexture, refreshed every call.
void ovrOvImage(OvrOv &o, const uint8_t *pix, uint32_t pw, uint32_t ph) {
    if (!ovrEnsureTex(o.tex, pw, ph, 28)) {
        return;
    }
    const D3D12_RESOURCE_DESC desc = o.tex.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows = 0;
    UINT64 rowSize = 0;
    UINT64 total = 0;
    g_dev->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowSize, &total);
    if (g_fence->GetCompletedValue() < o.upFence) {
        g_fence->SetEventOnCompletion(o.upFence, g_fenceEvent);
        WaitForSingleObject(g_fenceEvent, 2000);
    }
    if (!o.up || o.upSize < total) {
        if (o.up) {
            o.up->Release();
            o.up = nullptr;
        }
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
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                  nullptr, IID_PPV_ARGS(&o.up)))) {
            logf("OpenVR: overlay upload buffer failed");
            o.up = nullptr;
            return;
        }
        o.upSize = total;
    }
    uint8_t *mapped = nullptr;
    D3D12_RANGE const none{0, 0};
    if (FAILED(o.up->Map(0, &none, (void **)&mapped))) {
        return;
    }
    for (UINT y = 0; y < rows && y < ph; y++) {
        memcpy(mapped + fp.Offset + static_cast<size_t>(y) * fp.Footprint.RowPitch,
               pix + static_cast<size_t>(y) * pw * 4, static_cast<size_t>(pw) * 4);
    }
    o.up->Unmap(0, nullptr);
    const D3D12_RESOURCE_STATES PSR = static_cast<D3D12_RESOURCE_STATES>(0x80);
    const int a = beginList();
    D3D12_RESOURCE_BARRIER const pre = transition(o.tex.res, PSR, D3D12_RESOURCE_STATE_COPY_DEST);
    g_list->ResourceBarrier(1, &pre);
    D3D12_TEXTURE_COPY_LOCATION dl;
    D3D12_TEXTURE_COPY_LOCATION sl;
    memset(&dl, 0, sizeof dl);
    memset(&sl, 0, sizeof sl);
    dl.pResource = o.tex.res;
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sl.pResource = o.up;
    sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint = fp;
    g_list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    D3D12_RESOURCE_BARRIER const post = transition(o.tex.res, D3D12_RESOURCE_STATE_COPY_DEST, PSR);
    g_list->ResourceBarrier(1, &post);
    endList(a);
    o.upFence = g_fenceValue;
    vr::D3D12TextureData_t td{};
    td.m_pResource = o.tex.res;
    td.m_pCommandQueue = g_queue;
    td.m_nNodeMask = 0;
    vr::Texture_t tex{};
    tex.handle = &td;
    tex.eType = vr::TextureType_DirectX12;
    tex.eColorSpace = vr::ColorSpace_Auto;
    const vr::EVROverlayError oe = g_vro->SetOverlayTexture(o.h, &tex);
    if (oe != vr::VROverlayError_None && ++g_ovrErrs <= 10) {
        logf("OpenVR: SetOverlayTexture failed (%d)", static_cast<int>(oe));
    }
}

// Comfort vignette: OpenVR overlays cannot be limited to one eye, so one head-locked overlay covers both eyes' views.
// It sits 2.5 m out, where the two eyes see it within about 1.5 % of its width of each other, so the soft edge shows no
// double image.
void ovrVignette(const Overlay &ov) {
    if (!(g_shouldRender && g_viewsValid && ov.vigPix && (ov.vigW != 0u) && (ov.vigH != 0u)) ||
        !ovrOvEnsure(g_ovVig, "dirttown.vr.vignette", "Dirt Town VR Vignette", 5)) {
        ovrOvHide(g_ovVig);
        return;
    }
    const float D = 2.5f;
    float x0 = 1e9f;
    float x1 = -1e9f;
    float y0 = 1e9f;
    float y1 = -1e9f;
    for (int i = 0; i < 2; i++) {  // each eye's view corners in head space, met with the plane z = -D
        const vr::HmdMatrix34_t t = g_vrs->GetEyeToHeadTransform((i != 0) ? vr::Eye_Right : vr::Eye_Left);
        float l;
        float r;
        float tp;
        float bt;
        g_vrs->GetProjectionRaw((i != 0) ? vr::Eye_Right : vr::Eye_Left, &l, &r, &tp, &bt);
        const float xs[2] = {l, r};
        const float ys[2] = {-tp, -bt};
        for (int a = 0; a < 2; a++) {
            for (int b = 0; b < 2; b++) {
                const float d[3] = {xs[a], ys[b], -1.0f};
                float w[3];
                for (int k = 0; k < 3; k++) {
                    w[k] = t.m[k][0] * d[0] + t.m[k][1] * d[1] + t.m[k][2] * d[2];
                }
                if (w[2] > -0.05f) {
                    continue;  // a corner at 90 deg or more to the side: leave it to the others
                }
                const float s = (-D - t.m[2][3]) / w[2];
                const float px = t.m[0][3] + w[0] * s;
                const float py = t.m[1][3] + w[1] * s;
                x0 = std::fmin(x0, px);
                x1 = std::fmax(x1, px);
                y0 = std::fmin(y0, py);
                y1 = std::fmax(y1, py);
            }
        }
    }
    if (!(x1 > x0 + 0.1f && y1 > y0 + 0.1f)) {
        ovrOvHide(g_ovVig);
        return;
    }
    const size_t n = static_cast<size_t>(ov.vigW) * ov.vigH * 4;
    if (g_ovVigLast.size() != n || memcmp(g_ovVigLast.data(), ov.vigPix, n) != 0) {
        g_ovVigLast.assign(ov.vigPix, ov.vigPix + n);
        ovrOvImage(g_ovVig, ov.vigPix, ov.vigW, ov.vigH);
    }
    const float W = x1 - x0;
    const float H = y1 - y0;
    vr::HmdMatrix34_t const m = {{{1, 0, 0, 0.5f * (x0 + x1)}, {0, 1, 0, 0.5f * (y0 + y1)}, {0, 0, 1, -D}}};
    g_vro->SetOverlayWidthInMeters(g_ovVig.h, W);
    g_vro->SetOverlayTexelAspect(g_ovVig.h, (W / static_cast<float>(ov.vigW)) / (H / static_cast<float>(ov.vigH)));
    g_vro->SetOverlayTransformTrackedDeviceRelative(g_ovVig.h, vr::k_unTrackedDeviceIndex_Hmd, &m);
    if (!g_ovVig.shown) {
        g_vro->ShowOverlay(g_ovVig.h);
        g_ovVig.shown = true;
        logf("OpenVR vignette overlay: %.2f x %.2f m at %.1f m, centre %.3f %.3f", W, H, D, 0.5f * (x0 + x1),
             0.5f * (y0 + y1));
    }
}

}  // namespace vrxr
