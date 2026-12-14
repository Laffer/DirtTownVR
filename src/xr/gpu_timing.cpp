// gpu_timing.cpp - GPU frame timing from D3D12 timestamps on SDL's queue.
// Part of the vrxr module (see vrxr.h); state shared between its files is declared in xr_internal.h.
#include "xr_internal.h"

namespace vrxr {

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
    if (g_gtTried) {
        return g_gtOk;
    }
    g_gtTried = true;
    if (!g_dev || !g_queue) {
        return false;
    }
    if (FAILED(g_queue->GetTimestampFrequency(&g_gtFreq)) || g_gtFreq == 0) {
        logf("gpu timing: no timestamp frequency");
        return false;
    }
    D3D12_QUERY_HEAP_DESC qd = {};
    qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = 2 * GT_N;
    if (FAILED(g_dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&g_gtHeap)))) {
        logf("gpu timing: CreateQueryHeap failed");
        return false;
    }
    D3D12_HEAP_PROPERTIES const hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 16ULL * GT_N;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&g_gtRb)))) {
        logf("gpu timing: readback buffer failed");
        return false;
    }
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_gtFence)))) {
        return false;
    }
    for (int i = 0; i < GT_N; i++) {
        for (int k = 0; k < 2; k++) {
            if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_gt[i].al[k])))) {
                return false;
            }
            if (FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_gt[i].al[k], nullptr,
                                                IID_PPV_ARGS(&g_gt[i].cl[k])))) {
                return false;
            }
            g_gt[i].cl[k]->Close();
        }
    }
    g_gtOk = true;
    logf("gpu timing: on (timestamp frequency %llu Hz)", static_cast<unsigned long long>(g_gtFreq));
    return true;
}

void gpuMark(int slot, unsigned long long frame) {
    if (!gtInit()) {
        return;
    }
    const int idx = static_cast<int>(frame % GT_N);
    GtSlot &s = g_gt[idx];
    if (slot == 0) {
        g_gtCur = -1;
        if (s.pending && g_gtFence->GetCompletedValue() < s.fv) {
            return;  // the GPU is still 8 frames behind: skip timing this frame
        }
        s.pending = false;
        if (FAILED(s.al[0]->Reset()) || FAILED(s.cl[0]->Reset(s.al[0], nullptr))) {
            return;
        }
        s.cl[0]->EndQuery(g_gtHeap, D3D12_QUERY_TYPE_TIMESTAMP, idx * 2);
        s.cl[0]->Close();
        ID3D12CommandList *const l[] = {s.cl[0]};
        g_queue->ExecuteCommandLists(1, l);
        QueryPerformanceCounter(&s.mark[0]);
        s.frame = frame;
        g_gtCur = idx;
    } else {
        if (g_gtCur != idx || s.frame != frame) {
            g_gtCur = -1;
            return;
        }
        g_gtCur = -1;
        if (FAILED(s.al[1]->Reset()) || FAILED(s.cl[1]->Reset(s.al[1], nullptr))) {
            return;
        }
        s.cl[1]->EndQuery(g_gtHeap, D3D12_QUERY_TYPE_TIMESTAMP, idx * 2 + 1);
        s.cl[1]->ResolveQueryData(g_gtHeap, D3D12_QUERY_TYPE_TIMESTAMP, idx * 2, 2, g_gtRb,
                                  static_cast<UINT64>(idx) * 16);
        s.cl[1]->Close();
        ID3D12CommandList *const l[] = {s.cl[1]};
        g_queue->ExecuteCommandLists(1, l);
        g_queue->Signal(g_gtFence, ++g_gtFv);
        QueryPerformanceCounter(&s.mark[1]);
        s.fv = g_gtFv;
        s.pending = true;
    }
}

bool gpuPoll(GpuTime &out) {
    if (!g_gtOk) {
        return false;
    }
    const UINT64 done = g_gtFence->GetCompletedValue();
    int best = -1;
    for (int i = 0; i < GT_N; i++) {
        if (g_gt[i].pending && g_gt[i].fv <= done && (best < 0 || g_gt[i].frame < g_gt[best].frame)) {
            best = i;
        }
    }
    if (best < 0) {
        return false;
    }
    GtSlot &s = g_gt[best];
    s.pending = false;
    const ULONGLONG now = GetTickCount64();
    if (now - g_gtCalT > 1000 || g_gtCalT == 0) {
        if (SUCCEEDED(g_queue->GetClockCalibration(&g_gtCalGpu, &g_gtCalCpu))) {
            g_gtCalT = now;
        }
    }
    if (g_gtCalT == 0u) {
        return false;
    }
    UINT64 ts[2] = {0, 0};
    D3D12_RANGE const r = {static_cast<SIZE_T>(best) * 16, static_cast<SIZE_T>(best) * 16 + 16};
    void *p = nullptr;
    if (FAILED(g_gtRb->Map(0, &r, &p)) || !p) {
        return false;
    }
    memcpy(ts, static_cast<const uint8_t *>(p) + static_cast<std::size_t>(best) * 16, 16);
    D3D12_RANGE const w = {0, 0};
    g_gtRb->Unmap(0, &w);
    LARGE_INTEGER qf;
    QueryPerformanceFrequency(&qf);
    auto const toQpc = [&](UINT64 t) {
        return static_cast<double>(g_gtCalCpu) + (static_cast<double>(static_cast<INT64>(t - g_gtCalGpu))) *
                                                     static_cast<double>(qf.QuadPart) / static_cast<double>(g_gtFreq);
    };
    out.frame = s.frame;
    out.startQpc = toQpc(ts[0]);
    out.endQpc = toQpc(ts[1]);
    out.markQpc[0] = static_cast<double>(s.mark[0].QuadPart);
    out.markQpc[1] = static_cast<double>(s.mark[1].QuadPart);
    return true;
}

}  // namespace vrxr
