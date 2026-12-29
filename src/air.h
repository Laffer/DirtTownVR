// air.h - volumetric fog and clouds, drawn over each eye's finished scene (shaders/air.hlsl).
// G is a table with the SDL GPU functions (vrprobe's JumpTable, or the preview tool's): nothing here depends on the rest of the mod.
#pragma once
#include <SDL3/SDL_gpu.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#pragma push_macro("min")  // windows.h may have been included with its own
#pragma push_macro("max")
#undef min
#undef max
#include "air_vs_dxil.h"
#include "air_map_dxil.h"
#include "air_air_dxil.h"
#include "air_blur_dxil.h"
#include "air_up_dxil.h"

namespace air {

struct Settings {
    bool clouds = false, fog = false;
    float cloudAmount = 0.0f;   // added to the game's own share of cloud, -50 .. 50 (%)
    float cloudThick = 150.0f;  // m
    float fogSight = 600.0f;    // m: about how far you can see at ground level
    float fogHeight = 40.0f;    // m: over this height it thins out
    float fogPatch = 0.5f;      // 0 even .. 1 patches
    float rays = 0.6f;          // light shafts 0 .. 1
    int quality = 1;            // 0 low, 1 medium, 2 high
    bool any() const { return clouds || fog; }
};

struct Params {  // the shaders' AirParams
    float rayC[4], rayX[4], rayY[4], cam[4], off[4], fog[4], fog2[4], cld[4], cld2[4], cld3[4], lit[4], shade[4], sunDir[4], sunCol[4],
        fogCol[4], map[4], size[4], shMain[4], shFar[4], lightVP[16], farVP[16];
};
static_assert(sizeof(Params) == 19 * 16 + 128, "must match AirParams in air.hlsl");

inline void lowSize(int quality, Uint32 w, Uint32 h, Uint32 &lw, Uint32 &lh) {
    const Uint32 d = quality <= 0 ? 6u : quality == 1 ? 4u : 3u;
    lw = std::max<Uint32>((w + d - 1) / d, 16);
    lh = std::max<Uint32>((h + d - 1) / d, 16);
}

// cam: the game's camera block (2128 bytes, View_0 in its shaders) with this eye's rays and position; off: the eye minus the game's
// camera (m); fogBase: ground height the fog lies on; shadow: the game's shadow map can be read.
inline Params makeParams(const float *cam, const float off[3], const Settings &s, float fogBase, bool shadow) {
    Params p;
    memset(&p, 0, sizeof p);
    for (int i = 0; i < 3; i++) {
        p.rayX[i] = cam[16 + i]; p.rayY[i] = cam[20 + i]; p.rayC[i] = cam[28 + i];
        p.cam[i] = cam[64 + i];
        p.off[i] = off[i];
        const float night = cam[328 + i];
        p.lit[i] = cam[120 + i] * night;
        p.shade[i] = cam[124 + i] * night;
        p.sunCol[i] = cam[92 + i] * night;
        p.fogCol[i] = cam[84 + i] * night * (1.0f - 0.24f * s.rays);  // the sun adds the rest where it shines (fs_air)
    }
    p.cam[3] = cam[70];
    p.off[3] = shadow ? 1.0f : 0.0f;
    const float dl = std::sqrt(cam[72] * cam[72] + cam[73] * cam[73] + cam[74] * cam[74]);
    for (int i = 0; i < 3; i++) p.sunDir[i] = dl > 1e-6f ? cam[72 + i] / dl : (i == 1 ? 1.0f : 0.0f);
    const float low = std::min(std::max((p.sunDir[1] + 0.02f) / 0.12f, 0.0f), 1.0f);  // no light from under the ground
    for (int i = 0; i < 3; i++) p.sunCol[i] *= low;
    p.fog[0] = 3.0f / std::max(s.fogSight, 10.0f);  // 5 % of a thing is left at that distance
    p.fog[1] = std::max(s.fogHeight, 1.0f);
    p.fog[2] = fogBase;
    p.fog[3] = s.fogPatch;
    p.fog2[0] = s.rays;
    p.fog2[1] = std::min(std::max(s.fogSight * 1.2f, 80.0f), 600.0f);
    p.fog2[2] = s.quality <= 0 ? 14.0f : s.quality == 1 ? 20.0f : 32.0f;
    p.fog2[3] = s.fog ? 1.0f : 0.0f;
    const float game = cam[123];
    p.cld[0] = cam[128];
    p.cld[1] = std::max(s.cloudThick, 10.0f);
    p.cld[2] = std::min(std::max(game + s.cloudAmount / 100.0f, 0.0f), 1.0f);
    p.cld[3] = s.clouds && p.cld[2] > 0.0f && cam[128] > 0.0f ? 1.0f : 0.0f;
    p.cld2[0] = std::max(cam[129], 1.0f);
    p.cld2[1] = cam[127];
    p.cld2[2] = cam[130];
    p.cld2[3] = cam[131];
    p.cld3[0] = s.quality <= 0 ? 24.0f : s.quality == 1 ? 36.0f : 56.0f;
    p.cld3[1] = s.quality <= 0 ? 4.0f : 5.0f;
    memcpy(p.lightVP, cam + 32, sizeof p.lightVP);
    memcpy(p.farVP, cam + 404, sizeof p.farVP);
    memcpy(p.shMain, cam + 396, sizeof p.shMain);
    memcpy(p.shFar, cam + 420, sizeof p.shFar);
    return p;
}

// The ground height the fog lies on: it follows the player's own height, far too slowly to be seen.
struct Base {
    float y = 0.0f;
    bool have = false;
    float step(float eyeY, float dt) {
        const float want = eyeY - 2.0f;
        if (!have || std::fabs(want - y) > 60.0f) { y = want; have = true; }
        else y += (want - y) * std::min(std::max(dt, 0.0f) / 60.0f, 1.0f);
        return y;
    }
};

// ---- the 3D noise (repeats in every direction): red billows, green rounded cells
static const int kNoise = 64;
inline float nHash(int x, int y, int z, int s) {
    unsigned h = (unsigned)x * 374761393u + (unsigned)y * 668265263u + (unsigned)z * 2147483647u + (unsigned)s * 1274126177u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= h >> 16;
    return (float)(h & 0xffffff) / 16777215.0f;
}
inline float nValue(float x, float y, float z, int per, int s) {
    const int xi = (int)x, yi = (int)y, zi = (int)z;
    const float fx = x - xi, fy = y - yi, fz = z - zi;
    const float u = fx * fx * fx * (fx * (fx * 6 - 15) + 10), v = fy * fy * fy * (fy * (fy * 6 - 15) + 10), w = fz * fz * fz * (fz * (fz * 6 - 15) + 10);
    float r = 0.0f;
    for (int k = 0; k < 8; k++)
        r += nHash((xi + (k & 1)) % per, (yi + ((k >> 1) & 1)) % per, (zi + (k >> 2)) % per, s) * ((k & 1) ? u : 1 - u) * ((k & 2) ? v : 1 - v) * ((k & 4) ? w : 1 - w);
    return r;
}
inline float nCell(float x, float y, float z, int per, int s) {
    const int xi = (int)x, yi = (int)y, zi = (int)z;
    float best = 9.0f;
    for (int c = -1; c <= 1; c++) for (int b = -1; b <= 1; b++) for (int a = -1; a <= 1; a++) {
        const int cx = xi + a, cy = yi + b, cz = zi + c, px = (cx + per) % per, py = (cy + per) % per, pz = (cz + per) % per;
        const float dx = cx + nHash(px, py, pz, s) - x, dy = cy + nHash(px, py, pz, s + 1) - y, dz = cz + nHash(px, py, pz, s + 2) - z;
        best = std::min(best, dx * dx + dy * dy + dz * dz);
    }
    return 1.0f - std::min(std::sqrt(best), 1.0f);
}
inline std::vector<unsigned char> makeNoise() {
    std::vector<unsigned char> px((size_t)kNoise * kNoise * kNoise * 4);
    size_t o = 0;
    for (int z = 0; z < kNoise; z++) for (int y = 0; y < kNoise; y++) for (int x = 0; x < kNoise; x++) {
        const float u = (x + 0.5f) / kNoise, v = (y + 0.5f) / kNoise, w = (z + 0.5f) / kNoise;
        const float a = (nValue(u * 4, v * 4, w * 4, 4, 1) * 0.55f + nValue(u * 8, v * 8, w * 8, 8, 2) * 0.28f + nValue(u * 16, v * 16, w * 16, 16, 3) * 0.17f);
        const float b = nCell(u * 4, v * 4, w * 4, 4, 11) * 0.6f + nCell(u * 8, v * 8, w * 8, 8, 21) * 0.27f + nCell(u * 16, v * 16, w * 16, 16, 31) * 0.13f;
        px[o++] = (unsigned char)(std::min(std::max(a, 0.0f), 1.0f) * 255.0f + 0.5f);
        px[o++] = (unsigned char)(std::min(std::max(b, 0.0f), 1.0f) * 255.0f + 0.5f);
        px[o++] = 0;
        px[o++] = 255;
    }
    return px;
}

template <class G> class Renderer {
public:
    const char *error = nullptr;  // why nothing is drawn
    bool failed() const { return st_ < 0; }
    bool ready() const { return st_ == 2; }

    // Makes the GPU objects. target: format of the scene's colour texture. True when it can draw.
    bool prepare(const G &g, SDL_GPUDevice *dev, SDL_GPUTextureFormat target) {
        if (st_ < 0) return false;
        if (st_ == 2) { if (target == fmt_) return true; return fail("the scene's colour format changed"); }
        if (st_ == 0) {
            if (!(g.SDL_GetGPUShaderFormats(dev) & SDL_GPU_SHADERFORMAT_DXIL)) return fail("needs Direct3D 12");
            st_ = 1;
            work_ = std::thread([this] {
#ifdef _WIN32
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
                noisePx_ = makeNoise();
                noiseDone_.store(true, std::memory_order_release);
            });
            work_.detach();
        }
        if (!noiseDone_.load(std::memory_order_acquire)) return false;
        fmt_ = target;
        SDL_GPUShader *vs = shader(g, dev, g_air_vs, sizeof g_air_vs, "vs_full", true, 0, 0);
        SDL_GPUShader *fm = shader(g, dev, g_air_map, sizeof g_air_map, "fs_map", false, 0, 1);
        SDL_GPUShader *fa = shader(g, dev, g_air_air, sizeof g_air_air, "fs_air", false, 4, 1);
        SDL_GPUShader *fb = shader(g, dev, g_air_blur, sizeof g_air_blur, "fs_blur", false, 2, 1);
        SDL_GPUShader *fu = shader(g, dev, g_air_up, sizeof g_air_up, "fs_up", false, 3, 1);
        if (vs && fm && fa && fb && fu) {
            const SDL_GPUTextureFormat rgba = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, r16 = SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
            pMap_ = pipe(g, dev, vs, fm, r16, SDL_GPU_TEXTUREFORMAT_INVALID, false);
            pAir_ = pipe(g, dev, vs, fa, rgba, r16, false);
            pBlur_ = pipe(g, dev, vs, fb, rgba, SDL_GPU_TEXTUREFORMAT_INVALID, false);
            pUp_ = pipe(g, dev, vs, fu, target, SDL_GPU_TEXTUREFORMAT_INVALID, true);
        }
        for (SDL_GPUShader *s : {vs, fm, fa, fb, fu}) if (s) g.SDL_ReleaseGPUShader(dev, s);
        smpNear_ = sampler(g, dev, SDL_GPU_FILTER_NEAREST, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE);
        smpLin_ = sampler(g, dev, SDL_GPU_FILTER_LINEAR, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE);
        smpWrap_ = sampler(g, dev, SDL_GPU_FILTER_LINEAR, SDL_GPU_SAMPLERADDRESSMODE_REPEAT);
        map_ = texture(g, dev, SDL_GPU_TEXTUREFORMAT_R16_FLOAT, kMap, kMap);
        white_ = texture(g, dev, SDL_GPU_TEXTUREFORMAT_R16_FLOAT, 1, 1);
        if (!pMap_ || !pAir_ || !pBlur_ || !pUp_ || !smpNear_ || !smpLin_ || !smpWrap_ || !map_ || !white_ || !uploadNoise(g, dev)) return fail("a GPU object could not be made");
        std::vector<unsigned char>().swap(noisePx_);
        st_ = 2;
        return true;
    }

    // Draws over `target` (one eye's finished scene). nd: the scene's normal / distance texture. shadow: the game's shadow map or null.
    // eye: 0 / 1 (each has its own small textures). Uses fragment uniform slot 0 of cmd: the caller puts its own data back.
    void draw(const G &g, SDL_GPUDevice *dev, SDL_GPUCommandBuffer *cmd, int eye, Params p, int quality, SDL_GPUTexture *target, Uint32 w, Uint32 h,
              SDL_GPUTexture *nd, SDL_GPUTexture *shadow) {
        if (st_ != 2) return;
        Low &lo = low_[eye & 1];
        Uint32 lw, lh;
        lowSize(quality, w, h, lw, lh);
        if (lo.w != lw || lo.h != lh || !lo.c || !lo.d || !lo.b) {
            for (SDL_GPUTexture **t : {&lo.c, &lo.d, &lo.b}) { if (*t) g.SDL_ReleaseGPUTexture(dev, *t); *t = nullptr; }
            lo.c = texture(g, dev, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, lw, lh);
            lo.b = texture(g, dev, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, lw, lh);
            lo.d = texture(g, dev, SDL_GPU_TEXTUREFORMAT_R16_FLOAT, lw, lh);
            lo.w = lw; lo.h = lh;
            if (!lo.c || !lo.d || !lo.b) { fail("no memory for its textures"); return; }
        }
        p.size[0] = (float)lw; p.size[1] = (float)lh; p.size[2] = (float)w; p.size[3] = (float)h;
        // the cloud pattern map: drawn again only when the eye (moving with the wind) has left its middle
        const float cx = p.cam[0] + p.cld2[2] * p.cam[3], cz = p.cam[2] + p.cld2[3] * p.cam[3];
        const bool redraw = p.cld[3] > 0.5f && (!mapOk_ || std::fabs(cx - mapX_) > 600.0f || std::fabs(cz - mapZ_) > 600.0f || mapScale_ != p.cld2[0]);
        if (redraw) { mapX_ = cx; mapZ_ = cz; mapScale_ = p.cld2[0]; mapOk_ = true; }
        p.map[0] = mapX_; p.map[1] = mapZ_; p.map[2] = kMapHalf; p.map[3] = 1.0f / kMap;
        if (!shadow) p.off[3] = 0.0f;
        g.SDL_PushGPUFragmentUniformData(cmd, 0, &p, sizeof p);
        if (redraw) { SDL_GPUTexture *t[1] = {map_}; pass(g, cmd, pMap_, t, 1, SDL_GPU_LOADOP_DONT_CARE, nullptr, 0); }
        {
            SDL_GPUTexture *t[2] = {lo.c, lo.d};
            const SDL_GPUTextureSamplerBinding b[4] = {{nd, smpNear_}, {shadow ? shadow : white_, smpNear_}, {map_, smpLin_}, {noise_, smpWrap_}};
            pass(g, cmd, pAir_, t, 2, SDL_GPU_LOADOP_DONT_CARE, b, 4);
        }
        {
            SDL_GPUTexture *t[1] = {lo.b};
            const SDL_GPUTextureSamplerBinding b[2] = {{lo.c, smpNear_}, {lo.d, smpNear_}};
            pass(g, cmd, pBlur_, t, 1, SDL_GPU_LOADOP_DONT_CARE, b, 2);
        }
        {
            SDL_GPUTexture *t[1] = {target};
            const SDL_GPUTextureSamplerBinding b[3] = {{lo.b, smpNear_}, {lo.d, smpNear_}, {nd, smpNear_}};
            pass(g, cmd, pUp_, t, 1, SDL_GPU_LOADOP_LOAD, b, 3);
        }
    }

private:
    static const Uint32 kMap = 1024;
    static constexpr float kMapHalf = 9000.0f;
    struct Low { SDL_GPUTexture *c = nullptr, *d = nullptr, *b = nullptr; Uint32 w = 0, h = 0; } low_[2];
    int st_ = 0;  // 0 not started, 1 noise being made, 2 ready, -1 cannot
    std::thread work_;
    std::atomic<bool> noiseDone_{false};
    std::vector<unsigned char> noisePx_;
    SDL_GPUTextureFormat fmt_ = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUGraphicsPipeline *pMap_ = nullptr, *pAir_ = nullptr, *pBlur_ = nullptr, *pUp_ = nullptr;
    SDL_GPUSampler *smpNear_ = nullptr, *smpLin_ = nullptr, *smpWrap_ = nullptr;
    SDL_GPUTexture *map_ = nullptr, *white_ = nullptr, *noise_ = nullptr;
    float mapX_ = 0.0f, mapZ_ = 0.0f, mapScale_ = 0.0f;
    bool mapOk_ = false;

    bool fail(const char *why) { error = why; st_ = -1; return false; }
    static SDL_GPUShader *shader(const G &g, SDL_GPUDevice *dev, const unsigned char *code, size_t n, const char *entry, bool vertex, Uint32 samplers, Uint32 uniforms) {
        SDL_GPUShaderCreateInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.code = code; ci.code_size = n; ci.entrypoint = entry;
        ci.format = SDL_GPU_SHADERFORMAT_DXIL;
        ci.stage = vertex ? SDL_GPU_SHADERSTAGE_VERTEX : SDL_GPU_SHADERSTAGE_FRAGMENT;
        ci.num_samplers = samplers; ci.num_uniform_buffers = uniforms;
        return g.SDL_CreateGPUShader(dev, &ci);
    }
    static SDL_GPUGraphicsPipeline *pipe(const G &g, SDL_GPUDevice *dev, SDL_GPUShader *vs, SDL_GPUShader *fs, SDL_GPUTextureFormat a, SDL_GPUTextureFormat b, bool blend) {
        SDL_GPUColorTargetDescription ct[2];
        memset(ct, 0, sizeof ct);
        ct[0].format = a;
        ct[1].format = b;
        if (blend) {  // light added + scene * what gets through; the scene's alpha stays
            SDL_GPUColorTargetBlendState &s = ct[0].blend_state;
            s.enable_blend = true;
            s.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
            s.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
            s.color_blend_op = SDL_GPU_BLENDOP_ADD;
            s.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
            s.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
            s.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        }
        SDL_GPUGraphicsPipelineCreateInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.vertex_shader = vs; ci.fragment_shader = fs;
        ci.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        ci.target_info.color_target_descriptions = ct;
        ci.target_info.num_color_targets = b == SDL_GPU_TEXTUREFORMAT_INVALID ? 1 : 2;
        return g.SDL_CreateGPUGraphicsPipeline(dev, &ci);
    }
    static SDL_GPUSampler *sampler(const G &g, SDL_GPUDevice *dev, SDL_GPUFilter f, SDL_GPUSamplerAddressMode m) {
        SDL_GPUSamplerCreateInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.min_filter = ci.mag_filter = f;
        ci.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        ci.address_mode_u = ci.address_mode_v = ci.address_mode_w = m;
        return g.SDL_CreateGPUSampler(dev, &ci);
    }
    static SDL_GPUTexture *texture(const G &g, SDL_GPUDevice *dev, SDL_GPUTextureFormat f, Uint32 w, Uint32 h) {
        SDL_GPUTextureCreateInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.type = SDL_GPU_TEXTURETYPE_2D;
        ci.format = f;
        ci.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        ci.width = w; ci.height = h; ci.layer_count_or_depth = 1; ci.num_levels = 1;
        return g.SDL_CreateGPUTexture(dev, &ci);
    }
    bool uploadNoise(const G &g, SDL_GPUDevice *dev) {
        SDL_GPUTextureCreateInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.type = SDL_GPU_TEXTURETYPE_3D;
        ci.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        ci.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = ci.height = ci.layer_count_or_depth = kNoise;
        ci.num_levels = 1;
        noise_ = g.SDL_CreateGPUTexture(dev, &ci);
        SDL_GPUTransferBufferCreateInfo tc;
        memset(&tc, 0, sizeof tc);
        tc.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        tc.size = (Uint32)noisePx_.size();
        SDL_GPUTransferBuffer *tb = noise_ ? g.SDL_CreateGPUTransferBuffer(dev, &tc) : nullptr;
        void *m = tb ? g.SDL_MapGPUTransferBuffer(dev, tb, false) : nullptr;
        bool ok = false;
        if (m) {
            memcpy(m, noisePx_.data(), noisePx_.size());
            g.SDL_UnmapGPUTransferBuffer(dev, tb);
            if (SDL_GPUCommandBuffer *cmd = g.SDL_AcquireGPUCommandBuffer(dev)) {
                SDL_GPUCopyPass *cp = g.SDL_BeginGPUCopyPass(cmd);
                SDL_GPUTextureTransferInfo src;
                memset(&src, 0, sizeof src);
                src.transfer_buffer = tb; src.pixels_per_row = kNoise; src.rows_per_layer = kNoise;
                SDL_GPUTextureRegion dst;
                memset(&dst, 0, sizeof dst);
                dst.texture = noise_; dst.w = dst.h = dst.d = kNoise;
                g.SDL_UploadToGPUTexture(cp, &src, &dst, false);
                g.SDL_EndGPUCopyPass(cp);
                ok = g.SDL_SubmitGPUCommandBuffer(cmd);
            }
        }
        if (tb) g.SDL_ReleaseGPUTransferBuffer(dev, tb);
        return ok;
    }
    static void pass(const G &g, SDL_GPUCommandBuffer *cmd, SDL_GPUGraphicsPipeline *pl, SDL_GPUTexture *const *t, Uint32 n, SDL_GPULoadOp load,
                     const SDL_GPUTextureSamplerBinding *b, Uint32 nb) {
        SDL_GPUColorTargetInfo ct[2];
        memset(ct, 0, sizeof ct);
        for (Uint32 i = 0; i < n; i++) { ct[i].texture = t[i]; ct[i].load_op = load; ct[i].store_op = SDL_GPU_STOREOP_STORE; }
        SDL_GPURenderPass *p = g.SDL_BeginGPURenderPass(cmd, ct, n, nullptr);
        if (!p) return;
        g.SDL_BindGPUGraphicsPipeline(p, pl);
        if (nb) g.SDL_BindGPUFragmentSamplers(p, 0, b, nb);
        g.SDL_DrawGPUPrimitives(p, 3, 1, 0, 0);
        g.SDL_EndGPURenderPass(p);
    }
};

}  // namespace air
#pragma pop_macro("max")
#pragma pop_macro("min")
