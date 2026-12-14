// diagnostics.cpp - hardware and OpenXR API layer summary written to the log at start-up.
// Part of the vrxr module (see vrxr.h); state shared between its files is declared in xr_internal.h.
#include "xr_internal.h"

namespace vrxr {

// ---- hardware summary for the log ----
void logHardware() {
    char cpu[128] = "";
    HKEY h = nullptr;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &h) ==
        ERROR_SUCCESS) {
        DWORD sz = sizeof cpu - 1;
        DWORD type = 0;
        RegQueryValueExA(h, "ProcessorNameString", nullptr, &type, reinterpret_cast<LPBYTE>(cpu), &sz);
        RegCloseKey(h);
    }
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    logf("hardware: CPU %s (%lu logical cores), RAM %.1f GB", (cpu[0] != 0) ? cpu : "unknown",
         static_cast<unsigned long>(si.dwNumberOfProcessors),
         static_cast<double>(ms.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0));
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
    if (HMODULE nt = GetModuleHandleA("ntdll.dll")) {
        RtlGetVersionFn fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(nt, "RtlGetVersion"));
        OSVERSIONINFOW vi{};
        vi.dwOSVersionInfoSize = sizeof vi;
        if (fn && fn(&vi) == 0) {
            logf("hardware: Windows %lu.%lu build %lu", vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber);
        }
    }
    if (!g_dev) {
        return;
    }
    const LUID luid = g_dev->GetAdapterLuid();
    HMODULE dx = LoadLibraryA("dxgi.dll");
    typedef HRESULT(WINAPI * CreateFactoryFn)(REFIID, void **);
    CreateFactoryFn cf = dx ? reinterpret_cast<CreateFactoryFn>(GetProcAddress(dx, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory4 *fac = nullptr;
    if (cf && SUCCEEDED(cf(__uuidof(IDXGIFactory4), (void **)&fac))) {
        IDXGIAdapter1 *ad = nullptr;
        if (SUCCEEDED(fac->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), (void **)&ad))) {
            DXGI_ADAPTER_DESC1 d{};
            ad->GetDesc1(&d);
            char name[256];
            WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof name, nullptr, nullptr);
            LARGE_INTEGER drv{};
            const bool haveDrv = SUCCEEDED(ad->CheckInterfaceSupport(__uuidof(IDXGIDevice), &drv));
            char dv[64] = "unknown";
            if (haveDrv) {
                snprintf(dv, sizeof dv, "%u.%u.%u.%u", static_cast<unsigned> HIWORD(drv.HighPart),
                         static_cast<unsigned> LOWORD(drv.HighPart), static_cast<unsigned> HIWORD(drv.LowPart),
                         static_cast<unsigned> LOWORD(drv.LowPart));
            }
            logf("hardware: GPU %s, vendor 0x%04x, %.1f GB dedicated VRAM, driver %s", name, d.VendorId,
                 static_cast<double>(d.DedicatedVideoMemory) / (1024.0 * 1024.0 * 1024.0), dv);
            ad->Release();
        }
        fac->Release();
    }
    int tw = 0;
    int th = 0;
    int add = 0;
    const int tier = vrsSupport(&tw, &th, &add);
    logf("hardware: variable rate shading tier %d%s", tier, tier >= 2 ? "" : " (fixed foveation needs tier 2)");
    if (tier >= 2) {
        logf("hardware: shading-rate image tile %dx%d, 4x4 rates %s", tw, th,
             (add != 0) ? "supported" : "not supported");
    }
}

// Log the OpenXR API layers the loader sees (implicit layers load for every OpenXR app and can interfere),
// plus the registry manifests and the layer environment variables.
void logApiLayers() {
    uint32_t nl = 0;
    if (XR_SUCCEEDED(xrEnumerateApiLayerProperties(0, &nl, nullptr))) {
        std::vector<XrApiLayerProperties> lp(nl, {XR_TYPE_API_LAYER_PROPERTIES});
        if ((nl != 0u) && XR_SUCCEEDED(xrEnumerateApiLayerProperties(nl, &nl, lp.data()))) {
            for (auto &l : lp) {
                logf("OpenXR API layer: %s (spec %u.%u.%u, impl %u) %s", l.layerName, XR_VERSION_MAJOR(l.specVersion),
                     XR_VERSION_MINOR(l.specVersion), XR_VERSION_PATCH(l.specVersion), l.layerVersion, l.description);
            }
        }
        logf("OpenXR API layers found by the loader: %u", nl);
    } else {
        logf("OpenXR API layers: could not enumerate");
    }
    const char *envs[] = {"XR_API_LAYER_PATH", "XR_ENABLE_API_LAYERS", "XR_RUNTIME_JSON", "XR_LOADER_DEBUG"};
    for (const char *e : envs) {
        char buf[1024];
        const DWORD got = GetEnvironmentVariableA(e, buf, sizeof buf);
        if (got > 0 && got < sizeof buf) {
            logf("OpenXR env %s=%s", e, buf);
        }
    }

    const struct {
        HKEY root;
        const char *rn;
        const wchar_t *sub;
        const char *kind;
    } keys[] = {{HKEY_LOCAL_MACHINE, "HKLM", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", "implicit"},
                {HKEY_LOCAL_MACHINE, "HKLM", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Explicit", "explicit"},
                {HKEY_CURRENT_USER, "HKCU", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", "implicit"},
                {HKEY_CURRENT_USER, "HKCU", L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Explicit", "explicit"}};

    for (auto &k : keys) {
        HKEY h = nullptr;
        if (RegOpenKeyExW(k.root, k.sub, 0, KEY_READ | KEY_WOW64_64KEY, &h) != ERROR_SUCCESS) {
            continue;
        }
        for (DWORD i = 0;; i++) {
            wchar_t name[1024];
            DWORD nlen = 1024;
            DWORD type = 0;
            DWORD data = 0;
            DWORD dlen = sizeof data;
            if (RegEnumValueW(h, i, name, &nlen, nullptr, &type, reinterpret_cast<LPBYTE>(&data), &dlen) !=
                ERROR_SUCCESS) {
                break;
            }
            char u[2048];
            WideCharToMultiByte(CP_UTF8, 0, name, -1, u, sizeof u, nullptr, nullptr);
            logf("OpenXR registry layer (%s %s): %s [%s]", k.rn, k.kind, u,
                 (type == REG_DWORD && data != 0) ? "disabled" : "enabled");
        }
        RegCloseKey(h);
    }
}

}  // namespace vrxr
