// tree_check <game folder>\shaders <camera block .bin>: draws the same trees with the game's vertex shaders and with those of shaders/tree.hlsl and
// compares everything they give. Without sway: the same. With it: the tree and its shadow move together, and felled trees lie still.
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "../src/tree.h"
#include "tree_check0_dxil.h"
#include "tree_check1_dxil.h"
#include "tree_check2_dxil.h"
static SDL_GPUDevice *dev;
static const Uint32 N = 512, INST = 40, TRI = 400;
typedef std::vector<float> Img;  // 4 pictures of N x N x 4 floats
static float rnd() { static unsigned s = 12345; s = s * 1664525u + 1013904223u; return (s >> 8) / 16777216.0f; }
static std::vector<unsigned char> file(const std::string &p) {
    std::vector<unsigned char> b;
    if (FILE *f = fopen(p.c_str(), "rb")) { fseek(f, 0, SEEK_END); b.resize(ftell(f)); fseek(f, 0, SEEK_SET); if (fread(b.data(), 1, b.size(), f) != b.size()) b.clear(); fclose(f); }
    return b;
}
static SDL_GPUBuffer *buffer(const void *d, Uint32 n, SDL_GPUBufferUsageFlags u) {
    SDL_GPUBufferCreateInfo bi{u, n}; SDL_GPUBuffer *b = SDL_CreateGPUBuffer(dev, &bi);
    SDL_GPUTransferBufferCreateInfo ti{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, n}; SDL_GPUTransferBuffer *t = SDL_CreateGPUTransferBuffer(dev, &ti);
    memcpy(SDL_MapGPUTransferBuffer(dev, t, false), d, n); SDL_UnmapGPUTransferBuffer(dev, t);
    SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(dev); SDL_GPUCopyPass *p = SDL_BeginGPUCopyPass(c);
    SDL_GPUTransferBufferLocation a{t, 0}; SDL_GPUBufferRegion r{b, 0, n}; SDL_UploadToGPUBuffer(p, &a, &r, false);
    SDL_EndGPUCopyPass(p); SDL_SubmitGPUCommandBuffer(c); return b;
}
static SDL_GPUBuffer *g_vb, *g_ib;
static SDL_GPUTexture *g_t[4], *g_z;
static SDL_GPUGraphicsPipeline *pipe(const void *code, size_t n, const char *entry, const unsigned char *fs, size_t fn, const char *fe) {
    SDL_GPUShaderCreateInfo v{}; v.code = (const Uint8 *)code; v.code_size = n; v.entrypoint = entry; v.format = SDL_GPU_SHADERFORMAT_DXIL; v.stage = SDL_GPU_SHADERSTAGE_VERTEX; v.num_storage_buffers = 1; v.num_uniform_buffers = 2;
    SDL_GPUShaderCreateInfo f{}; f.code = fs; f.code_size = fn; f.entrypoint = fe; f.format = SDL_GPU_SHADERFORMAT_DXIL; f.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    SDL_GPUGraphicsPipelineCreateInfo p{}; p.vertex_shader = SDL_CreateGPUShader(dev, &v); p.fragment_shader = SDL_CreateGPUShader(dev, &f);
    static const SDL_GPUVertexBufferDescription vb{0, 52, SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
    static const SDL_GPUVertexAttribute at[4] = {{0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 0}, {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 12}, {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, 24}, {3, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 40}};
    p.vertex_input_state = {&vb, 1, at, 4};
    SDL_GPUColorTargetDescription ct[4]{}; for (auto &c : ct) c.format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT;
    p.target_info.color_target_descriptions = ct; p.target_info.num_color_targets = 4; p.target_info.has_depth_stencil_target = true; p.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    p.depth_stencil_state.enable_depth_test = p.depth_stencil_state.enable_depth_write = true; p.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_GREATER;
    SDL_GPUGraphicsPipeline *r = p.vertex_shader && p.fragment_shader ? SDL_CreateGPUGraphicsPipeline(dev, &p) : nullptr;
    if (!r) { printf("no pipeline for %s: %s\n", entry, SDL_GetError()); exit(2); }
    return r;
}
static Img draw(SDL_GPUGraphicsPipeline *pl, const float *cam, Uint32 tinted, Uint32 first = 0, Uint32 count = INST) {
    SDL_GPUCommandBuffer *c = SDL_AcquireGPUCommandBuffer(dev);
    const Uint32 d[4] = {first, tinted, 0, 0};
    SDL_PushGPUVertexUniformData(c, 0, cam, 2128); SDL_PushGPUVertexUniformData(c, 1, d, sizeof d);
    SDL_GPUColorTargetInfo ct[4]{}; for (int i = 0; i < 4; i++) { ct[i].texture = g_t[i]; ct[i].load_op = SDL_GPU_LOADOP_CLEAR; ct[i].store_op = SDL_GPU_STOREOP_STORE; }
    SDL_GPUDepthStencilTargetInfo z{}; z.texture = g_z; z.load_op = SDL_GPU_LOADOP_CLEAR; z.clear_depth = 0;
    SDL_GPURenderPass *p = SDL_BeginGPURenderPass(c, ct, 4, &z);
    SDL_BindGPUGraphicsPipeline(p, pl);
    const SDL_GPUBufferBinding b{g_vb, 0}; SDL_BindGPUVertexBuffers(p, 0, &b, 1); SDL_BindGPUVertexStorageBuffers(p, 0, &g_ib, 1);
    SDL_DrawGPUPrimitives(p, TRI * 3, count, 0, 0); SDL_EndGPURenderPass(p);
    const Uint32 one = N * N * 16; SDL_GPUTransferBufferCreateInfo ti{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, one * 4}; SDL_GPUTransferBuffer *t = SDL_CreateGPUTransferBuffer(dev, &ti);
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(c);
    for (int i = 0; i < 4; i++) { SDL_GPUTextureRegion r{}; r.texture = g_t[i]; r.w = r.h = N; r.d = 1; SDL_GPUTextureTransferInfo o{t, one * i, N, N}; SDL_DownloadFromGPUTexture(cp, &r, &o); }
    SDL_EndGPUCopyPass(cp);
    SDL_GPUFence *f = SDL_SubmitGPUCommandBufferAndAcquireFence(c); SDL_WaitForGPUFences(dev, true, &f, 1); SDL_ReleaseGPUFence(dev, f);
    Img o(N * N * 16); memcpy(o.data(), SDL_MapGPUTransferBuffer(dev, t, false), one * 4); SDL_ReleaseGPUTransferBuffer(dev, t); return o;
}
// share of pixels that differ, and the largest difference among the others' (edges may fall on another triangle by rounding)
static double compare(const char *what, const Img &a, const Img &b, float tol, bool sayAll = true) {
    size_t drawn = 0, off = 0; float worst = 0;
    for (size_t i = 0; i < (size_t)N * N; i++) {
        bool any = false, bad = false; float w = 0;
        for (int t = 0; t < 4; t++) for (int k = 0; k < 4; k++) { const float x = a[(t * N * N + i) * 4 + k], y = b[(t * N * N + i) * 4 + k]; if (x != 0 || y != 0) any = true; const float d = std::fabs(x - y) / std::max(1.0f, std::fabs(x)); w = std::max(w, d); if (!(d <= tol)) bad = true; }
        drawn += any; off += bad; if (!bad) worst = std::max(worst, w);
    }
    const double s = drawn ? 100.0 * off / drawn : 100.0;
    if (sayAll) printf("%-34s %7zu pixels drawn, %.3f %% differ, largest difference of the rest %.2g\n", what, drawn, s, worst);
    return s;
}
int main(int argc, char **argv) {
    if (argc < 3) return 1;
    SDL_Init(SDL_INIT_VIDEO); dev = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_DXIL, false, "direct3d12"); if (!dev) { printf("no device: %s\n", SDL_GetError()); return 2; }
    auto gs = file(std::string(argv[1]) + "/tree_vs.dxil"), gw = file(std::string(argv[1]) + "/tree_shadow_vs.dxil"), cb = file(argv[2]);
    if (gs.empty() || gw.empty() || cb.size() != 2128) { printf("files missing\n"); return 1; }
    printf("the game's are the ones known: %s\n", tree::replacement(gs.data(), gs.size()).code && tree::replacement(gw.data(), gw.size()).code ? "yes" : "NO");
    float cam[532]; memcpy(cam, cb.data(), 2128);
    std::vector<float> v; auto V3 = [&](float x, float y, float z) { v.push_back(x); v.push_back(y); v.push_back(z); };
    for (Uint32 i = 0; i < TRI; i++) {  // a crown of loose triangles over the foot, 0 to 9 m up
        const float y = 9 * rnd(), x = 3 * (rnd() - 0.5f), z = 3 * (rnd() - 0.5f);
        for (int k = 0; k < 3; k++) { V3(x + rnd(), y + rnd(), z + rnd()); V3(rnd() - 0.5f, rnd() - 0.5f, rnd() - 0.5f); V3(rnd(), rnd(), rnd()); v.push_back(1); V3(rnd(), rnd(), rnd()); }
    }
    std::vector<float> in;
    for (Uint32 i = 0; i < INST; i++) {
        const bool fallen = i >= INST - 8; const float a = 6.28f * rnd(), s = 0.6f + rnd(), sy = 0.6f + rnd(), ca = std::cos(a), sa = std::sin(a);
        const float x = 40 * (rnd() - 0.5f), z = 40 * (rnd() - 0.5f), y = 2 * (rnd() - 0.5f) - 2;
        if (fallen) in.insert(in.end(), {ca * s, 0, sa * s, 0, sa * sy, 0.1f * sy, -ca * sy, 0, 0, s, 0, 0, x, y, z, 1});
        else in.insert(in.end(), {ca * s, 0, sa * s, 0, 0, sy, 0, 0, -sa * s, 0, ca * s, 0, x, y, z, 1});
        in.insert(in.end(), {rnd(), rnd(), rnd(), (float)(i % 7), rnd(), rnd(), rnd() * 0.3f, i % 3 == 0 ? -1.0f : i % 3 == 1 ? 0.0f : 1.0f, rnd(), 0, 0, 0});
    }
    g_vb = buffer(v.data(), (Uint32)v.size() * 4, SDL_GPU_BUFFERUSAGE_VERTEX); g_ib = buffer(in.data(), (Uint32)in.size() * 4, SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
    SDL_GPUTextureCreateInfo ti{}; ti.width = ti.height = N; ti.layer_count_or_depth = ti.num_levels = 1; ti.format = SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT; ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    for (auto &t : g_t) t = SDL_CreateGPUTexture(dev, &ti);
    ti.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT; ti.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET; g_z = SDL_CreateGPUTexture(dev, &ti);
    // a camera of our own, 45 m off, looking along -z (reversed depth); the light's matrix the same, so that both can be compared
    memset(cam, 0, 64); cam[0] = 1.6f; cam[5] = 1.6f; cam[11] = -1; cam[14] = 0.1f; cam[12] = 0; cam[13] = -4; cam[15] = 45; cam[10] = 0;
    memcpy(cam + 32, cam, 64);
    #define P(c, e, f, fe) pipe(c, sizeof c, e, f, sizeof f, fe)
    SDL_GPUGraphicsPipeline *a0 = pipe(gs.data(), gs.size(), "tree_vs", g_check0, sizeof g_check0, "fs_check0"), *a1 = pipe(gs.data(), gs.size(), "tree_vs", g_check1, sizeof g_check1, "fs_check1"), *a2 = pipe(gw.data(), gw.size(), "tree_shadow_vs", g_check2, sizeof g_check2, "fs_check2");
    SDL_GPUGraphicsPipeline *b0 = P(g_tree_vs, "vs_tree", g_check0, "fs_check0"), *b1 = P(g_tree_vs, "vs_tree", g_check1, "fs_check1"), *b2 = P(g_tree_shadow_vs, "vs_tree_shadow", g_check2, "fs_check2"), *b3 = P(g_tree_vs, "vs_tree", g_check2, "fs_check2");
    bool ok = true;
    cam[tree::kSway] = 0;
    for (Uint32 t = 0; t < 2; t++) {
        ok &= compare(t ? "still, tinted: place, normal, colour" : "still: place, normal, colour", draw(a0, cam, t), draw(b0, cam, t), 1e-4f) < 0.1;
        ok &= compare(t ? "still, tinted: the rest" : "still: the rest", draw(a1, cam, t), draw(b1, cam, t), 1e-4f) < 0.1;
    }
    ok &= compare("still: shadow", draw(a2, cam, 0), draw(b2, cam, 0), 1e-5f) < 0.1;
    cam[tree::kSway] = 1; cam[70] = 100.0f;
    ok &= compare("swaying: tree against its shadow", draw(b3, cam, 0), draw(b2, cam, 0), 1e-5f) < 0.1;
    ok &= compare("swaying: felled ones lie still", draw(a0, cam, 0, INST - 8, 8), draw(b0, cam, 0, INST - 8, 8), 1e-4f) < 0.1;
    const double m = compare("swaying: standing ones move", draw(a0, cam, 0, 0, INST - 8), draw(b0, cam, 0, 0, INST - 8), 1e-3f); ok &= m > 20;
    for (const char *n : {"tree_fs", "tree_fade_fs"}) {  // and it fits the game's own pixel shaders
        auto fs = file(std::string(argv[1]) + "/" + n + ".dxil");
        SDL_GPUShaderCreateInfo vi{}; vi.code = g_tree_vs; vi.code_size = sizeof g_tree_vs; vi.entrypoint = "vs_tree"; vi.format = SDL_GPU_SHADERFORMAT_DXIL; vi.stage = SDL_GPU_SHADERSTAGE_VERTEX; vi.num_storage_buffers = 1; vi.num_uniform_buffers = 2;
        SDL_GPUShaderCreateInfo fi{}; fi.code = fs.data(); fi.code_size = fs.size(); fi.entrypoint = n; fi.format = SDL_GPU_SHADERFORMAT_DXIL; fi.stage = SDL_GPU_SHADERSTAGE_FRAGMENT; fi.num_samplers = 1; fi.num_storage_buffers = 0; fi.num_uniform_buffers = 3;
        SDL_GPUGraphicsPipelineCreateInfo p{}; p.vertex_shader = SDL_CreateGPUShader(dev, &vi); p.fragment_shader = fs.empty() ? nullptr : SDL_CreateGPUShader(dev, &fi);
        static const SDL_GPUVertexBufferDescription vb{0, 52, SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
        static const SDL_GPUVertexAttribute at[4] = {{0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 0}, {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 12}, {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, 24}, {3, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, 40}};
        p.vertex_input_state = {&vb, 1, at, 4};
        SDL_GPUColorTargetDescription ct[2]{}; ct[0].format = ct[1].format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
        p.target_info.color_target_descriptions = ct; p.target_info.num_color_targets = 2;
        const bool fits = p.vertex_shader && p.fragment_shader && SDL_CreateGPUGraphicsPipeline(dev, &p);
        printf("fits the game's %s: %s\n", n, fits ? "yes" : SDL_GetError()); ok &= fits;
    }
    printf("%s\n", ok ? "ALL RIGHT" : "NOT RIGHT");
    return ok ? 0 : 3;
}
