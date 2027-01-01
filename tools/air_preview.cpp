// air_preview: draws the clouds and the water reflections (src/air.h) over a made-up site without the game, and times them.
//   air_preview <camera block .bin (2128 bytes)> <out.ppm> [w h key=value ...]
#include <SDL3/SDL.h>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include "../src/air.h"
#define FN(n) decltype(&::n) n = &::n;
struct Gpu {
    FN(SDL_GetGPUShaderFormats) FN(SDL_CreateGPUShader) FN(SDL_ReleaseGPUShader) FN(SDL_CreateGPUGraphicsPipeline) FN(SDL_CreateGPUSampler)
    FN(SDL_CreateGPUTexture) FN(SDL_ReleaseGPUTexture) FN(SDL_CreateGPUTransferBuffer) FN(SDL_ReleaseGPUTransferBuffer) FN(SDL_MapGPUTransferBuffer)
    FN(SDL_UnmapGPUTransferBuffer) FN(SDL_AcquireGPUCommandBuffer) FN(SDL_SubmitGPUCommandBuffer) FN(SDL_BeginGPUCopyPass) FN(SDL_EndGPUCopyPass)
    FN(SDL_UploadToGPUTexture) FN(SDL_BeginGPURenderPass) FN(SDL_EndGPURenderPass) FN(SDL_BindGPUGraphicsPipeline) FN(SDL_BindGPUFragmentSamplers)
    FN(SDL_SetGPUBlendConstants) FN(SDL_SetGPUScissor) FN(SDL_PushGPUFragmentUniformData) FN(SDL_DrawGPUPrimitives)
} g;
static SDL_GPUTexture *upload(SDL_GPUDevice *d, const std::vector<float> &px, Uint32 w, Uint32 h, int ch) {
    SDL_GPUTextureCreateInfo ci{};
    ci.format = ch == 4 ? SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT : SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
    ci.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    ci.width = w; ci.height = h; ci.layer_count_or_depth = 1; ci.num_levels = 1;
    SDL_GPUTexture *t = SDL_CreateGPUTexture(d, &ci);
    SDL_GPUTransferBufferCreateInfo tc{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, (Uint32)(px.size() * 4)};
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(d, &tc);
    memcpy(SDL_MapGPUTransferBuffer(d, tb, false), px.data(), px.size() * 4);
    SDL_UnmapGPUTransferBuffer(d, tb);
    SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(d);
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(c);
    SDL_GPUTextureTransferInfo s{tb, 0, w, h};
    SDL_GPUTextureRegion r{}; r.texture = t; r.w = w; r.h = h; r.d = 1;
    SDL_UploadToGPUTexture(cp, &s, &r, false);
    SDL_EndGPUCopyPass(cp);
    SDL_SubmitGPUCommandBuffer(c);
    SDL_ReleaseGPUTransferBuffer(d, tb);
    return t;
}
struct V { float x, y, z; };
template <class F> static void rows(int n, F f) {  // on every processor core but two
    const int k = std::max(1, (int)std::thread::hardware_concurrency() - 2);
    std::vector<std::thread> t;
    for (int i = 0; i < k; i++) t.emplace_back([=] { for (int y = i; y < n; y += k) f(y); });
    for (auto &x : t) x.join();
}
static bool meadow = false;
static float ground(float x, float z, float cy) { return cy - 2.0f + 14.0f * (std::sin(x * 0.011f) * std::cos(z * 0.013f)) + 0.00012f * (x * x + z * z); }
// a made-up site: rolling ground, a row of posts and a wall; distance along the unit ray d from o, or -1
static float trace(V o, V d, float cx, float cz, float cy, V &n, int &what) {
    float best = -1.0f;
    float t = 0.3f, pt = 0.0f;
    for (int i = 0; i < 260 && t < 900.0f; i++) {
        const float x = o.x + d.x * t, z = o.z + d.z * t, y = o.y + d.y * t;
        if (y < ground(x - cx, z - cz, cy)) {
            float a = pt, b = t;
            for (int k = 0; k < 12; k++) { const float m = 0.5f * (a + b); if (o.y + d.y * m < ground(o.x + d.x * m - cx, o.z + d.z * m - cz, cy)) b = m; else a = m; }
            best = b; what = 1;
            { const float gx = o.x + d.x * b - cx, gz = o.z + d.z * b - cz, ex = (ground(gx + 0.1f, gz, cy) - ground(gx - 0.1f, gz, cy)) / 0.2f, ez = (ground(gx, gz + 0.1f, cy) - ground(gx, gz - 0.1f, cy)) / 0.2f, q = std::sqrt(ex * ex + 1 + ez * ez); n = {-ex / q, 1 / q, -ez / q}; }
            break;
        }
        pt = t; t *= 1.025f; t += 0.02f;
    }
    for (int i = 0; i < 14; i++) {
        const float a = i * 0.45f, R = 18.0f + 9.0f * (i % 5), px = cx + R * std::cos(a), pz = cz + R * std::sin(a), r = i % 3 ? 0.7f : 2.5f, H = i % 3 ? 14.0f : 7.0f;
        const float ex = o.x - px, ez = o.z - pz, A = d.x * d.x + d.z * d.z, B = ex * d.x + ez * d.z, C = ex * ex + ez * ez - r * r, D = B * B - A * C;
        if (D <= 0.0f || A < 1e-9f) continue;
        const float tt = (-B - std::sqrt(D)) / A;
        const float y = o.y + d.y * tt;
        if (tt > 0.05f && (best < 0 || tt < best) && y < cy + H) { best = tt; what = 2; n = {(ex + d.x * tt) / r, 0, (ez + d.z * tt) / r}; }
    }
    const float ball[4][3] = {{4.0f, 2.3f, 0.6f}, {3.1f, 2.9f, 0.3f}, {4.6f, 0.9f, 0.45f}, {-2.5f, -3.5f, 0.5f}};  // resting on the ground
    for (const float *b : ball) {
        const float r = b[2], ex = o.x - cx - b[0], ey = o.y - (ground(b[0], b[1], cy) + 0.93f * r), ez = o.z - cz - b[1], B = ex * d.x + ey * d.y + ez * d.z, D = B * B - (ex * ex + ey * ey + ez * ez - r * r);
        if (D <= 0.0f) continue;
        const float tt = -B - std::sqrt(D);
        if (tt > 0.05f && (best < 0 || tt < best)) { best = tt; what = 2; n = {(ex + d.x * tt) / r, (ey + d.y * tt) / r, (ez + d.z * tt) / r}; }
    }
    if (!meadow) return best;
    for (int i = 0; i < 9; i++) {  // trees: three balls of leaves on a trunk
        const float px = cx + 9.0f * std::cos(i * 0.7f) + i, pz = cz + 12.0f * std::sin(i * 0.7f) + 3.0f, g = ground(px - cx, pz - cz, cy);
        const float ex = o.x - px, ez = o.z - pz, A = d.x * d.x + d.z * d.z, B = ex * d.x + ez * d.z, C = ex * ex + ez * ez - 0.03f, D = B * B - A * C;
        if (D > 0 && A > 1e-9f) { const float tt = (-B - std::sqrt(D)) / A, y = o.y + d.y * tt; if (tt > 0.05f && (best < 0 || tt < best) && y < g + 2.5f) { best = tt; what = 5; n = {(ex + d.x * tt) / 0.173f, 0, (ez + d.z * tt) / 0.173f}; } }
        for (int k = 0; k < 7; k++) {
            const float r = 0.75f, bx = ex - 0.7f * std::cos(k * 2.4f), by = o.y - (g + 2.3f + 0.35f * k), bz = ez - 0.7f * std::sin(k * 2.4f), b = bx * d.x + by * d.y + bz * d.z, q = b * b - (bx * bx + by * by + bz * bz - r * r);
            if (q > 0) { const float tt = -b - std::sqrt(q); if (tt > 0.05f && (best < 0 || tt < best)) { best = tt; what = 6; n = {(bx + d.x * tt) / r, (by + d.y * tt) / r, (bz + d.z * tt) / r}; } }
        }
    }
    const float g0 = ground(2.5f, 2.0f, cy);
    if (d.y < 0 || o.y < g0 + 0.5f) for (int i = 0; i < 700; i++) {  // blades: upright triangles
        const float px = cx + 2.5f + 2.2f * std::sin(i * 12.9898f), pz = cz + 2.0f + 2.2f * std::sin(i * 78.233f + 1.0f), a = i * 2.4f, nx = std::cos(a), nz = std::sin(a), H = 0.26f + 0.08f * std::sin(i * 3.1f);
        const float dn = d.x * nx + d.z * nz; if (std::fabs(dn) < 1e-4f) continue;
        const float tt = ((px - o.x) * nx + (pz - o.z) * nz) / dn; if (tt < 0.05f || (best > 0 && tt > best)) continue;
        const float y = o.y + d.y * tt - ground(px - cx, pz - cz, cy), s = (o.x + d.x * tt - px) * -nz + (o.z + d.z * tt - pz) * nx;
        if (y >= -0.05f && y < H && std::fabs(s) < 0.03f * (1 - y / H)) { best = tt; what = 4; n = {0, 1, 0}; }
    }
    return best;
}
// air::markWater on the graphics card: a shader that writes (0, 0.4, 0, 77), with and without the constant
static void markTest(SDL_GPUDevice *dev, bool kind) {
    auto shader = [&](const unsigned char *code, size_t n, const char *e, bool v) {
        SDL_GPUShaderCreateInfo ci{}; ci.code = code; ci.code_size = n; ci.entrypoint = e; ci.format = SDL_GPU_SHADERFORMAT_DXIL;
        ci.stage = v ? SDL_GPU_SHADERSTAGE_VERTEX : SDL_GPU_SHADERSTAGE_FRAGMENT; ci.num_samplers = v ? 0 : 2; ci.num_uniform_buffers = v ? 0 : 1;
        return SDL_CreateGPUShader(dev, &ci);
    };
    SDL_GPUColorTargetDescription ct{}; ct.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    const bool ok = kind ? air::markKind(ct) : air::markWater(ct);
    SDL_GPUGraphicsPipelineCreateInfo pi{};
    pi.vertex_shader = shader(g_air_vs, sizeof g_air_vs, "vs_full", true); pi.fragment_shader = shader(g_air_lblur, sizeof g_air_lblur, "fs_lblur", false);
    pi.target_info.color_target_descriptions = &ct; pi.target_info.num_color_targets = 1;
    SDL_GPUGraphicsPipeline *pl = SDL_CreateGPUGraphicsPipeline(dev, &pi);
    std::vector<float> a(64), one(16, 77.0f);
    for (int i = 0; i < 16; i++) { a[i * 4 + 1] = 0.4f; a[i * 4 + 3] = 77.0f; }
    SDL_GPUTexture *src = upload(dev, a, 4, 4, 4), *dep = upload(dev, one, 4, 4, 1);
    SDL_GPUTextureCreateInfo ti{}; ti.format = ct.format; ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET; ti.width = ti.height = 4; ti.layer_count_or_depth = ti.num_levels = 1;
    SDL_GPUSamplerCreateInfo si{}; SDL_GPUSampler *sm = SDL_CreateGPUSampler(dev, &si);
    air::Params p{}; p.size[2] = p.size[3] = p.look3[1] = p.look3[2] = 4;
    for (int m = 0; m < 2; m++) {
        SDL_GPUTexture *t = SDL_CreateGPUTexture(dev, &ti);
        SDL_GPUTransferBufferCreateInfo dc{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, 256 * 4}; SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &dc);
        SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(dev);
        SDL_PushGPUFragmentUniformData(c, 0, &p, sizeof p);
        SDL_GPUColorTargetInfo ci{}; ci.texture = t; ci.load_op = SDL_GPU_LOADOP_CLEAR; ci.clear_color = {5, 5, 5, 5}; ci.store_op = SDL_GPU_STOREOP_STORE;
        SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(c, &ci, 1, nullptr);
        SDL_BindGPUGraphicsPipeline(rp, pl);
        if (m) SDL_SetGPUBlendConstants(rp, kind ? air::kMachineMark : air::kWaterMark);
        const SDL_GPUTextureSamplerBinding b[2] = {{src, sm}, {dep, sm}};
        SDL_BindGPUFragmentSamplers(rp, 0, b, 2);
        SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
        SDL_EndGPURenderPass(rp);
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(c);
        SDL_GPUTextureRegion rg{}; rg.texture = t; rg.w = rg.h = 4; rg.d = 1; SDL_GPUTextureTransferInfo tt{tb, 0, 4, 4};
        SDL_DownloadFromGPUTexture(cp, &rg, &tt);
        SDL_EndGPUCopyPass(cp);
        SDL_GPUFence *f = SDL_SubmitGPUCommandBufferAndAcquireFence(c); SDL_WaitForGPUFences(dev, true, &f, 1);
        const unsigned short *h = (const unsigned short *)SDL_MapGPUTransferBuffer(dev, tb, false);
        auto hf = [](unsigned short v) { return std::ldexp((float)((v & 1023) | (v >> 10 & 31 ? 1024 : 0)), (v >> 10 & 31 ? (v >> 10 & 31) : 1) - 25); };
        printf("mark %d (%d): %.4f %.4f %.4f %.2f\n", m, ok, hf(h[0]), hf(h[1]), hf(h[2]), hf(h[3]));
    }
}
static float rain = 0.0f, clockAt = -1.0f;
static int seq = 0; static float turn = 0, tick = 0.011f, drive = 0;  // seq: so many pictures of an empty sky one after the other, the head turning (degrees a frame), the clock running (s), the eye driving (m/s)
static int coarse = 1;  // the made-up site is worked out for every so many pixels only: quick, for timing large pictures
static bool halfN = true, reach = false;  // reach: the game highlights the machines
int main(int argc, char **argv) {
    if (argc < 3) return 2;
    float cam[532];
    FILE *f = fopen(argv[1], "rb");
    if (!f || fread(cam, 1, sizeof cam, f) != sizeof cam) return 3;
    fclose(f);
    const Uint32 w = argc > 3 ? atoi(argv[3]) : 1200, h = argc > 4 ? atoi(argv[4]) : 1120;
    air::Settings s;
    s.clouds = true;
    float yaw = 0, pitch = 0, tanv = 0.9f; float level = -2.6f; int shots = 0; bool raw = false;
    for (int i = 5; i < argc; i++) {
        const std::string a = argv[i]; const size_t e = a.find('='); const std::string k = a.substr(0, e); const float v = (float)atof(a.c_str() + e + 1);
        if (k == "seq") seq = (int)v; else if (k == "turn") turn = v; else if (k == "tick") tick = v; else if (k == "drive") drive = v; else if (k == "coarse") coarse = std::max((int)v, 1); else if (k == "clouds") s.clouds = v != 0; else if (k == "shadow") s.cloudShadow = v; else if (k == "rain") rain = v; else if (k == "clock") clockAt = v; else if (k == "layers") s.cloudLayers = (int)v; else if (k == "contrast") s.cloudContrast = v; else if (k == "water") s.water = v != 0; else if (k == "mirror") s.mirror = v; else if (k == "ripples") s.ripples = v; else if (k == "level") level = v; else if (k == "half") halfN = v != 0; else if (k == "reach") reach = v != 0; else if (k == "meadow") meadow = v != 0; else if (k == "leaf") s.leaf = v; else if (k == "patches") s.patches = v; else if (k == "shore") s.shore = v; else if (k == "detail") s.detail = v; else if (k == "shine") s.shine = v; else if (k == "amount") s.cloudAmount = v; else if (k == "thick") s.cloudThick = v;
        else if (k == "q") s.quality = (int)v; else if (k == "yaw") yaw = v; else if (k == "pitch") pitch = v; else if (k == "tan") tanv = v; else if (k == "time") shots = (int)v; else if (k == "raw") raw = v != 0;
        else if (k == "t") cam[70] += v; else if (k == "x") cam[64] += v; else if (k == "sunup") { cam[73] = v; }
    }
    auto look = [&](float *cam, float yaw) {  // turns a camera block
    const float ya = yaw * 0.0174533f, pi = pitch * 0.0174533f;
    const V fw{std::cos(pi) * std::sin(ya), std::sin(pi), std::cos(pi) * std::cos(ya)}, ri{-std::cos(ya), 0, std::sin(ya)};
    const V up{ri.y * fw.z - ri.z * fw.y, ri.z * fw.x - ri.x * fw.z, ri.x * fw.y - ri.y * fw.x};
    const float th = tanv * w / h;
    cam[16] = ri.x * th; cam[17] = ri.y * th; cam[18] = ri.z * th; cam[20] = up.x * tanv; cam[21] = up.y * tanv; cam[22] = up.z * tanv; cam[28] = fw.x; cam[29] = fw.y; cam[30] = fw.z;
    cam[80] = 0.0f;  // no haze here
    const float ax[3][3] = {{ri.x, up.x, -fw.x}, {ri.y, up.y, -fw.y}, {ri.z, up.z, -fw.z}};
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) cam[48 + 4 * i + j] = ax[i][j];
    return std::array<V, 3>{ri, up, fw};
    };
    const auto axes = look(cam, yaw); const V ri = axes[0], up = axes[1], fw = axes[2];
    cam[71] = 1.0f / 1024;
    const float cx = cam[64], cy = cam[65], cz = cam[66];
    float sl = std::sqrt(cam[72] * cam[72] + cam[73] * cam[73] + cam[74] * cam[74]);
    const V sun{cam[72] / sl, cam[73] / sl, cam[74] / sl};
    // our own shadow map in the game's layout (atlas 3072 x 2048): main part 60 m, far part 300 m around the camera
    const int AW = 3072 / 2, AH = 1024;
    V sr{sun.z, 0, -sun.x}; { const float l = std::sqrt(sr.x * sr.x + sr.z * sr.z); sr.x /= l; sr.z /= l; }
    const V su{sun.y * sr.z - sun.z * sr.y, sun.z * sr.x - sun.x * sr.z, sun.x * sr.y - sun.y * sr.x};
    auto mat = [&](float *m, float R) {
        memset(m, 0, 64);
        const float a[3] = {sr.x, sr.y, sr.z}, b[3] = {su.x, su.y, su.z}, c[3] = {sun.x, sun.y, sun.z};
        for (int i = 0; i < 3; i++) { m[4 * i] = a[i] / R; m[4 * i + 1] = b[i] / R; m[4 * i + 2] = -c[i] / 1000.0f; }
        m[14] = 0.5f; m[15] = 1.0f;
    };
    mat(cam + 32, 60.0f); mat(cam + 404, 300.0f);
    cam[396] = 2.0f / 3.0f; cam[420] = 1.0f; cam[421] = 0.0005f; cam[423] = 1.0f / 3.0f;
    std::vector<float> sh((size_t)AW * AH, 1.0f);
    for (int part = 0; part < 2; part++) {
        const int N = part ? 512 : 1024, X0 = part ? 1024 : 0, Y0 = part ? 512 : 0; const float R = part ? 300.0f : 60.0f;
        rows(N, [&](int y) { for (int x = 0; x < N; x++) {
            const float u = ((x + 0.5f) / N * 2 - 1) * R, v = -((y + 0.5f) / N * 2 - 1) * R;
            const V o{cx + sr.x * u + su.x * v + sun.x * 400, cy + sr.y * u + su.y * v + sun.y * 400, cz + sr.z * u + su.z * v + sun.z * 400};
            V n; int what = 0; const float t = trace(o, V{-sun.x, -sun.y, -sun.z}, cx, cz, cy, n, what);
            if (t > 0) sh[(size_t)(Y0 + y) * AW + X0 + x] = 0.5f + (t - 400.0f) / 1000.0f;
        } });
    }
    std::vector<float> col((size_t)w * h * 4), nd((size_t)w * h * 4);
    rows((int)h, [&](int y) { if (y % coarse == 0) for (Uint32 x = 0; x < w; x += coarse) {
        const float nx = (x + 0.5f) / w * 2 - 1, ny = 1 - (y + 0.5f) / h * 2;
        const V r{cam[28] + nx * cam[16] + ny * cam[20], cam[29] + nx * cam[17] + ny * cam[21], cam[30] + nx * cam[18] + ny * cam[22]};
        const float l = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z); const V d{r.x / l, r.y / l, r.z / l};
        V n{0, 1, 0}; int what = 0; float t = trace(V{cx, cy, cz}, d, cx, cz, cy, n, what);
        const float tw = d.y < -1e-4f ? level / d.y : -1.0f;
        if (seq) t = -1.0f; else if (tw > 0 && tw < 400 && (t < 0 || tw < t)) { t = tw; what = 3; n = {0, 1, 0}; }
        float *c = &col[((size_t)y * w + x) * 4], *q = &nd[((size_t)y * w + x) * 4];
        c[3] = 1;
        if (t < 0) {
            const float k = std::pow(std::max(d.y, 0.0f), cam[116]), mu = std::max(d.x * sun.x + d.y * sun.y + d.z * sun.z, 0.0f), gl = cam[117] * std::pow(mu, cam[118]) + 0.18f * std::pow(mu, 8.0f);
            for (int i = 0; i < 3; i++) c[i] = (cam[84 + i] + (cam[88 + i] - cam[84 + i]) * k + gl * cam[92 + i]) * cam[328 + i] * (mu > cam[95] ? 2.0f : 1.0f);
            q[3] = 1e5f;
        } else {
            const float px = d.x * t, py = d.y * t, pz = d.z * t; float lit = 1;
            const float *m = cam + 32; float a = m[0] * px + m[4] * py + m[8] * pz, b = m[1] * px + m[5] * py + m[9] * pz, z = m[2] * px + m[6] * py + m[10] * pz + 0.5f;
            if (std::fabs(a) < 1 && std::fabs(b) < 1) lit = sh[(size_t)((0.5f - 0.5f * b) * 1023) * AW + (size_t)((0.5f + 0.5f * a) * 1023)] > z - 0.0006f ? 1.0f : 0.45f;
            const bool green = what == 4 || what == 6 || (what == 1 && meadow);
            const float base[3] = {green ? 0.30f : what == 5 ? 0.35f : what == 1 ? 0.62f : 0.75f, green ? 0.42f : what == 5 ? 0.25f : what == 1 ? 0.50f : 0.62f, green ? 0.13f : what == 5 ? 0.17f : what == 1 ? 0.34f : 0.2f}, nl = 0.6f + 0.4f * std::max(n.x * sun.x + n.y * sun.y + n.z * sun.z, 0.0f);
            for (int i = 0; i < 3; i++) c[i] = base[i] * lit * nl * cam[328 + i];
            q[3] = t / l; const float ln = what == 1 ? 0.38f : what == 3 ? 0.36f : what == 4 ? 0.4f : what >= 5 ? 1.12f : reach ? 1.5f : 1.08f; c[3] = what == 2 ? 0.5f : what == 4 ? 0.75f : what >= 5 ? 0.25f : 1.0f;  // as air.h marks them
            q[0] = ln * (n.x * ri.x + n.y * ri.y + n.z * ri.z); q[1] = ln * (n.x * up.x + n.y * up.y + n.z * up.z); q[2] = -ln * (n.x * fw.x + n.y * fw.y + n.z * fw.z);
            if (what == 3) {  // as water_fs: muddy water, the plain sky by the angle
                const float F = 0.02f + 0.98f * std::pow(1.0f + d.y, 5.0f), k = std::pow(-d.y, cam[116]), mu = std::max(d.x * sun.x - d.y * sun.y + d.z * sun.z, 0.0f), gl = cam[117] * std::pow(mu, cam[118]) + 0.18f * std::pow(mu, 8.0f);
                const float mud[3] = {0.34f, 0.27f, 0.17f};
                for (int i = 0; i < 3; i++) c[i] = (F * (cam[84 + i] + (cam[88 + i] - cam[84 + i]) * k + gl * cam[92 + i]) + (1 - F) * mud[i]) * cam[328 + i];
            }
        }
    } });
    if (coarse > 1) rows((int)h, [&](int y) { for (Uint32 x = 0; x < w; x++) {
        const size_t to = ((size_t)y * w + x) * 4, from = ((size_t)(y - y % coarse) * w + x - x % coarse) * 4;
        if (to != from) for (int i = 0; i < 4; i++) { col[to + i] = col[from + i]; nd[to + i] = nd[from + i]; }
    } });
    std::vector<float> nq = nd;
    if (halfN) rows((int)h, [&](int y) { for (size_t i = (size_t)y * w * 4, n = i + (size_t)w * 4; i < n; i++) { float &v = nq[i]; int e; const float m = std::frexp(v, &e); v = std::ldexp(std::round(m * 2048) / 2048, e); } });  // the game's texture holds half floats
    if (!SDL_Init(SDL_INIT_VIDEO)) return 4;
    SDL_GPUDevice *dev = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_DXIL, true, "direct3d12");
    if (!dev) { printf("no device: %s\n", SDL_GetError()); return 5; }
    if (shots < 0) { markTest(dev, false); markTest(dev, true); return 0; }
    SDL_GPUTexture *tc = upload(dev, col, w, h, 4), *tl = upload(dev, col, w, h, 4), *tn = upload(dev, nq, w, h, 4), *ts = upload(dev, sh, AW, AH, 1);
    air::Renderer<Gpu> r;
    const Uint64 t0 = SDL_GetTicksNS();
    while (!r.prepare(g, dev, SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT)) { if (r.failed()) { printf("failed: %s (%s)\n", r.error, SDL_GetError()); return 6; } SDL_Delay(1); }
    printf("ready in %.0f ms\n", (SDL_GetTicksNS() - t0) / 1e6);
    const float off[3] = {0, 0, 0};
    air::Params p = air::makeParams(cam, off, s, true); p.look[1] = rain; if (clockAt >= 0) p.cam[3] = clockAt;
    auto frame = [&](int n) {
        SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(dev);
        if (!raw) for (int i = 0; i < n; i++) r.draw(g, dev, c, 0, p, s.quality, s.water, true, tc, w, h, tn, ts, tl);
        SDL_GPUFence *fe = SDL_SubmitGPUCommandBufferAndAcquireFence(c);
        SDL_WaitForGPUFences(dev, true, &fe, 1);
        SDL_ReleaseGPUFence(dev, fe);
    };
    if (!seq) frame(1);
    SDL_GPUTransferBufferCreateInfo dc{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, w * h * 16};
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(dev, &dc);
    for (int sh = -40; sh < std::max(seq, 1); sh++) {
    if (!seq) sh = 0; else {
        float now[532]; memcpy(now, cam, sizeof now); look(now, yaw + sh * turn); now[70] += sh * tick; now[64] += sh * tick * drive;
        p = air::makeParams(now, off, s, true);
        SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(dev);
        SDL_GPUColorTargetInfo ci{}; ci.texture = tc; ci.load_op = SDL_GPU_LOADOP_CLEAR; ci.clear_color = {0.25f, 0.42f, 0.66f, 1}; ci.store_op = SDL_GPU_STOREOP_STORE;
        SDL_EndGPURenderPass(SDL_BeginGPURenderPass(c, &ci, 1, nullptr));
        SDL_SubmitGPUCommandBuffer(c);
        frame(1);
        if (sh < 0) continue;
    }
    SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(dev);
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(c);
    SDL_GPUTextureRegion rg{}; rg.texture = tc; rg.w = w; rg.h = h; rg.d = 1;
    SDL_GPUTextureTransferInfo ti{tb, 0, w, h};
    SDL_DownloadFromGPUTexture(cp, &rg, &ti);
    SDL_EndGPUCopyPass(cp);
    SDL_GPUFence *fe = SDL_SubmitGPUCommandBufferAndAcquireFence(c);
    SDL_WaitForGPUFences(dev, true, &fe, 1);
    const float *px = (const float *)SDL_MapGPUTransferBuffer(dev, tb, false);
    std::vector<unsigned char> out((size_t)w * h * 3);
    std::atomic<int> bad{0};
    rows((int)h, [&](int y) { for (size_t i = (size_t)y * w, n = i + w; i < n; i++) for (int k = 0; k < 3; k++) { const float v = px[i * 4 + k]; if (!(v >= 0 && v < 100)) bad++; out[i * 3 + k] = (unsigned char)(std::min(std::max(v, 0.0f), 1.0f) * 255 + 0.5f); } });
    f = fopen((std::string(argv[2]) + (seq ? "-" + std::to_string(sh) + ".ppm" : "")).c_str(), "wb"); fprintf(f, "P6\n%u %u\n255\n", w, h); fwrite(out.data(), 1, out.size(), f); fclose(f);
    SDL_UnmapGPUTransferBuffer(dev, tb);
    printf("bad values: %d\n", bad.load());
    }
    if (shots == 1000) {  // each of the looks by itself, and all, at the three qualities
        const air::Settings def = s;
        for (int q = 0; q < 3; q++) {
            printf("quality %d, ms per eye:", q);
            for (int k = 0; k < 6; k++) {
                s = def; s.quality = q;
                if (k != 5) { if (k != 4) s.leaf = s.patches = 0; if (k != 1) s.shore = 0; if (k != 2) s.detail = 0; if (k != 3) s.shine = 0; }
                p = air::makeParams(cam, off, s, true);
                for (int i = 0; i < 6; i++) frame(20);
                const Uint64 a = SDL_GetTicksNS(); for (int i = 0; i < 5; i++) frame(20); const Uint64 b = SDL_GetTicksNS();
                static const char *nm[] = {"none", "shore", "detail", "shine", "plants", "all"};
                printf(" %s %.2f", nm[k], (b - a) / 1e8);
            }
            printf("\n");
        }
    } else if (shots) {
        frame(10);
        const Uint64 a = SDL_GetTicksNS(); frame(shots); const Uint64 b = SDL_GetTicksNS();
        printf("%.3f ms per eye at %ux%u, quality %d\n", (b - a) / 1e6 / shots, w, h, s.quality);
    }
    return 0;
}
