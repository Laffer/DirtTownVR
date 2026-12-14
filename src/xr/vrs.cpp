// vrs.cpp - variable rate shading images for fixed / gaze-driven foveation.
// Part of the vrxr module (see vrxr.h); state shared between its files is declared in xr_internal.h.
#include "xr_internal.h"

namespace vrxr {

// ---- variable rate shading ----
struct VrsOpt6 {
    BOOL additional;
    BOOL perPrimViewport;
    int tier;
    UINT tile;
    BOOL bg;
};  // D3D12_FEATURE_DATA_D3D12_OPTIONS6

int vrsSupport(int *tileW, int *tileH, int *additionalRates) {
    VrsOpt6 o{};
    if (!g_dev || FAILED(g_dev->CheckFeatureSupport((D3D12_FEATURE)30, &o, sizeof o))) {
        return 0;
    }
    if (tileW) {
        *tileW = static_cast<int>(o.tile);
    }
    if (tileH) {
        *tileH = static_cast<int>(o.tile);
    }
    if (additionalRates) {
        *additionalRates = (o.additional != 0) ? 1 : 0;
    }
    return o.tier;
}

void gpuIdle() {
    if (!g_dev || !g_queue) {
        return;
    }
    ID3D12Fence *f = nullptr;
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) {
        return;
    }
    HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_queue->Signal(f, 1);
    if (f->GetCompletedValue() < 1) {
        f->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 5000);
    }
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
        if (sl.map && sl.up) {
            sl.up->Unmap(0, nullptr);
        }
        if (sl.cl) {
            sl.cl->Release();
        }
        if (sl.al) {
            sl.al->Release();
        }
        if (sl.up) {
            sl.up->Release();
        }
        sl = VrsSlot();
    }
    if (E.img) {
        E.img->Release();
    }
    E = VrsEye();
}

void vrsRelease() {
    if (!g_vrsEye[0].img && !g_vrsEye[1].img) {
        return;
    }
    gpuIdle();
    vrsFreeEye(g_vrsEye[0]);
    vrsFreeEye(g_vrsEye[1]);
}

void *vrsImage(int eye) {
    return g_vrsEye[eye & 1].img;
}

// Copies the tile data into the eye's image on the game's queue. first = the image was just created (state COPY_DEST).
static bool vrsUpload(VrsEye &E, const std::vector<uint8_t> &px, bool first) {
    VrsSlot &sl = E.slot[E.next];
    E.next = (E.next + 1) % 3;
    if (g_vrsFence->GetCompletedValue() < sl.fv) {
        g_vrsFence->SetEventOnCompletion(sl.fv, g_vrsEv);
        WaitForSingleObject(g_vrsEv, 2000);
    }
    for (UINT y = 0; y < E.ih; y++) {
        memcpy(sl.map + E.fp.Offset + static_cast<size_t>(y) * E.fp.Footprint.RowPitch,
               &px[static_cast<size_t>(y) * E.iw], E.iw);
    }
    if (FAILED(sl.al->Reset()) || FAILED(sl.cl->Reset(sl.al, nullptr))) {
        return false;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = E.img;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (!first) {
        b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(0x1000000);  // SHADING_RATE_SOURCE
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        sl.cl->ResourceBarrier(1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION dst{};
    D3D12_TEXTURE_COPY_LOCATION src{};
    dst.pResource = E.img;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = sl.up;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = E.fp;
    sl.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = static_cast<D3D12_RESOURCE_STATES>(0x1000000);
    sl.cl->ResourceBarrier(1, &b);
    if (FAILED(sl.cl->Close())) {
        return false;
    }
    ID3D12CommandList *const lists[1] = {sl.cl};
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
    int tw = 0;
    int th = 0;
    int add = 0;
    if (!g_dev || !g_queue || vrsSupport(&tw, &th, &add) < 2 || tw <= 0 || th <= 0 || p.w == 0 || p.h == 0) {
        return nullptr;
    }
    const UINT iw = (p.w + tw - 1) / tw;
    const UINT ih = (p.h + th - 1) / th;
    std::vector<uint8_t> px(static_cast<size_t>(iw) * ih);
    for (UINT ty = 0; ty < ih; ty++) {
        for (UINT tx = 0; tx < iw; tx++) {
            const float nx =
                (((static_cast<float>(tx) + 0.5f) * static_cast<float>(tw)) / static_cast<float>(p.w) - p.cx) * 2.0f;
            const float ny =
                (((static_cast<float>(ty) + 0.5f) * static_cast<float>(th)) / static_cast<float>(p.h) - p.cy) * 2.0f;
            const float r = sqrtf(nx * nx + ny * ny);
            px[static_cast<size_t>(ty) * iw + tx] =
                static_cast<uint8_t>(r < p.inner ? 0 : (r < p.outer ? p.midRate : p.outRate));
        }
    }
    if (!g_vrsFence) {
        if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_vrsFence)))) {
            return nullptr;
        }
        g_vrsEv = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    }
    bool first = false;
    if (!E.img || E.iw != iw || E.ih != ih) {
        if (E.img) {
            gpuIdle();
            vrsFreeEye(E);
        }
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = iw;
        rd.Height = ih;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8_UINT;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        D3D12_HEAP_PROPERTIES const hp{D3D12_HEAP_TYPE_DEFAULT};
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&E.img)))) {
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
        D3D12_HEAP_PROPERTIES const up{D3D12_HEAP_TYPE_UPLOAD};
        bool ok = true;
        for (auto &sl : E.slot) {
            ok = ok &&
                 SUCCEEDED(g_dev->CreateCommittedResource(
                     &up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&sl.up)));
            D3D12_RANGE const none{0, 0};
            void *m = nullptr;
            ok = ok && (sl.up != nullptr) && SUCCEEDED(sl.up->Map(0, &none, &m));
            sl.map = static_cast<uint8_t *>(m);
            ok = ok && SUCCEEDED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&sl.al))) &&
                 SUCCEEDED(
                     g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, sl.al, nullptr, IID_PPV_ARGS(&sl.cl)));
            if (ok) {
                sl.cl->Close();
            }
        }
        if (!ok) {
            logf("VRS: could not create the upload resources");
            vrsFreeEye(E);
            return nullptr;
        }
        first = true;
        logf("VRS: eye %d shading-rate image %ux%u tiles (tile %dx%d) for a %ux%u target", eye & 1, iw, ih, tw, th, p.w,
             p.h);
    }
    if (!vrsUpload(E, px, first)) {
        logf("VRS: updating the shading-rate image failed");
        return nullptr;
    }
    return E.img;
}

}  // namespace vrxr
