// ---- v1.0.2: high-quality downscale of eye images rendered above 100 % render scale, as two D3D12 compute passes between the
// game's eye image and the headset swapchain: a separable Mitchell-Netravali filter (B = C = 1/3) in linear light shrinks the
// image to the 100 % size, instead of leaving it to the runtime's simple sampling. The result (display-encoded RGBA8) is
// copied into an RGBA swapchain. Any failure falls back to the plain copy.
static const char *kDownHlsl = R"HLSL(
cbuffer C : register(b0) { uint sw, sh, dw, dh; };
Texture2D<float4> T0 : register(t0);
RWTexture2D<float4> U0 : register(u0);
float3 dec(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float3 enc(float3 c) { c = saturate(c); return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }
float mitchell(float x) {
    x = abs(x);
    const float B = 1.0 / 3.0, Cc = 1.0 / 3.0;
    if (x < 1) return ((12 - 9 * B - 6 * Cc) * x * x * x + (-18 + 12 * B + 6 * Cc) * x * x + (6 - 2 * B)) / 6;
    if (x < 2) return ((-B - 6 * Cc) * x * x * x + (6 * B + 30 * Cc) * x * x + (-12 * B - 48 * Cc) * x + (8 * B + 24 * Cc)) / 6;
    return 0;
}
// DownH: sw x sh (display-encoded) -> dw x sh (linear). DownV: dw x sh (linear) -> dw x dh (display-encoded).
[numthreads(8, 8, 1)] void DownH(uint3 id : SV_DispatchThreadID) {
    if (id.x >= dw || id.y >= sh) return;
    float r = (float)sw / (float)dw, cx = (id.x + 0.5) * r;
    int x0 = (int)floor(cx - 2 * r), x1 = (int)ceil(cx + 2 * r);
    float3 a = 0; float ws = 0;
    [loop] for (int x = x0; x <= x1; x++) {
        float w = mitchell((x + 0.5 - cx) / r);
        a += w * dec(T0.Load(int3(clamp(x, 0, (int)sw - 1), id.y, 0)).rgb); ws += w;
    }
    U0[id.xy] = float4(max(a / ws, 0), 1);
}
[numthreads(8, 8, 1)] void DownV(uint3 id : SV_DispatchThreadID) {
    if (id.x >= dw || id.y >= dh) return;
    float r = (float)sh / (float)dh, cy = (id.y + 0.5) * r;
    int y0 = (int)floor(cy - 2 * r), y1 = (int)ceil(cy + 2 * r);
    float3 a = 0; float ws = 0;
    [loop] for (int y = y0; y <= y1; y++) {
        float w = mitchell((y + 0.5 - cy) / r);
        a += w * T0.Load(int3(id.x, clamp(y, 0, (int)sh - 1), 0)).rgb; ws += w;
    }
    U0[id.xy] = float4(enc(a / ws), 1);
}
)HLSL";

struct DnEye { ID3D12Resource *hbuf = nullptr, *out = nullptr; uint32_t sw = 0, sh = 0, dw = 0, dh = 0; };
static DnEye g_dnEye[2];
static ID3D12RootSignature *g_dnRs = nullptr;
static ID3D12PipelineState *g_dnPso[2] = {};  // DownH, DownV
static ID3D12DescriptorHeap *g_dnHeap = nullptr;
static UINT g_dnInc = 0, g_dnSlot = 0;
static const UINT DN_SLOTS = 3 * 2 * 2 * 2;  // allocators x eyes x dispatches x 2 descriptors
static int g_dnState = 0;  // 0 not tried, 1 ready, -1 failed (plain copy from then on)

typedef HRESULT(WINAPI *PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const void *, void *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

static bool dnInit() {
    if (g_dnState) return g_dnState > 0;
    g_dnState = -1;
    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    PFN_D3DCompile compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    HMODULE d12 = GetModuleHandleA("d3d12.dll");
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE ser = d12 ? (PFN_D3D12_SERIALIZE_ROOT_SIGNATURE)GetProcAddress(d12, "D3D12SerializeRootSignature") : nullptr;
    if (!compile || !ser) { logf("downscale: d3dcompiler_47.dll or D3D12SerializeRootSignature not found, plain copy"); return false; }
    D3D12_DESCRIPTOR_RANGE rg[2] = {};
    rg[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg[0].NumDescriptors = 1; rg[0].OffsetInDescriptorsFromTableStart = 0;
    rg[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rg[1].NumDescriptors = 1; rg[1].OffsetInDescriptorsFromTableStart = 1;
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.Num32BitValues = 4; rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable.NumDescriptorRanges = 2; rp[1].DescriptorTable.pDescriptorRanges = rg;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd = {};
    rd.NumParameters = 2; rd.pParameters = rp;
    ID3DBlob *blob = nullptr, *err = nullptr;
    if (FAILED(ser(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
        FAILED(g_dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_dnRs)))) {
        logf("downscale: root signature failed%s%s", err ? ": " : "", err ? (const char *)err->GetBufferPointer() : "");
        if (blob) blob->Release();
        if (err) err->Release();
        return false;
    }
    blob->Release();
    if (err) err->Release();
    const char *entry[2] = {"DownH", "DownV"};
    for (int i = 0; i < 2; i++) {
        ID3DBlob *cs = nullptr, *ce = nullptr;
        if (FAILED(compile(kDownHlsl, strlen(kDownHlsl), "vrdown", nullptr, nullptr, entry[i], "cs_5_0", 1u << 15 /* OPTIMIZATION_LEVEL3 */, 0, &cs, &ce))) {
            logf("downscale: shader %s failed: %s", entry[i], ce ? (const char *)ce->GetBufferPointer() : "?");
            if (ce) ce->Release();
            return false;
        }
        if (ce) ce->Release();
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = g_dnRs;
        pd.CS.pShaderBytecode = cs->GetBufferPointer();
        pd.CS.BytecodeLength = cs->GetBufferSize();
        const HRESULT hr = g_dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_dnPso[i]));
        cs->Release();
        if (FAILED(hr)) { logf("downscale: pipeline %s failed (0x%08lx)", entry[i], (unsigned long)hr); return false; }
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = DN_SLOTS; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_dnHeap)))) { logf("downscale: descriptor heap failed"); return false; }
    g_dnInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_dnState = 1;
    logf("downscale: compute passes ready (Mitchell filter in linear light)");
    return true;
}
static void dnFreeEye(DnEye &E) {
    if (E.hbuf) E.hbuf->Release();
    if (E.out) E.out->Release();
    E = DnEye();
}
static ID3D12Resource *dnTex(uint32_t w, uint32_t h, DXGI_FORMAT f) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = f; d.SampleDesc.Count = 1; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource *r = nullptr;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&r)))) return nullptr;
    return r;
}
static bool dnEnsure(DnEye &E, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) {
    if (E.out && E.sw == sw && E.sh == sh && E.dw == dw && E.dh == dh) return true;
    gpuIdle();
    dnFreeEye(E);
    E.hbuf = dnTex(dw, sh, DXGI_FORMAT_R16G16B16A16_FLOAT);
    E.out = dnTex(dw, dh, DXGI_FORMAT_R8G8B8A8_UNORM);
    if (!E.hbuf || !E.out) { logf("downscale: out of video memory for %ux%u, plain copy from now on", sw, sh); dnFreeEye(E); g_dnState = -1; return false; }
    E.sw = sw; E.sh = sh; E.dw = dw; E.dh = dh;
    logf("downscale: eye buffers %ux%u -> %ux%u", sw, sh, dw, dh);
    return true;
}
static DXGI_FORMAT dnSrvFmt(int f) {
    if (f == 28 || f == 29) return DXGI_FORMAT_R8G8B8A8_UNORM;  // read the display-encoded bytes as they are (also from an sRGB texture)
    if (f == 87 || f == 91) return DXGI_FORMAT_B8G8R8A8_UNORM;
    return DXGI_FORMAT_UNKNOWN;
}
static void dnDispatch(int pso, ID3D12Resource *t0, DXGI_FORMAT f0, ID3D12Resource *u0, DXGI_FORMAT fu, const uint32_t c[4], uint32_t gx, uint32_t gy) {
    const UINT base = (g_dnSlot % (DN_SLOTS / 2)) * 2;
    g_dnSlot++;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_dnHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_dnHeap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)base * g_dnInc;
    gpu.ptr += (UINT64)base * g_dnInc;
    D3D12_SHADER_RESOURCE_VIEW_DESC s = {};
    s.Format = f0; s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    s.Texture2D.MipLevels = 1;
    g_dev->CreateShaderResourceView(t0, &s, cpu);
    D3D12_UNORDERED_ACCESS_VIEW_DESC u = {};
    u.Format = fu; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE h = cpu; h.ptr += g_dnInc;
    g_dev->CreateUnorderedAccessView(u0, nullptr, &u, h);
    g_list->SetPipelineState(g_dnPso[pso]);
    g_list->SetComputeRoot32BitConstants(0, 4, c, 0);
    g_list->SetComputeRootDescriptorTable(1, gpu);
    g_list->Dispatch((gx + 7) / 8, (gy + 7) / 8, 1);
}
// Records the passes for one eye; leaves the result in E.out (COPY_SOURCE state on return).
static bool dnRun(int eye, ID3D12Resource *src, int fmt, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) {
    DnEye &E = g_dnEye[eye & 1];
    if (!dnEnsure(E, sw, sh, dw, dh)) return false;
    const uint32_t c[4] = {sw, sh, dw, dh};
    ID3D12DescriptorHeap *heaps[1] = {g_dnHeap};
    g_list->SetDescriptorHeaps(1, heaps);
    g_list->SetComputeRootSignature(g_dnRs);
    auto tr = [&](ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) { D3D12_RESOURCE_BARRIER x = transition(r, a, b); g_list->ResourceBarrier(1, &x); };
    const D3D12_RESOURCE_STATES RD = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, UA = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    dnDispatch(0, src, dnSrvFmt(fmt), E.hbuf, DXGI_FORMAT_R16G16B16A16_FLOAT, c, dw, sh);
    tr(E.hbuf, UA, RD);
    dnDispatch(1, E.hbuf, DXGI_FORMAT_R16G16B16A16_FLOAT, E.out, DXGI_FORMAT_R8G8B8A8_UNORM, c, dw, dh);
    tr(E.hbuf, RD, UA);
    tr(E.out, UA, D3D12_RESOURCE_STATE_COPY_SOURCE);
    return true;
}
// Downscales one eye into its RGBA swapchain. False: not handled (the caller does the plain copy).
static bool dnToSwap(int eye, Swap &s, ID3D12Resource *src, int fmt, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) {
    if (dnSrvFmt(fmt) == DXGI_FORMAT_UNKNOWN || !dnInit()) return false;
    if (!ensureSwapchain(s, eye ? "eye 1 (downscaled)" : "eye 0 (downscaled)", dw, dh, 28, false)) return false;
    ID3D12Resource *dst = nullptr;
    if (!acquire(s, &dst)) return false;
    const int a = beginList();
    DnEye &E = g_dnEye[eye & 1];
    if (!dnRun(eye, src, fmt, sw, sh, dw, dh)) {
        endList(a);
        release(s);
        return false;
    }
    D3D12_RESOURCE_BARRIER pre = transition(dst, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
    g_list->ResourceBarrier(1, &pre);
    g_list->CopyResource(dst, E.out);
    D3D12_RESOURCE_BARRIER post[2] = {transition(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                      transition(E.out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    g_list->ResourceBarrier(2, post);
    endList(a);
    return release(s);
}
