// air.h - volumetric clouds and water reflections, drawn over each eye's finished scene (shaders/air.hlsl).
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
#include "air_dome_dxil.h"
#include "air_sky_dxil.h"
#include "air_water_dxil.h"
#include "air_wmix_dxil.h"
#include "air_lum_dxil.h"
#include "air_look_dxil.h"
#include "air_lblur_dxil.h"
#include "air_lmix_dxil.h"

namespace air {

struct Settings {
    bool clouds = false, water = true;
    float cloudAmount = 5.0f;   // added to the game's own share of cloud, -50 .. 50 (%)
    float cloudThick = 300.0f;  // m
    float cloudContrast = 1.0f; // darker shaded sides, brighter sunny ones and crisper edges, 0 .. 2
    float cloudShadow = 1.0f;   // how much of the sun the clouds keep off the ground, 0 .. 1 (the game: 0.35)
    int cloudLayers = 3;        // 1: the low ones alone, 2: and a layer above them, 3: and thin streaks far above
    float mirror = 0.3f;        // water: more mirror than the angle gives, 0 .. 1
    float rain = 0.7f;          // rings of raindrops on the water while it rains
    float ripples = 0.5f;       // 0 .. 1
    float murk = 0.4f;          // water: 0 as clear as the game's, 1 hardly any of the bed shows
    int quality = 2;            // 0 low, 1 medium, 2 high
    // each 0 (off) .. 1
    bool graphics = true;       // master switch for everything here
    float shore = 0.7f;         // wet ground beside water
    float detail = 0.5f;        // grain and bumps on the ground
    float shine = 0.5f;         // sky and sun on paint, steel and glass
    float leaf = 0.6f;          // the sun through leaves and blades
    float patches = 0.4f;       // lighter, darker and drier patches
    float grassTall = 1.0f;     // times the game's, 0.5 .. 2
    float grassSway = 1.0f;     // times the game's, 0 .. 3
    float treeSway = 1.0f;      // the game's trees stand still; 1: 0.16 m at 10 m up, 0 .. 3
    // The switches of the single settings: which are off. Their numbers stay as they were set.
    enum Switch { kAmount, kThick, kContrast, kShadow, kLayers, kMirror, kRipples, kRain, kMurk, kShore, kDetail, kShine, kLeaf, kPatches, kGrassTall, kTreeSway, kSwitches };
    unsigned off = 0;
    bool isOn(int w) const { return !(off & (1u << w)); }
    void turn(int w, bool on) { off = on ? off & ~(1u << w) : off | (1u << w); }
    Settings active() const {  // what is drawn: the game's own (or nothing) for those that are off
        Settings s = *this;
        s.off = 0;
        if (!isOn(kAmount)) s.cloudAmount = 0.0f;
        if (!isOn(kThick)) s.cloudThick = 150.0f;
        if (!isOn(kContrast)) s.cloudContrast = 0.0f;
        if (!isOn(kShadow)) s.cloudShadow = -1.0f;
        if (!isOn(kLayers)) s.cloudLayers = 1;
        if (!isOn(kMirror)) s.mirror = 0.0f;
        if (!isOn(kRipples)) s.ripples = 0.0f;
        if (!isOn(kRain)) s.rain = 0.0f;
        if (!isOn(kMurk)) s.murk = 0.0f;
        if (!isOn(kShore)) s.shore = 0.0f;
        if (!isOn(kDetail)) s.detail = 0.0f;
        if (!isOn(kShine)) s.shine = 0.0f;
        if (!isOn(kLeaf)) s.leaf = 0.0f;
        if (!isOn(kPatches)) s.patches = 0.0f;
        if (!isOn(kGrassTall)) s.grassTall = 1.0f;
        if (!isOn(kTreeSway)) s.treeSway = 0.0f;
        return s;
    }
    bool looks() const { const Settings s = active(); return s.shore > 0.0f || s.detail > 0.0f || s.shine > 0.0f || s.leaf > 0.0f || s.patches > 0.0f; }
    bool any() const { return graphics && (clouds || water || looks()); }
};

struct Params {  // the shaders' AirParams
    float rayC[4], rayX[4], rayY[4], cam[4], off[4], cld[4], cld2[4], cld3[4], lit[4], shade[4], sunDir[4], sunCol[4],
        map[4], size[4], shMain[4], shFar[4], invX[4], invY[4], invZ[4], wat[4], skyLow[4], skyHigh[4], skySun[4], haze[4], wsize[4], lightVP[16], farVP[16],
        vm0[4], vm1[4], vm2[4], look[4], look2[4], look3[4], gnd[4], veg[4], dome[4], domeA[4], domeB[4];
};
static_assert(sizeof(Params) == 36 * 16 + 128, "must match AirParams in air.hlsl");

// The picture of the sky (fs_dome): so many pixels on a side, and so many frames to draw one.
inline Uint32 domeSize(int quality) { return quality <= 0 ? 1536u : quality == 1 ? 2304u : 3072u; }
inline int domeFrames(int) { return 24; }
// The game's water writes a normal 0.4 long, and so do parts of its ground, grass and machines. To tell the water apart, its pipelines
// get this blend state on the normal / distance target: the normal times the pass's blend constant, the distance as it is. With SDL's
// default constant (1) nothing changes; with kWaterMark it is 0.36 long, which nothing else is.
static const SDL_FColor kWaterMark = {0.9f, 0.9f, 0.9f, 1.0f};
inline bool markWater(SDL_GPUColorTargetDescription &t) {
    SDL_GPUColorTargetBlendState &b = t.blend_state;
    if (t.format != SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT || b.enable_blend) return false;
    b.enable_blend = true;
    b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
    b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
    b.color_blend_op = SDL_GPU_BLENDOP_ADD;
    b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
    b.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    return true;
}

// The same for the ground (0.4 long: 0.38). The game's ink lines hardly change with it.
static const SDL_FColor kGroundMark = {0.95f, 0.95f, 0.95f, 1.0f}, kNoMark = {1.0f, 1.0f, 1.0f, 1.0f};
// Machines, trees and grass write lengths from 0.4 to 1.2 (the weight of the ink on them), so these cannot tell them apart. They are marked in
// the alpha of the scene's colour instead: always 1 there, and nothing in the game reads it.
inline bool markKind(SDL_GPUColorTargetDescription &t) {
    SDL_GPUColorTargetBlendState &b = t.blend_state;
    if (t.format != SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT || b.enable_blend || b.enable_color_write_mask) return false;
    b.enable_blend = true;
    b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
    b.color_blend_op = SDL_GPU_BLENDOP_ADD;
    b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
    b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
    b.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    return true;
}
static const SDL_FColor kMachineMark = {1.0f, 1.0f, 1.0f, 0.5f}, kTreeMark = {1.0f, 1.0f, 1.0f, 0.25f}, kGrassMark = {1.0f, 1.0f, 1.0f, 0.75f};
// The game's grass blades: their height (m, 0.26) and how far their tips lean in the wind (0.1). Only its grass and scrub shaders read these.
static const int kGrassHeight = 157, kGrassSway = 159;
inline void grassBlock(float *cam, float height, float sway) { cam[kGrassHeight] *= height; cam[kGrassSway] *= sway; }

// The scene's shaders write each pixel's distance as -(back axis . place + cam[62]), the place being relative to the game's own camera: without
// this it is the distance from there, and everything placed by it slides over the ground as the head moves. t: place in the eye's view = V * place + t.
inline void eyeDistance(float *cam, const float t[3]) { cam[62] += t[2]; }

// The game's water shaders: opacity = least + (1 - least) * (1 - exp(-depth / sight)), sight (m) and least in the camera block. The game
// has 2.5 m and 0.35, so shallow water is mostly its bed.
static const int kWaterSight = 192, kWaterLeast = 193;
inline void murkWater(float *cam, float murk) {
    const float m = std::min(std::max(murk, 0.0f), 1.0f);
    if (m <= 0.0f || !(cam[kWaterSight] > 0.0f)) return;
    cam[kWaterSight] *= std::pow(0.15f, m);
    const float least = std::min(std::max(cam[kWaterLeast], 0.0f), 1.0f);
    cam[kWaterLeast] = least + (1.0f - least) * 0.8f * m;
}

inline void waterSize(int quality, Uint32 w, Uint32 h, Uint32 &lw, Uint32 &lh) {
    const Uint32 d = quality <= 0 ? 3u : 2u;
    lw = std::max<Uint32>((w + d - 1) / d, 16);
    lh = std::max<Uint32>((h + d - 1) / d, 16);
}

// How hard it rains, 0 .. 1. The game draws rain and snow with one shader (snow_vs), so many instances, from a block of 80 bytes: [7] opacity,
// which it fades in and out, [11] length of a streak (0 for snow). The instances go with the square root of the rainfall; how many there are at most
// is in the game's own files, so the most seen counts as a downpour.
struct Rain {
    float most = 1500.0f, now = 0.0f, want = 0.0f;
    static bool falls(const float *b) { return b[11] > 0.001f && b[11] < 5.0f && b[7] > 0.0f && b[7] <= 4.0f && b[0] > 0.5f && b[2] > 0.0f; }
    void drawn(const float *b, unsigned n) {
        if (!falls(b) || n == 0 || n > 2000000u) return;
        most = std::max(most, (float)n);
        want = std::max(want, std::min((float)n / most, 1.0f));
    }
    void frame(float dt) {  // once per frame
        now += (want - now) * (1.0f - std::exp(-std::min(std::max(dt, 0.0f), 0.1f) / 0.4f));
        if (want == 0.0f && now < 0.005f) now = 0.0f;
        want = 0.0f;
    }
};

// The game's shaders darken the sun where its cloud pattern passes over, but only by 35 %, which with its bright shade is hardly 15 % of the light.
// With our clouds: as dark as the player wants, and for as many clouds as there are. s: Settings::active().
static const int kCloudDark = 119, kCloudShare = 123;
inline void cloudLight(float *cam, const Settings &s) {
    if (!s.graphics || !s.clouds) return;
    cam[kCloudShare] = std::min(std::max(cam[kCloudShare] + s.cloudAmount / 100.0f, 0.0f), 1.0f);
    if (s.cloudShadow >= 0.0f) cam[kCloudDark] = std::min(s.cloudShadow, 1.0f);
}

// cam: the game's camera block (2128 bytes, View_0 in its shaders) with this eye's rays and position; off: the eye minus the game's
// camera (m); shadow: the game's shadow map can be read.
// set: the player's, share: cam has been through cloudLight already.
inline Params makeParams(const float *cam, const float off[3], const Settings &set, bool shadow, bool share = false) {
    const Settings s = set.active();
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
        p.skyLow[i] = cam[84 + i] * night;
        p.skyHigh[i] = cam[88 + i] * night;
        p.skySun[i] = cam[92 + i] * night;
        p.haze[i] = cam[132 + i];
    }
    if (s.clouds) {  // the game's flat clouds, mirrored in water, keep their own light
        const float k = std::min(std::max(s.cloudContrast, 0.0f), 2.0f);
        for (int i = 0; i < 3; i++) { p.lit[i] *= 1.0f + 0.10f * k; p.shade[i] *= 1.0f - 0.24f * k; }
        p.shade[3] = k;
    }
    p.cam[3] = cam[70];
    p.off[3] = shadow ? 1.0f : 0.0f;
    const float dl = std::sqrt(cam[72] * cam[72] + cam[73] * cam[73] + cam[74] * cam[74]);
    for (int i = 0; i < 3; i++) p.sunDir[i] = dl > 1e-6f ? cam[72 + i] / dl : (i == 1 ? 1.0f : 0.0f);
    const float low = std::min(std::max((p.sunDir[1] + 0.02f) / 0.12f, 0.0f), 1.0f);  // no light from under the ground
    for (int i = 0; i < 3; i++) p.sunCol[i] *= low;
    const float game = cam[123];
    p.cld[0] = cam[128];
    p.cld[1] = std::max(s.cloudThick, 10.0f);
    p.cld[2] = std::min(std::max(game + (s.clouds && !share ? s.cloudAmount / 100.0f : 0.0f), 0.0f), 1.0f);
    p.cld[3] = s.clouds && p.cld[2] > 0.0f && cam[128] > 0.0f ? 1.0f : 0.0f;
    p.cld2[0] = std::max(cam[129], 1.0f);
    p.cld2[1] = cam[127];
    p.cld2[2] = cam[130];
    p.cld2[3] = cam[131];
    p.cld3[0] = s.quality <= 0 ? 64.0f : s.quality == 1 ? 96.0f : 160.0f;
    p.cld3[1] = s.quality <= 0 ? 4.0f : 5.0f;
    p.cld3[2] = p.cld[3] > 0.5f ? 2.0f : !s.clouds && game > 0.0f && cam[128] > 0.0f ? 1.0f : 0.0f;
    p.cld3[3] = game;
    p.sunCol[3] = cam[128] > 0.0f ? std::min(std::max(share || !s.clouds || s.cloudShadow < 0.0f ? cam[kCloudDark] : s.cloudShadow, 0.0f), 1.0f) : 0.0f;
    p.skyLow[3] = cam[116];
    p.skyHigh[3] = std::max(cam[80], 0.0f);
    p.skySun[3] = cam[117];
    p.haze[3] = cam[118];
    // the rays turned round: a place q = z * C + x * X + y * Y
    const float *X = p.rayX, *Y = p.rayY, *C = p.rayC;
    const float yc[3] = {Y[1] * C[2] - Y[2] * C[1], Y[2] * C[0] - Y[0] * C[2], Y[0] * C[1] - Y[1] * C[0]};
    const float cx[3] = {C[1] * X[2] - C[2] * X[1], C[2] * X[0] - C[0] * X[2], C[0] * X[1] - C[1] * X[0]};
    const float xy[3] = {X[1] * Y[2] - X[2] * Y[1], X[2] * Y[0] - X[0] * Y[2], X[0] * Y[1] - X[1] * Y[0]};
    const float det = X[0] * yc[0] + X[1] * yc[1] + X[2] * yc[2];
    const bool turned = std::fabs(det) > 1e-6f;
    if (turned) for (int i = 0; i < 3; i++) { p.invX[i] = yc[i] / det; p.invY[i] = cx[i] / det; p.invZ[i] = xy[i] / det; }
    if (s.water && turned) {
        p.wat[0] = 0.4f * s.mirror;
        p.look[1] = std::min(std::max(s.rain, 0.0f), 1.0f);  // times how hard it rains
        p.wat[1] = 0.30f * s.ripples;
        p.wat[2] = s.quality <= 0 ? 20.0f : s.quality == 1 ? 32.0f : 28.0f;
        p.look2[2] = s.quality <= 1 ? 1.0f : 2.0f;  // rays
    }
    p.look[0] = (float)std::min(std::max(s.cloudLayers, 1), 3);
    memcpy(p.lightVP, cam + 32, sizeof p.lightVP);
    memcpy(p.farVP, cam + 404, sizeof p.farVP);
    memcpy(p.shMain, cam + 396, sizeof p.shMain);
    memcpy(p.shFar, cam + 420, sizeof p.shFar);
    memcpy(p.vm0, cam + 48, sizeof p.vm0);
    memcpy(p.vm1, cam + 52, sizeof p.vm1);
    memcpy(p.vm2, cam + 56, sizeof p.vm2);
    if (turned) {
        p.look[2] = std::min(std::max(s.shore, 0.0f), 1.0f);
        p.look[3] = std::min(std::max(s.detail, 0.0f), 1.0f);
        p.look2[0] = std::min(std::max(s.shine, 0.0f), 1.0f);
        const float g[2] = {s.leaf, s.patches};
        for (int i = 0; i < 2; i++) p.veg[i] = std::min(std::max(g[i], 0.0f), 1.0f);
    }
    for (int i = 0; i < 3; i++) p.gnd[i] = 0.30f * cam[140 + i] * cam[328 + i];
    return p;
}

// The eye (or the clock) is too far from where a picture of the sky was taken for it to be of use.
inline bool domeFar(const float a[4], const float b[4]) {
    const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return !(x * x + y * y + z * z < 40.0f * 40.0f && std::fabs(a[3] - b[3]) < 4.0f);
}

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
        SDL_GPUShader *fd = shader(g, dev, g_air_dome, sizeof g_air_dome, "fs_dome", false, 4, 1);
        SDL_GPUShader *fs = shader(g, dev, g_air_sky, sizeof g_air_sky, "fs_sky", false, 6, 1);
        SDL_GPUShader *fw = shader(g, dev, g_air_water, sizeof g_air_water, "fs_water", false, 5, 1);
        SDL_GPUShader *fx = shader(g, dev, g_air_wmix, sizeof g_air_wmix, "fs_wmix", false, 2, 1);
        SDL_GPUShader *l1 = shader(g, dev, g_air_lum, sizeof g_air_lum, "fs_lum", false, 2, 0);
        SDL_GPUShader *l2 = shader(g, dev, g_air_look, sizeof g_air_look, "fs_look", false, 3, 1);
        SDL_GPUShader *l3 = shader(g, dev, g_air_lblur, sizeof g_air_lblur, "fs_lblur", false, 2, 1);
        SDL_GPUShader *l4 = shader(g, dev, g_air_lmix, sizeof g_air_lmix, "fs_lmix", false, 4, 1);
        if (vs && l1 && l2 && l3 && l4) {  // without these the clouds and the water still work
            const SDL_GPUTextureFormat f4 = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
            pLum_ = pipe(g, dev, vs, l1, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, SDL_GPU_TEXTUREFORMAT_INVALID, false);
            pLook_ = pipe(g, dev, vs, l2, f4, SDL_GPU_TEXTUREFORMAT_INVALID, false);
            pLblur_ = pipe(g, dev, vs, l3, f4, SDL_GPU_TEXTUREFORMAT_INVALID, false);
            pLmix_ = pipe(g, dev, vs, l4, target, SDL_GPU_TEXTUREFORMAT_INVALID, true);
        }
        if (vs && fm && fd && fs && fw && fx) {
            const SDL_GPUTextureFormat rgba = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, r16 = SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
            pMap_ = pipe(g, dev, vs, fm, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, SDL_GPU_TEXTUREFORMAT_INVALID, false);
            pDome_ = pipe(g, dev, vs, fd, rgba, r16, false);
            pSky_ = pipe(g, dev, vs, fs, target, SDL_GPU_TEXTUREFORMAT_INVALID, true);
            pWater_ = pipe(g, dev, vs, fw, rgba, SDL_GPU_TEXTUREFORMAT_INVALID, false);
            pMix_ = pipe(g, dev, vs, fx, target, SDL_GPU_TEXTUREFORMAT_INVALID, true);
        }
        for (SDL_GPUShader *s : {vs, fm, fd, fs, fw, fx, l1, l2, l3, l4}) if (s) g.SDL_ReleaseGPUShader(dev, s);
        smpNear_ = sampler(g, dev, SDL_GPU_FILTER_NEAREST, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE);
        smpLin_ = sampler(g, dev, SDL_GPU_FILTER_LINEAR, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE);
        smpWrap_ = sampler(g, dev, SDL_GPU_FILTER_LINEAR, SDL_GPU_SAMPLERADDRESSMODE_REPEAT);
        map_ = texture(g, dev, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, kMap, kMap);
        white_ = texture(g, dev, SDL_GPU_TEXTUREFORMAT_R16_FLOAT, 1, 1);
        if (!pMap_ || !pDome_ || !pSky_ || !pWater_ || !pMix_ || !smpNear_ || !smpLin_ || !smpWrap_ || !map_ || !white_ || !uploadNoise(g, dev)) return fail("a GPU object could not be made");
        std::vector<unsigned char>().swap(noisePx_);
        st_ = 2;
        return true;
    }

    bool looksReady() const { return st_ == 2 && pLum_ && pLook_ && pLblur_ && pLmix_; }

    // Draws over `target` (one eye's finished scene): the clouds when p has them, the reflections when `water` (there is water in the
    // picture). nd: the scene's normal / distance texture. shadow: the game's shadow map or null. lit: the scene before its ink lines (markKind's alpha) or null. eye: 0 / 1 (each has its own small
    // textures). Uses fragment uniform slot 0 of cmd: the caller puts its own data back.
    void draw(const G &g, SDL_GPUDevice *dev, SDL_GPUCommandBuffer *cmd, int eye, Params p, int quality, bool water, bool looks, SDL_GPUTexture *target, Uint32 w, Uint32 h,
              SDL_GPUTexture *nd, SDL_GPUTexture *shadow, SDL_GPUTexture *lit) {
        if (st_ != 2) return;
        const bool clouds = p.cld[3] > 0.5f;
        water = water && p.wat[2] > 0.0f;
        looks = looks && looksReady() && (p.look[2] > 0.0f || p.look[3] > 0.0f || p.look2[0] > 0.0f || p.veg[0] > 0.0f || p.veg[1] > 0.0f);
        if (!clouds && !water && !looks) return;
        const SDL_GPUTextureFormat rgba = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
        Low &lo = low_[eye & 1];
        Uint32 ww, wh;
        waterSize(quality, w, h, ww, wh);
        if (water && (lo.ww != ww || lo.wh != wh)) {
            if (lo.r) g.SDL_ReleaseGPUTexture(dev, lo.r);
            lo.r = texture(g, dev, rgba, ww, wh);
            lo.ww = ww; lo.wh = wh;
            if (!lo.r) { fail("no memory for its textures"); return; }
        }
        if (looks && (lo.fw != w || lo.fh != h)) {
            for (SDL_GPUTexture **t : {&lo.lum, &lo.l0, &lo.l1}) { if (*t) g.SDL_ReleaseGPUTexture(dev, *t); *t = nullptr; }
            lo.lum = texture(g, dev, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, w, h);
            for (SDL_GPUTexture **t : {&lo.l0, &lo.l1}) *t = texture(g, dev, rgba, (w + 1) / 2, (h + 1) / 2);
            lo.fw = w; lo.fh = h;
            if (!lo.lum || !lo.l0 || !lo.l1) { fail("no memory for its textures"); return; }
        }
        p.look3[1] = (float)((w + 1) / 2); p.look3[2] = (float)((h + 1) / 2);
        p.look3[3] = 2.0f * std::sqrt(p.rayY[0] * p.rayY[0] + p.rayY[1] * p.rayY[1] + p.rayY[2] * p.rayY[2]) / (float)std::max<Uint32>(h, 1);
        p.size[2] = (float)w; p.size[3] = (float)h;
        p.wsize[0] = (float)ww; p.wsize[1] = (float)wh;
        p.wat[3] = 2.0f * std::sqrt(p.rayY[0] * p.rayY[0] + p.rayY[1] * p.rayY[1] + p.rayY[2] * p.rayY[2]) / (float)std::max<Uint32>(wh, 1);
        // the cloud pattern map: drawn again only when the eye (moving with the wind) has left its middle
        const float cx = p.cam[0] + p.cld2[2] * p.cam[3], cz = p.cam[2] + p.cld2[3] * p.cam[3];
        const bool redraw = (clouds || p.cld3[2] > 0.5f) && (!mapOk_ || std::fabs(cx - mapX_) > 600.0f || std::fabs(cz - mapZ_) > 600.0f || mapScale_ != p.cld2[0]);
        if (redraw) { mapX_ = cx; mapZ_ = cz; mapScale_ = p.cld2[0]; mapOk_ = true; }
        p.map[0] = mapX_; p.map[1] = mapZ_; p.map[2] = kMapHalf; p.map[3] = 1.0f / kMap;
        if (!shadow) p.off[3] = 0.0f;
        g.SDL_PushGPUFragmentUniformData(cmd, 0, &p, sizeof p);
        if (redraw) { SDL_GPUTexture *t[1] = {map_}; pass(g, cmd, pMap_, t, 1, SDL_GPU_LOADOP_DONT_CARE, nullptr, 0); }
        if (looks) {  // first: the water mirrors the ground as it looks then
            {
                SDL_GPUTexture *t[1] = {lo.lum};
                const SDL_GPUTextureSamplerBinding b[2] = {{target, smpNear_}, {lit ? lit : white_, smpNear_}};
                pass(g, cmd, pLum_, t, 1, SDL_GPU_LOADOP_DONT_CARE, b, 2);
            }
            SDL_GPUTexture *t1[1] = {lo.l0}, *t2[1] = {lo.l1}, *t3[1] = {target};
            const SDL_GPUTextureSamplerBinding b1[3] = {{nd, smpNear_}, {shadow ? shadow : white_, smpNear_}, {lo.lum, smpNear_}};
            pass(g, cmd, pLook_, t1, 1, SDL_GPU_LOADOP_DONT_CARE, b1, 3);
            const SDL_GPUTextureSamplerBinding b2[2] = {{lo.l0, smpNear_}, {nd, smpNear_}};
            pass(g, cmd, pLblur_, t2, 1, SDL_GPU_LOADOP_DONT_CARE, b2, 2);
            const SDL_GPUTextureSamplerBinding b3[4] = {{nd, smpNear_}, {lo.l1, smpNear_}, {lo.lum, smpNear_}, {noise_, smpWrap_}};
            pass(g, cmd, pLmix_, t3, 1, SDL_GPU_LOADOP_LOAD, b3, 4);
        }
        // target last: the water mirrors the clouds above, so they go first
        const SDL_GPUTextureSamplerBinding in[5] = {{nd, smpNear_}, {shadow ? shadow : white_, smpNear_}, {map_, smpLin_}, {noise_, smpWrap_}, {target, smpLin_}};
        if (clouds) {
            if (eye == 0 || !domeOk_) { if (!drawDome(g, dev, cmd, p, quality)) return; }
            p.dome[0] = (float)domeRow_ / domeFrames(quality);
            p.dome[2] = (float)domeSize_;
            const Dome &was = dome_[domeTwo_ ? 0 : 1];
            memcpy(p.domeA, was.eye, sizeof p.domeA);
            memcpy(p.domeB, dome_[1].eye, sizeof p.domeB);
            g.SDL_PushGPUFragmentUniformData(cmd, 0, &p, sizeof p);
            SDL_GPUTexture *t[1] = {target};
            const SDL_GPUTextureSamplerBinding b[6] = {{nd, smpNear_}, {was.c, smpLin_}, {was.h, smpLin_}, {noise_, smpWrap_}, {dome_[1].c, smpLin_}, {dome_[1].h, smpLin_}};
            pass(g, cmd, pSky_, t, 1, SDL_GPU_LOADOP_LOAD, b, 6);
        }
        if (water) {
            SDL_GPUTexture *t[1] = {lo.r};
            pass(g, cmd, pWater_, t, 1, SDL_GPU_LOADOP_DONT_CARE, in, 5);
            SDL_GPUTexture *t2[1] = {target};
            const SDL_GPUTextureSamplerBinding b[2] = {{lo.r, smpLin_}, {nd, smpNear_}};
            pass(g, cmd, pMix_, t2, 1, SDL_GPU_LOADOP_LOAD, b, 2);
        }
    }

private:
    // The picture of the sky, three times: [0] the older and [1] the newer of those shown, [2] the one being drawn, as seen from eye (w: when).
    struct Dome { SDL_GPUTexture *c = nullptr, *h = nullptr; float eye[4] = {0, 0, 0, 0}; } dome_[3];
    Uint32 domeSize_ = 0;
    int domeRow_ = 0;       // parts of [2] that are done
    bool domeOk_ = false, domeTwo_ = false;  // [1] can be shown, and [0]
    Params domeP_;          // what [2] is drawn with: one moment for all of its parts
    void domePart(const G &g, SDL_GPUCommandBuffer *cmd, Uint32 y0, Uint32 y1) {
        domeP_.map[0] = mapX_; domeP_.map[1] = mapZ_;  // the pattern map may have moved on meanwhile
        g.SDL_PushGPUFragmentUniformData(cmd, 0, &domeP_, sizeof domeP_);
        SDL_GPUTexture *t[2] = {dome_[2].c, dome_[2].h};
        const SDL_GPUTextureSamplerBinding b[4] = {{white_, smpNear_}, {white_, smpNear_}, {map_, smpLin_}, {noise_, smpWrap_}};
        const SDL_Rect part = {0, (int)y0, (int)domeSize_, (int)(y1 - y0)};
        pass(g, cmd, pDome_, t, 2, SDL_GPU_LOADOP_LOAD, b, 4, &part);
    }
    void domeStart(const Params &p) {
        domeP_ = p;
        domeP_.dome[1] = 3.2f / domeSize_;  // detail of a pixel or two would only glitter
        memcpy(dome_[2].eye, p.cam, sizeof dome_[2].eye);
        domeRow_ = 0;
    }
    // Once per frame: the next part of the picture being drawn. All of it at once at first, and after a jump in place or time.
    bool drawDome(const G &g, SDL_GPUDevice *dev, SDL_GPUCommandBuffer *cmd, const Params &p, int quality) {
        const Uint32 n = domeSize(quality);
        if (n != domeSize_) {
            for (Dome &d : dome_) {
                for (SDL_GPUTexture **t : {&d.c, &d.h}) { if (*t) g.SDL_ReleaseGPUTexture(dev, *t); *t = nullptr; }
                d.c = texture(g, dev, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, n, n);
                d.h = texture(g, dev, SDL_GPU_TEXTUREFORMAT_R16_FLOAT, n, n);
                if (!d.c || !d.h) return fail("no memory for its textures");
            }
            domeSize_ = n;
            domeOk_ = false;
        }
        const int parts = domeFrames(quality);
        if (!domeOk_ || domeFar(dome_[1].eye, p.cam)) {
            domeStart(p);
            domePart(g, cmd, 0, n);
            std::swap(dome_[1], dome_[2]);
            domeStart(p);
            domeOk_ = true;
            domeTwo_ = false;
            return true;
        }
        if (domeRow_ >= parts) {  // finished: the newer one becomes the older one
            std::swap(dome_[0], dome_[1]);
            std::swap(dome_[1], dome_[2]);
            domeStart(p);
            domeTwo_ = true;
        }
        domePart(g, cmd, n * domeRow_ / parts, n * (domeRow_ + 1) / parts);
        domeRow_++;
        return true;
    }

    static const Uint32 kMap = 2048;
    static constexpr float kMapHalf = 14000.0f;
    struct Low { SDL_GPUTexture *r = nullptr, *lum = nullptr, *l0 = nullptr, *l1 = nullptr; Uint32 fw = 0, fh = 0, ww = 0, wh = 0; } low_[2];
    int st_ = 0;  // 0 not started, 1 noise being made, 2 ready, -1 cannot
    std::thread work_;
    std::atomic<bool> noiseDone_{false};
    std::vector<unsigned char> noisePx_;
    SDL_GPUTextureFormat fmt_ = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUGraphicsPipeline *pMap_ = nullptr, *pDome_ = nullptr, *pSky_ = nullptr, *pWater_ = nullptr, *pMix_ = nullptr,
        *pLum_ = nullptr, *pLook_ = nullptr, *pLblur_ = nullptr, *pLmix_ = nullptr;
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
                     const SDL_GPUTextureSamplerBinding *b, Uint32 nb, const SDL_Rect *part = nullptr) {
        SDL_GPUColorTargetInfo ct[2];
        memset(ct, 0, sizeof ct);
        for (Uint32 i = 0; i < n; i++) { ct[i].texture = t[i]; ct[i].load_op = load; ct[i].store_op = SDL_GPU_STOREOP_STORE; }
        SDL_GPURenderPass *p = g.SDL_BeginGPURenderPass(cmd, ct, n, nullptr);
        if (!p) return;
        g.SDL_BindGPUGraphicsPipeline(p, pl);
        if (part) g.SDL_SetGPUScissor(p, part);
        if (nb) g.SDL_BindGPUFragmentSamplers(p, 0, b, nb);
        g.SDL_DrawGPUPrimitives(p, 3, 1, 0, 0);
        g.SDL_EndGPURenderPass(p);
    }
};

}  // namespace air
#pragma pop_macro("max")
#pragma pop_macro("min")
