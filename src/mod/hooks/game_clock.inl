// hooks/game_clock.inl - the steady game clock.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
static long long clkMono(std::atomic<long long> &last, long long v) {
    long long p = last.load(std::memory_order_relaxed);
    while (v > p && !last.compare_exchange_weak(p, v, std::memory_order_relaxed)) {
    }
    return v > p ? v : p;
}

static void clockFrame() {
    static long long lastPdt = 0;
    static long long anchor = 0;
    static int nResync = 0;
    static int nLog = 0;
    const long long now = static_cast<long long>(g_real.SDL_GetTicksNS());
    long long const off = g_clkOff.load();
    const long long pdt = g_xrFrameValid ? vrxr::displayTimeNs() : 0;
    if (!g_gameClock || pdt <= 0) {
        if (off != 0 && !g_gameClock) {
            logf("game clock: steady clock off");
        }
        // keep the clock continuous when switching off: fold the offset in slowly is not needed, the monotonic guard
        // holds it
        g_clkOff = 0;
        lastPdt = 0;
        anchor = 0;
        g_clkFrameNs = 0;
        return;
    }
    const long long cur = now + off;  // the game's clock now, if nothing changes
    long long want = lastPdt > 0 ? anchor + (pdt - lastPdt) : cur;
    const long long err = want - cur;
    if (lastPdt <= 0 || pdt - lastPdt <= 0 || pdt - lastPdt > 100000000LL || err > 30000000LL || err < -30000000LL) {
        if (lastPdt > 0 && nResync++ < 20) {
            logf("game clock: resynced (display step %.1f ms, clock off by %.1f ms)",
                 static_cast<double>(pdt - lastPdt) * 1e-6, static_cast<double>(err) * 1e-6);
        }
        want = cur;
    } else {
        want -= err / 50;  // keep the long-term rate equal to real time (2 % of the difference per frame)
    }
    anchor = want;
    lastPdt = pdt;
    g_clkOff = want - now;
    g_clkFrameNs = now;
    if ((g_frame % 1800) == 900 && nLog++ < 40) {
        logf(
            "game clock: steady, offset %.2f ms; the game read SDL_GetTicksNS %llu, SDL_GetTicks %llu, SDL_GetPerformanceCounter %llu times so far",
            static_cast<double>(want - now) * 1e-6, g_clkCalls[0], g_clkCalls[1], g_clkCalls[2]);
    }
}

static Uint64 SDLCALL H_SDL_GetTicksNS() {
    g_clkCalls[0]++;
    const long long v = static_cast<long long>(g_real.SDL_GetTicksNS()) + g_clkOff.load(std::memory_order_relaxed);
    return static_cast<Uint64>(clkMono(g_clkLastNs, v < 0 ? 0 : v));
}

static Uint64 SDLCALL H_SDL_GetTicks() {
    g_clkCalls[1]++;
    const long long v =
        (static_cast<long long>(g_real.SDL_GetTicksNS()) + g_clkOff.load(std::memory_order_relaxed)) / 1000000LL;
    return static_cast<Uint64>(clkMono(g_clkLastMs, v < 0 ? 0 : v));
}

static Uint64 SDLCALL H_SDL_GetPerformanceCounter() {
    g_clkCalls[2]++;
    static const long long freq = static_cast<long long>(g_real.SDL_GetPerformanceFrequency());
    long long off = g_clkOff.load(std::memory_order_relaxed);
    const long long fns = g_clkFrameNs.load(std::memory_order_relaxed);
    if (fns > 0 && g_clkHold) {  // held at the frame start: subtract the real time since then (up to CLK_HOLD_NS)
        const long long el = static_cast<long long>(g_real.SDL_GetTicksNS()) - fns;
        off -= el < 0 ? 0 : (el > CLK_HOLD_NS ? CLK_HOLD_NS : el);
    }
    const long long v =
        static_cast<long long>(g_real.SDL_GetPerformanceCounter()) +
        (freq > 0 ? static_cast<long long>(static_cast<double>(off) * static_cast<double>(freq) * 1e-9) : 0);
    return static_cast<Uint64>(clkMono(g_clkLastPc, v));
}
