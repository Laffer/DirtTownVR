// render/stereo_replay.inl - both eyes every frame: record and replay.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// Both eyes every frame: scene-sized render passes are recorded (all state-setting and draw calls, deep-copied, with
// the ORIGINAL uniform data) while the game renders the left eye normally. At the game's final swapchain blit the same
// passes are replayed with the right-eye camera patched in, and the result is blitted to the right eye texture.
// ---------------------------------------------------------------------------
enum : uint8_t {
    OP_PIPE,
    OP_VP,
    OP_SCISSOR,
    OP_BLEND,
    OP_STENCIL,
    OP_VBUF,
    OP_IBUF,
    OP_SAMP_V,
    OP_SAMP_F,
    OP_STEX_V,
    OP_STEX_F,
    OP_SBUF_V,
    OP_SBUF_F,
    OP_DRAW,
    OP_DRAWI,
    OP_DRAWIND,
    OP_DRAWIIND,
    OP_PUSH_V,
    OP_PUSH_F
};

struct RecOp {
    uint8_t op;
    uint32_t a, b, c, d, e;
    void *p;
    uint32_t off, n;
};

struct RecPass {
    SDL_GPUColorTargetInfo col[8]{};
    Uint32 ncol = 0;
    bool hasDepth = false;
    SDL_GPUDepthStencilTargetInfo ds{};
    std::vector<RecOp> ops;
    std::vector<unsigned char> arena;
};

static std::vector<RecPass> g_replay;
static std::unordered_map<void *, int> g_recByPass;
static void *g_recPassPtr = nullptr;
static int g_recIdx = -1;
static bool g_dual = false, g_replayOk = false;
static unsigned g_statPasses = 0, g_statOps = 0;
static std::unordered_map<SDL_GPUTexture *, SDL_GPUTextureCreateInfo> g_texCI;  // how each texture was created
static std::unordered_map<SDL_GPUTexture *, SDL_GPUTexture *> g_clone;          // render target -> right-eye twin
static unsigned g_cloneLogged = 0;

// Right-eye twin of a texture the scene passes render into (created on first use). Textures that are only read
// (shadow maps, probes, material textures) have no twin and are shared by both eyes.
static SDL_GPUTexture *cloneOf(SDL_GPUTexture *t, bool create) {
    if (!t) {
        return t;
    }
    auto const it = g_clone.find(t);
    if (it != g_clone.end()) {
        return it->second;
    }
    if (!create || !g_device) {
        return t;
    }
    auto const ci = g_texCI.find(t);
    if (ci == g_texCI.end()) {
        return t;
    }
    SDL_GPUTextureCreateInfo info = ci->second;
    info.props = 0;
    SDL_GPUTexture *c = g_real.SDL_CreateGPUTexture(g_device, &info);
    if (!c) {
        logf("right-eye twin: creating a %ux%u texture failed", info.width, info.height);
        return t;
    }
    g_clone[t] = c;
    if (g_cloneLogged++ < 40) {
        logf("right-eye twin of %p -> %p (%ux%u fmt=%d)", reinterpret_cast<void *>(t), reinterpret_cast<void *>(c),
             info.width, info.height, static_cast<int>(info.format));
    }
    return c;
}

static RecOp &recOp(RecPass &rp, uint8_t op) {
    rp.ops.emplace_back();
    RecOp &o = rp.ops.back();
    memset(&o, 0, sizeof o);
    o.op = op;
    return o;
}

static uint32_t arenaPut(RecPass &rp, const void *p, size_t n) {
    const uint32_t off = static_cast<uint32_t>(rp.arena.size());
    if (p && (n != 0u)) {
        rp.arena.insert(rp.arena.end(), static_cast<const unsigned char *>(p),
                        static_cast<const unsigned char *>(p) + n);
    }
    return off;
}

static RecPass *recFor(void *pass) {  // lock held
    if (pass == g_recPassPtr && g_recIdx >= 0 && g_recIdx < static_cast<int>(g_replay.size())) {
        return &g_replay[g_recIdx];
    }
    auto const it = g_recByPass.find(pass);
    if (it == g_recByPass.end() || it->second >= static_cast<int>(g_replay.size())) {
        return nullptr;
    }
    g_recPassPtr = pass;
    g_recIdx = it->second;
    return &g_replay[g_recIdx];
}

static void recArr(void *pass, uint8_t op, Uint32 first, const void *data, Uint32 n, size_t elem) {
    if (!g_dual || n > 16) {
        return;
    }
    Lock const l;
    RecPass *rp = recFor(pass);
    if (!rp) {
        return;
    }
    RecOp &o = recOp(*rp, op);
    o.a = first;
    o.n = n;
    o.off = arenaPut(*rp, data, n * elem);
}

static void recPush(void *cmd, int stage, Uint32 slot, const void *data, Uint32 len) {  // lock held
    if (slot >= 4 || len > 65536 || !data) {
        return;
    }
    CmdState &cs = g_cmd[cmd];
    cs.last[stage][slot].assign(static_cast<const unsigned char *>(data),
                                static_cast<const unsigned char *>(data) + len);
    if (cs.recIdx >= 0 && cs.recIdx < static_cast<int>(g_replay.size())) {
        RecPass &rp = g_replay[cs.recIdx];
        RecOp &o = recOp(rp, (stage != 0) ? OP_PUSH_F : OP_PUSH_V);
        o.a = slot;
        o.n = len;
        o.off = arenaPut(rp, data, len);
    }
}

static bool g_replayWater = false;  // the right-eye replay has a water pipeline bound

static void replayPush(SDL_GPUCommandBuffer *cmd, const RecPass &rp, const RecOp &o) {
    float buf[kCamMax / 4];
    const unsigned char *src = rp.arena.data() + o.off;
    const void *use = src;
    if (isCamLen(o.n) || o.n == 240 || (o.n == 80 && o.op == OP_PUSH_V)) {
        memcpy(buf, src, o.n);
        const bool ok = isCamLen(o.n) ? patchCameraBlockXR(buf, 1, !rp.hasDepth)
                                      : (o.n == 80 ? patchPartBlockXR(buf) : patchDrawBlockXR(buf));
        if (ok) {
            use = buf;
        }
        if (ok && isCamLen(o.n) && o.op == OP_PUSH_F && o.a == 0) {
            fragCamStore(1, buf, o.n);
            if (g_replayWater) {
                waterBlock(g_fragCam[1].data(), o.n / 4, 1, buf);
            }
        }
    }
    if (o.op == OP_PUSH_V) {
        g_real.SDL_PushGPUVertexUniformData(cmd, o.a, use, o.n);
    } else {
        g_real.SDL_PushGPUFragmentUniformData(cmd, o.a, use, o.n);
    }
}

// Replays one recorded pass for the right eye on the same command buffer, right after the original pass ended (so
// every buffer still holds what the pass used). Lock held.
static void replayOne(SDL_GPUCommandBuffer *cmd, RecPass &rp) {
    const float savedM[16] = {g_M[0], g_M[1], g_M[2],  g_M[3],  g_M[4],  g_M[5],  g_M[6],  g_M[7],
                              g_M[8], g_M[9], g_M[10], g_M[11], g_M[12], g_M[13], g_M[14], g_M[15]};
    float savedMnew[16];
    memcpy(savedMnew, g_Mnew, sizeof savedMnew);
    const bool savedHave = g_haveM;
    g_haveM = false;

    SDL_GPUColorTargetInfo ct[8];
    memcpy(ct, rp.col, sizeof ct);
    for (Uint32 i = 0; i < rp.ncol && i < 8; i++) {
        ct[i].cycle = false;
        ct[i].texture = cloneOf(ct[i].texture, true);
        if (ct[i].resolve_texture) {
            ct[i].resolve_texture = cloneOf(ct[i].resolve_texture, true);
        }
    }
    SDL_GPUDepthStencilTargetInfo ds = rp.ds;
    ds.cycle = false;
    if (rp.hasDepth) {
        ds.texture = cloneOf(ds.texture, true);
    }
    SDL_GPURenderPass *p = g_real.SDL_BeginGPURenderPass(cmd, ct, rp.ncol, rp.hasDepth ? &ds : nullptr);
    g_replayWater = false;
    const bool vrsOn = (p != nullptr) && rp.hasDepth && vrsActive() && (vrxr::vrsImage(1) != nullptr) &&
                       g_vrsSet(cmd, vrxr::vrsImage(1)) != 0;
    if (p) {
        for (const RecOp &o : rp.ops) {
            const unsigned char *d = rp.arena.data() + o.off;
            switch (o.op) {
                case OP_PIPE: {
                    g_real.SDL_BindGPUGraphicsPipeline(p, static_cast<SDL_GPUGraphicsPipeline *>(o.p));
                    const bool w = g_waterPipe.count(static_cast<SDL_GPUGraphicsPipeline *>(o.p)) != 0;
                    const std::vector<float> &fc = g_fragCam[1];
                    if (!fc.empty() && (w || g_replayWater)) {
                        float wb[kCamMax / 4];
                        if (w) {
                            waterBlock(fc.data(), fc.size(), 1, wb);
                        } else {
                            memcpy(wb, fc.data(), fc.size() * sizeof(float));
                        }
                        g_real.SDL_PushGPUFragmentUniformData(cmd, 0, wb,
                                                              static_cast<Uint32>(fc.size() * sizeof(float)));
                    }
                    g_replayWater = w;
                    break;
                }
                case OP_VP: {
                    SDL_GPUViewport v;
                    memcpy(&v, d, sizeof v);
                    g_real.SDL_SetGPUViewport(p, &v);
                    break;
                }
                case OP_SCISSOR: {
                    SDL_Rect r;
                    memcpy(&r, d, sizeof r);
                    g_real.SDL_SetGPUScissor(p, &r);
                    break;
                }
                case OP_BLEND: {
                    SDL_FColor c;
                    memcpy(&c, d, sizeof c);
                    g_real.SDL_SetGPUBlendConstants(p, c);
                    break;
                }
                case OP_STENCIL:
                    g_real.SDL_SetGPUStencilReference(p, static_cast<Uint8>(o.a));
                    break;
                case OP_VBUF: {
                    SDL_GPUBufferBinding v[16];
                    memcpy(static_cast<void *>(v), d, o.n * sizeof v[0]);
                    g_real.SDL_BindGPUVertexBuffers(p, o.a, v, o.n);
                    break;
                }
                case OP_IBUF: {
                    SDL_GPUBufferBinding v;
                    memcpy(&v, d, sizeof v);
                    g_real.SDL_BindGPUIndexBuffer(p, &v, static_cast<SDL_GPUIndexElementSize>(o.a));
                    break;
                }
                case OP_SAMP_V:
                case OP_SAMP_F: {
                    SDL_GPUTextureSamplerBinding v[16];
                    memcpy(static_cast<void *>(v), d, o.n * sizeof v[0]);
                    for (uint32_t i = 0; i < o.n; i++) {
                        v[i].texture = cloneOf(v[i].texture, false);
                    }
                    if (o.op == OP_SAMP_V) {
                        g_real.SDL_BindGPUVertexSamplers(p, o.a, v, o.n);
                    } else {
                        g_real.SDL_BindGPUFragmentSamplers(p, o.a, v, o.n);
                    }
                    break;
                }
                case OP_STEX_V:
                case OP_STEX_F: {
                    SDL_GPUTexture *v[16];
                    memcpy(static_cast<void *>(v), d, o.n * sizeof v[0]);
                    for (uint32_t i = 0; i < o.n; i++) {
                        v[i] = cloneOf(v[i], false);
                    }
                    if (o.op == OP_STEX_V) {
                        g_real.SDL_BindGPUVertexStorageTextures(p, o.a, v, o.n);
                    } else {
                        g_real.SDL_BindGPUFragmentStorageTextures(p, o.a, v, o.n);
                    }
                    break;
                }
                case OP_SBUF_V: {
                    SDL_GPUBuffer *v[16];
                    memcpy(static_cast<void *>(v), d, o.n * sizeof v[0]);
                    g_real.SDL_BindGPUVertexStorageBuffers(p, o.a, v, o.n);
                    break;
                }
                case OP_SBUF_F: {
                    SDL_GPUBuffer *v[16];
                    memcpy(static_cast<void *>(v), d, o.n * sizeof v[0]);
                    g_real.SDL_BindGPUFragmentStorageBuffers(p, o.a, v, o.n);
                    break;
                }
                case OP_DRAW:
                    g_real.SDL_DrawGPUPrimitives(p, o.a, o.b, o.c, o.d);
                    break;
                case OP_DRAWI:
                    g_real.SDL_DrawGPUIndexedPrimitives(p, o.a, o.b, o.c, static_cast<Sint32>(o.d), o.e);
                    break;
                case OP_DRAWIND:
                    g_real.SDL_DrawGPUPrimitivesIndirect(p, static_cast<SDL_GPUBuffer *>(o.p), o.a, o.b);
                    break;
                case OP_DRAWIIND:
                    g_real.SDL_DrawGPUIndexedPrimitivesIndirect(p, static_cast<SDL_GPUBuffer *>(o.p), o.a, o.b);
                    break;
                case OP_PUSH_V:
                case OP_PUSH_F:
                    replayPush(cmd, rp, o);
                    break;
                default:
                    break;
            }
        }
        g_real.SDL_EndGPURenderPass(p);
        if (vrsOn) {
            g_vrsSet(cmd, nullptr);
        }
        g_statPasses++;
        g_statOps += static_cast<unsigned>(rp.ops.size());
    }

    // Leave the command buffer's uniform state and our matrices exactly as the left eye's stream expects them.
    memcpy(g_M, savedM, sizeof g_M);
    memcpy(g_Mnew, savedMnew, sizeof g_Mnew);
    g_haveM = savedHave;
    g_replayWater = false;
    auto const cs = g_cmd.find(cmd);
    if (cs != g_cmd.end()) {
        cs->second.waterOn = false;  // slot data below is the plain block again
    }
    if (cs != g_cmd.end()) {
        for (int st = 0; st < 2; st++) {
            for (int sl = 0; sl < 4; sl++) {
                const std::vector<unsigned char> &last = cs->second.last[st][sl];
                if (last.empty()) {
                    continue;
                }
                float buf[kCamMax / 4];
                const void *use = last.data();
                if (isCamLen(static_cast<Uint32>(last.size())) || last.size() == 240 ||
                    (last.size() == 80 && st == 0)) {
                    memcpy(buf, last.data(), last.size());
                    const bool ok =
                        isCamLen(static_cast<Uint32>(last.size()))
                            ? patchCameraBlockXR(buf, 0, !rp.hasDepth)
                            : (last.size() == 80 ? patchPartBlockXR(buf) : (g_haveM && patchDrawBlockXR(buf)));
                    if (ok) {
                        use = buf;
                    }
                }
                if (use == buf && st == 1 && sl == 0 && isCamLen(static_cast<Uint32>(last.size()))) {
                    fragCamStore(0, buf, static_cast<Uint32>(last.size()));
                }
                if (st == 0) {
                    g_real.SDL_PushGPUVertexUniformData(cmd, sl, use, static_cast<Uint32>(last.size()));
                } else {
                    g_real.SDL_PushGPUFragmentUniformData(cmd, sl, use, static_cast<Uint32>(last.size()));
                }
            }
        }
    }
    memcpy(g_M, savedM, sizeof g_M);
    memcpy(g_Mnew, savedMnew, sizeof g_Mnew);
    g_haveM = savedHave;
    std::vector<unsigned char>().swap(rp.arena);
    std::vector<RecOp>().swap(rp.ops);
}

// A 5120-byte vertex uniform in slot 1 is a skeleton (bone palette): the draw that follows is a skinned character.
// Called with the lock held. Finds the player's character (skinned draw nearest to where the chase camera looks, then
// tracked in world space) and hides it in the colour passes.
static void fpOnSkinned(SDL_GPUCommandBuffer *cmd) {
    auto const it = g_cmd.find(cmd);
    if (it == g_cmd.end() || it->second.curPass < 0 || it->second.curPass >= static_cast<int>(g_passes.size())) {
        return;
    }
    const PassRec &pass = g_passes[it->second.curPass];
    if (pass.ncolor == 0 || !pass.hasDepth || !passIsSceneSized(pass)) {
        return;
    }
    const float *r = g_fpLast240;
    const float c[3] = {r[0], r[1] + 1.0f,
                        r[2]};  // roughly chest height above the model origin: this is where a level camera looks
    float along = 0;
    for (int j = 0; j < 3; j++) {
        along += c[j] * g_fpFw[j];
    }
    float lat2 = 0;
    for (int j = 0; j < 3; j++) {
        const float d = c[j] - along * g_fpFw[j];
        lat2 += d * d;
    }
    const float lat = std::sqrt(lat2);
    float score = 1e9f;
    bool hide = false;
    if (g_fpHave) {
        float d2 = 0;
        for (int j = 0; j < 3; j++) {
            const float d = r[j] - (g_fpWorld[j] - g_fpCam[j]);
            d2 += d * d;
        }
        if (d2 < 1.0f) {
            score = std::sqrt(d2);
            hide = true;
        }
    }
    if (!hide && !(g_inVeh && g_vehCount > 0) && along > 1.0f && along < 12.0f && lat < 3.0f) {
        score = (lat < 1.3f ? 0.5f : 3.0f) + lat + 0.1f * along;
        hide = true;
    }  // fallback: any skinned draw ahead
    if (score < g_fpCandScore) {
        g_fpCandScore = score;
        g_fpCandOk = true;
        g_fpCandAlong = along;
        g_fpCandLat = lat;
        for (int j = 0; j < 3; j++) {
            g_fpCand[j] = r[j] + g_fpCam[j];  // world coordinates
        }
    }
    g_fpCandN++;
    if (hide && g_fpAct) {
        g_fpSkip = true;
    }
}

// Once per frame: adopt last frame's best skinned candidate as the character position.
static void fpCommit() {
    if (g_fpCandOk) {
        for (int j = 0; j < 3; j++) {
            g_fpWorld[j] = g_fpCand[j];
        }
        g_fpHave = true;
        g_fpSeen = true;
        g_fpLost = 0;
        g_fpMiss = 0;
    } else {
        if (g_fpMiss < 100000) {
            g_fpMiss++;
        }
        if (g_fpHave && ++g_fpLost > 60) {
            g_fpHave = false;
        }
    }
    if (g_fpOn && (g_frame % 120) == 0) {
        logf("  fp detect: have=%d world=(%.2f %.2f %.2f) along=%.2f lat=%.2f skinned draws seen=%u",
             static_cast<int>(g_fpHave), g_fpWorld[0], g_fpWorld[1], g_fpWorld[2], g_fpCandAlong, g_fpCandLat,
             g_fpCandN);
    }
    g_fpCandOk = false;
    g_fpCandScore = 1e9f;
    g_fpCandN = 0;
}

static const void *maybePatch(SDL_GPUCommandBuffer *cmd, const void *data, Uint32 len, float *buf, int stage,
                              Uint32 slot = 99) {
    if (observeOnly()) {  // flat edition / flat mode: read the camera, part and draw blocks as in VR (vehicle, cab
                          // parts), hand the game its own data
        if (!data || (stage != 0 && !isCamLen(len))) {
            return data;
        }
        if (!isCamLen(len) && len != 240 && len != 80) {
            return data;
        }
        auto const it = g_cmd.find(cmd);
        if (it == g_cmd.end() || it->second.curPass < 0 || it->second.curPass >= static_cast<int>(g_passes.size())) {
            return data;
        }
        const PassRec &pass = g_passes[it->second.curPass];
        if (!passIsSceneSized(pass)) {
            return data;
        }
        memcpy(buf, data, len);
        if (len == 240) {
            if (pass.hasDepth) {
                labSample(buf);
            }
            if (slot == 0) {
                g_fpSkip = false;
                g_fpLast240[0] = buf[28];
                g_fpLast240[1] = buf[29];
                g_fpLast240[2] = buf[30];
            }
        } else if (len == 80) {
            patchPartBlockXR(buf);
        } else {  // no head coupling on the monitor: read the camera as the game turned it (VR flat mode keeps its
                  // coupling state for the way back)
            const float ia[2] = {g_cplIa[0], g_cplIa[1]};
            g_cplIa[0] = g_cplIa[1] = 0.0f;
            camLenSeen(buf, len);
            patchCameraBlockXR(buf, 0, !pass.hasDepth);
            g_cplIa[0] = ia[0];
            g_cplIa[1] = ia[1];
        }
        return data;
    }
    if (!g_stereo || !data || !g_eyeTex[0] || (!isCamLen(len) && len != 240 && !(len == 80 && stage == 0))) {
        return data;
    }
    auto const it = g_cmd.find(cmd);
    if (it == g_cmd.end() || it->second.curPass < 0 || it->second.curPass >= static_cast<int>(g_passes.size())) {
        return data;
    }
    const PassRec &pass = g_passes[it->second.curPass];
    if (!passIsSceneSized(pass)) {
        return data;
    }
    memcpy(buf, data, len);
    if (len == 240 && stage == 0 && g_xrOk && g_xrFrameValid && g_eye == 0 && pass.hasDepth) {
        labSample(buf);
    }
    if (len == 240 && stage == 0 &&
        slot == 0) {  // remember the model origin; a skinned draw announces itself with a bone palette push next
        g_fpSkip = false;
        g_fpLast240[0] = buf[28];
        g_fpLast240[1] = buf[29];
        g_fpLast240[2] = buf[30];
    }
    if (len == 80) {  // part block (full game)
        if (!((g_xrOk && g_xrFrameValid) && patchPartBlockXR(buf))) {
            return data;
        }
        return buf;
    }
    if (isCamLen(len)) {
        camLenSeen(buf, len);
        const bool ok = (g_xrOk && g_xrFrameValid) ? patchCameraBlockXR(buf, g_eye, !pass.hasDepth)
                                                   : patchCameraBlock(buf, g_eye, !pass.hasDepth);
        if (!ok) {
            return data;
        }
        g_patchedThisFrame++;
        g_patchedTotal++;
        if (stage == 1 && slot == 0 && g_xrOk && g_xrFrameValid) {
            fragCamStore(g_eye, buf, len);
            if (it->second.waterOn) {
                waterBlock(g_fragCam[g_eye & 1].data(), len / 4, g_eye, buf);
            }
        }
        return buf;
    }
    if (!((g_xrOk && g_xrFrameValid) ? patchDrawBlockXR(buf) : patchDrawBlock(buf))) {
        g_fail240[stage]++;
        if (traceOn() && g_failDumps < 12) {  // show what the blocks that do NOT look like M*Model contain
            g_failDumps++;
            tracef("  UNPATCHED 240-byte block (%s, pass %d, scene-sized pass):", (stage != 0) ? "FRAG" : "VERT",
                   pass.index);
            dumpRaw(data, len);
        }
        return data;
    }
    g_ok240[stage]++;
    g_patchedDrawsThisFrame++;
    return buf;
}

static Uint32 scaledDim(Uint32 v) {
    if (g_scaleApplied == 100 || v == 0) {
        return v;
    }
    Uint32 r = static_cast<Uint32>(std::lround(static_cast<double>(v) * static_cast<double>(g_scaleApplied) / 100.0));
    r &= ~1u;
    return r < 64 ? 64 : r;
}

static void compositeSBS(SDL_GPUCommandBuffer *cmd) {
    if (!g_stereo || !g_eyeTex[0] || !g_eyeTex[1] || !g_swapTex || g_eyeW != g_swapW || g_eyeH != g_swapH) {
        return;
    }
    const int mode = (g_xrOk && g_xrFrameValid) ? g_mirror : 2;
    if (mode == 0) {
        return;
    }
    if (mode == 1) {  // cheap desktop mirror: just the eye that was rendered this frame
        SDL_GPUBlitInfo bi;
        memset(&bi, 0, sizeof bi);
        bi.source.texture = g_eyeTex[g_eye];
        bi.source.w = g_swapW;
        bi.source.h = g_swapH;
        bi.destination.texture = static_cast<SDL_GPUTexture *>(g_swapTex);
        bi.destination.w = (g_realSwapW != 0u) ? g_realSwapW : g_swapW;
        bi.destination.h = (g_realSwapH != 0u) ? g_realSwapH : g_swapH;
        bi.load_op = SDL_GPU_LOADOP_DONT_CARE;
        bi.flip_mode = SDL_FLIP_NONE;
        bi.filter = SDL_GPU_FILTER_LINEAR;
        g_real.SDL_BlitGPUTexture(cmd, &bi);
        return;
    }
    for (int e = 0; e < 2; e++) {
        SDL_GPUBlitInfo bi;
        memset(&bi, 0, sizeof bi);
        bi.source.texture = g_eyeTex[e];
        bi.source.w = g_swapW;
        bi.source.h = g_swapH;
        bi.destination.texture = static_cast<SDL_GPUTexture *>(g_swapTex);
        const Uint32 dw = g_realSwapW ? g_realSwapW : g_swapW;
        const Uint32 dh = g_realSwapH ? g_realSwapH : g_swapH;
        bi.destination.x = e * (dw / 2);
        bi.destination.w = dw / 2;
        bi.destination.h = dh;
        bi.load_op = (e == 0) ? SDL_GPU_LOADOP_DONT_CARE : SDL_GPU_LOADOP_LOAD;
        bi.flip_mode = SDL_FLIP_NONE;
        bi.filter = SDL_GPU_FILTER_LINEAR;
        g_real.SDL_BlitGPUTexture(cmd, &bi);
    }
}

static bool keyEdge(int vk, bool &state) {
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool edge = down && !state;
    state = down;
    return edge;
}

static ULONGLONG g_krNext[256];
static bool g_krDown[256];

static bool keyRep(int vk) {  // true on press, then auto-repeat while held
    const bool d = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const ULONGLONG now = GetTickCount64();
    if (!d) {
        g_krDown[vk & 255] = false;
        return false;
    }
    if (!g_krDown[vk & 255]) {
        g_krDown[vk & 255] = true;
        g_krNext[vk & 255] = now + 350;
        return true;
    }
    if (now >= g_krNext[vk & 255]) {
        g_krNext[vk & 255] = now + 70;
        return true;
    }
    return false;
}
