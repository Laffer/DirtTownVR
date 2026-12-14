// hooks/draw_submit.inl - SDL draw, uniform and submit hooks.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
static void SDLCALL H_SDL_BindGPUFragmentStorageBuffers(SDL_GPURenderPass *a, Uint32 b, SDL_GPUBuffer *const *c,
                                                        Uint32 d) {
    recArr(a, OP_SBUF_F, b, static_cast<const void *>(c), d, sizeof *c);
    g_real.SDL_BindGPUFragmentStorageBuffers(a, b, c, d);
}

static void noteDraw(SDL_GPURenderPass *a, const char *kind, Uint32 n) {
    if (!g_collect) {
        return;
    }
    Lock const l;
    auto const it = g_passByPtr.find(a);
    if (it != g_passByPtr.end()) {
        g_passes[it->second].draws++;
    }
    if (traceOn()) {
        tracef("  DRAW %s count=%u", kind, n);
    }
}

static void SDLCALL H_SDL_DrawGPUPrimitives(SDL_GPURenderPass *a, Uint32 b, Uint32 c, Uint32 d, Uint32 e) {
    if (g_fpSkip) {
        g_fpHidden++;
        if (g_skinPipe.size() < 64) {
            g_skinPipe.insert(g_lastPipe);
        }
        return;
    }
    waterDraw(a, c);
    noteDraw(a, "prim", b);
    if (g_dual) {
        Lock const l;
        if (RecPass *rp = recFor(a)) {
            RecOp &o = recOp(*rp, OP_DRAW);
            o.a = b;
            o.b = c;
            o.c = d;
            o.d = e;
        }
    }
    g_real.SDL_DrawGPUPrimitives(a, b, c, d, e);
}

static void SDLCALL H_SDL_DrawGPUIndexedPrimitives(SDL_GPURenderPass *a, Uint32 b, Uint32 c, Uint32 d, Sint32 e,
                                                   Uint32 f) {
    if (g_fpSkip) {
        g_fpHidden++;
        if (g_skinPipe.size() < 64) {
            g_skinPipe.insert(g_lastPipe);
        }
        return;
    }
    waterDraw(a, c);
    noteDraw(a, "indexed", b);
    if (a == g_uiPassPtr && g_hudN < 512) {
        g_hud[g_hudN++] = HudDraw{g_uiScis, b, c};
    }
    if (g_dual) {
        Lock const l;
        if (RecPass *rp = recFor(a)) {
            RecOp &o = recOp(*rp, OP_DRAWI);
            o.a = b;
            o.b = c;
            o.c = d;
            o.d = static_cast<uint32_t>(e);
            o.e = f;
        }
    }
    g_real.SDL_DrawGPUIndexedPrimitives(a, b, c, d, e, f);
}

static void SDLCALL H_SDL_DrawGPUPrimitivesIndirect(SDL_GPURenderPass *a, SDL_GPUBuffer *b, Uint32 c, Uint32 d) {
    if (g_fpSkip) {
        g_fpHidden++;
        if (g_skinPipe.size() < 64) {
            g_skinPipe.insert(g_lastPipe);
        }
        return;
    }
    noteDraw(a, "indirect", d);
    waterDraw(a, 0);
    if (g_dual) {
        Lock const l;
        if (RecPass *rp = recFor(a)) {
            RecOp &o = recOp(*rp, OP_DRAWIND);
            o.p = b;
            o.a = c;
            o.b = d;
        }
    }
    g_real.SDL_DrawGPUPrimitivesIndirect(a, b, c, d);
}

static void SDLCALL H_SDL_DrawGPUIndexedPrimitivesIndirect(SDL_GPURenderPass *a, SDL_GPUBuffer *b, Uint32 c, Uint32 d) {
    if (g_fpSkip) {
        g_fpHidden++;
        if (g_skinPipe.size() < 64) {
            g_skinPipe.insert(g_lastPipe);
        }
        return;
    }
    noteDraw(a, "indexed-indirect", d);
    waterDraw(a, 0);
    if (g_dual) {
        Lock const l;
        if (RecPass *rp = recFor(a)) {
            RecOp &o = recOp(*rp, OP_DRAWIIND);
            o.p = b;
            o.a = c;
            o.b = d;
        }
    }
    g_real.SDL_DrawGPUIndexedPrimitivesIndirect(a, b, c, d);
}

static void SDLCALL H_SDL_BlitGPUTexture(SDL_GPUCommandBuffer *a, const SDL_GPUBlitInfo *b) {
    if (g_stereo && b && g_eyeTex[0] && b->destination.texture == g_swapTex && g_eyeW == g_swapW && g_eyeH == g_swapH) {
        SDL_GPUBlitInfo bi = *b;
        bi.destination.texture = g_eyeTex[g_eye];  // the game's LDR->swapchain blit lands in this frame's eye image
        g_real.SDL_BlitGPUTexture(a, &bi);
        if (g_dual && g_eyeTex[1] && !g_replayOk && g_statPasses > 0) {  // right eye: same blit from the right-eye twin
            Lock const l;
            SDL_GPUBlitInfo b2 = *b;
            b2.source.texture = cloneOf(b->source.texture, false);
            b2.destination.texture = g_eyeTex[1];
            g_real.SDL_BlitGPUTexture(a, &b2);
            g_replayOk = true;
        }
        return;
    }
    g_real.SDL_BlitGPUTexture(a, b);
}

static void SDLCALL H_SDL_PushGPUVertexUniformData(SDL_GPUCommandBuffer *a, Uint32 b, const void *c, Uint32 d) {
    float buf[kCamMax / 4];
    const void *use = c;
    {
        Lock const l;
        if (c) {
            if (g_collect) {
                scanUniform("VERT", a, b, c, d);
            }
            if (g_dual) {
                recPush(a, 0, b, c, d);
            }
            if (b == 1 && d == 5120 && !g_flat) {
                fpOnSkinned(a);
            }
            use = maybePatch(a, c, d, buf, 0, b);
        }
    }
    g_real.SDL_PushGPUVertexUniformData(a, b, use, d);
}

static void SDLCALL H_SDL_PushGPUFragmentUniformData(SDL_GPUCommandBuffer *a, Uint32 b, const void *c, Uint32 d) {
    float buf[kCamMax / 4];
    const void *use = c;
    {
        Lock const l;
        if (c) {
            if (g_collect) {
                scanUniform("FRAG", a, b, c, d);
            }
            if (g_dual) {
                recPush(a, 1, b, c, d);
            }
            use = maybePatch(a, c, d, buf, 1, b);
        }
    }
    g_real.SDL_PushGPUFragmentUniformData(a, b, use, d);
}

static bool finishSubmit(SDL_GPUCommandBuffer *a) {
    Lock const l;
    auto const it = g_cmd.find(a);
    const bool swap = (it != g_cmd.end()) && it->second.acquiredSwap;
    if (it != g_cmd.end()) {
        g_cmd.erase(it);
    }
    return swap;
}

static bool SDLCALL H_SDL_SubmitGPUCommandBuffer(SDL_GPUCommandBuffer *a) {
    const bool swap = finishSubmit(a);
    if (swap) {
        compositeSBS(a);
    }
    const double t0 = qpcNow();
    bool const r = g_real.SDL_SubmitGPUCommandBuffer(a);
    g_tfSub += qpcToMs(qpcNow() - t0);
    if (swap) {
        onFrameSubmitted();
    }
    return r;
}

static SDL_GPUFence *SDLCALL H_SDL_SubmitGPUCommandBufferAndAcquireFence(SDL_GPUCommandBuffer *a) {
    const bool swap = finishSubmit(a);
    if (swap) {
        compositeSBS(a);
    }
    const double t0 = qpcNow();
    SDL_GPUFence *r = g_real.SDL_SubmitGPUCommandBufferAndAcquireFence(a);
    g_tfSub += qpcToMs(qpcNow() - t0);
    if (swap) {
        onFrameSubmitted();
    }
    return r;
}

static bool SDLCALL H_SDL_SetGPUSwapchainParameters(SDL_GPUDevice *a, SDL_Window *b, SDL_GPUSwapchainComposition c,
                                                    SDL_GPUPresentMode d) {
    g_gamePresent = static_cast<int>(d);
    if (g_flat) {
        return g_real.SDL_SetGPUSwapchainParameters(a, b, c, d);  // flat mode: as the game wants it
    }
    if (g_xrOk && g_forceImmediate && d != SDL_GPU_PRESENTMODE_IMMEDIATE &&
        g_real.SDL_WindowSupportsGPUPresentMode(a, b, SDL_GPU_PRESENTMODE_IMMEDIATE)) {
        logf("game set present mode %d -> forcing IMMEDIATE", static_cast<int>(d));
        d = SDL_GPU_PRESENTMODE_IMMEDIATE;
    }
    return g_real.SDL_SetGPUSwapchainParameters(a, b, c, d);
}

static bool SDLCALL H_SDL_GetWindowSizeInPixels(SDL_Window *a, int *w, int *h) {
    const bool r = g_real.SDL_GetWindowSizeInPixels(a, w, h);
    if (r && g_scaleApplied != 100) {
        if (w) {
            *w = static_cast<int>(scaledDim(static_cast<Uint32>(*w)));
        }
        if (h) {
            *h = static_cast<int>(scaledDim(static_cast<Uint32>(*h)));
        }
    }
    return r;
}

// v0.9.88 steady game clock. The game moves its vehicles by the time its last frame took, measured when its loop
// starts. That moment shifts by a few ms from frame to frame (waits for the GPU and the headset), while the headset
// shows the frames at a fixed rate, so a turning vehicle turned 0.6 deg in one frame and 1.1 deg in the next (the head,
// predicted by the headset, stays smooth). The game's SDL clock is shifted so that at each frame start it has moved on
// exactly as far as the headset's display time (one display period, two after a missed frame). It runs at real speed in
// between and never goes backwards.
static std::atomic<long long> g_clkOff{0};                                     // added to the real clock (ns)
static std::atomic<long long> g_clkLastNs{0}, g_clkLastPc{0}, g_clkLastMs{0};  // last values handed out (never go back)
static unsigned long long g_clkCalls[3] = {0, 0, 0};
// v0.9.92: the game reads SDL_GetPerformanceCounter once per frame (its frame timer), but late in the frame, after a
// varying amount of its own work (4..7 ms). With the clock running at real speed after the frame start, the time it
// measured still followed the real frame lengths (12.2 / 16.6 ms in a 6-frame cycle on a busy PC), so a turning
// excavator moved 0.8x then 1.2x per frame. The performance counter is now held at the frame start's value; it only
// runs on if no new frame comes within CLK_HOLD_NS (loading), so code that waits for time to pass cannot hang.
static std::atomic<long long> g_clkFrameNs{0};  // real SDL_GetTicksNS at the last frame start (0 = not holding)
static const long long CLK_HOLD_NS = 40000000LL;
// v0.9.94: the hold is off again. In the headset test (4 vehicles, 90 Hz) it made turning less even than with no steady
// clock at all (turn step jitter 15..26 % against 6..12 % off) and the steps followed the real frame length the wrong
// way round (correlation -0.64..-0.87): the game uses another clock as well, so holding only this one splits the two
// apart.
static const bool g_clkHold = false;
