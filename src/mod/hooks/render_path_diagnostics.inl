// hooks/render_path_diagnostics.inl - which rendering path the game uses.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// Diagnostics: which rendering path does the game actually use?
// ---------------------------------------------------------------------------
static std::unordered_set<std::string> g_glNames;
static unsigned long long g_glSwaps = 0, g_rendererPresents = 0;

static void logWindow(const char *how, SDL_Window *w) {
    if (!w) {
        logf("%s -> NULL window", how);
        return;
    }
    const Uint64 f = g_real.SDL_GetWindowFlags ? g_real.SDL_GetWindowFlags(w) : 0;
    logf("%s -> window %p flags=0x%llx%s%s%s%s%s", how, reinterpret_cast<void *>(w), static_cast<unsigned long long>(f),
         ((f & SDL_WINDOW_OPENGL) != 0u) ? " OPENGL" : "", ((f & SDL_WINDOW_VULKAN) != 0u) ? " VULKAN" : "",
         ((f & SDL_WINDOW_FULLSCREEN) != 0u) ? " FULLSCREEN" : "",
         ((f & SDL_WINDOW_RESIZABLE) != 0u) ? " RESIZABLE" : "",
         ((f & SDL_WINDOW_HIGH_PIXEL_DENSITY) != 0u) ? " HIDPI" : "");
}

static SDL_Window *SDLCALL H_SDL_CreateWindow(const char *a, int b, int c, SDL_WindowFlags d) {
    SDL_Window *w = g_real.SDL_CreateWindow(a, b, c, d);
    Lock const l;
    logf("SDL_CreateWindow(\"%s\", %d x %d, flags=0x%llx)", a ? a : "", b, c, static_cast<unsigned long long>(d));
    logWindow("  result", w);
    return w;
}

static SDL_Window *SDLCALL H_SDL_CreateWindowWithProperties(SDL_PropertiesID a) {
    SDL_Window *w = g_real.SDL_CreateWindowWithProperties(a);
    Lock const l;
    logf("SDL_CreateWindowWithProperties");
    logWindow("  result", w);
    return w;
}

static bool SDLCALL H_SDL_GL_SetAttribute(SDL_GLAttr a, int b) {
    {
        Lock const l;
        logf("SDL_GL_SetAttribute(attr=%d, value=%d)", static_cast<int>(a), b);
    }
    return g_real.SDL_GL_SetAttribute(a, b);
}

static SDL_GLContext SDLCALL H_SDL_GL_CreateContext(SDL_Window *a) {
    SDL_GLContext c = g_real.SDL_GL_CreateContext(a);
    Lock const l;
    logf("SDL_GL_CreateContext -> %p  (GAME USES OPENGL)", reinterpret_cast<void *>(c));
    return c;
}

static SDL_FunctionPointer SDLCALL H_SDL_GL_GetProcAddress(const char *a) {
    SDL_FunctionPointer r = g_real.SDL_GL_GetProcAddress(a);
    Lock const l;
    if (a && g_glNames.size() < 1500 && g_glNames.insert(a).second) {
        logf("GL proc: %s%s", a, r ? "" : "  (NOT FOUND)");
    }
    return r;
}

static bool SDLCALL H_SDL_GL_SwapWindow(SDL_Window *a) {
    bool const r = g_real.SDL_GL_SwapWindow(a);
    Lock const l;
    g_glSwaps++;
    if (g_glSwaps <= 3 || g_glSwaps % 1800 == 0) {
        logf("SDL_GL_SwapWindow #%llu", g_glSwaps);
    }
    return r;
}

static SDL_Renderer *SDLCALL H_SDL_CreateRenderer(SDL_Window *a, const char *b) {
    SDL_Renderer *r = g_real.SDL_CreateRenderer(a, b);
    Lock const l;
    logf("SDL_CreateRenderer(name=%s) -> %p backend=%s  (GAME USES SDL_Renderer)", b ? b : "(auto)",
         reinterpret_cast<void *>(r), (r && g_real.SDL_GetRendererName) ? g_real.SDL_GetRendererName(r) : "?");
    return r;
}

static SDL_Renderer *SDLCALL H_SDL_CreateRendererWithProperties(SDL_PropertiesID a) {
    SDL_Renderer *r = g_real.SDL_CreateRendererWithProperties(a);
    Lock const l;
    logf("SDL_CreateRendererWithProperties -> %p backend=%s  (GAME USES SDL_Renderer)", reinterpret_cast<void *>(r),
         (r && g_real.SDL_GetRendererName) ? g_real.SDL_GetRendererName(r) : "?");
    return r;
}

static bool SDLCALL H_SDL_RenderPresent(SDL_Renderer *a) {
    bool const r = g_real.SDL_RenderPresent(a);
    Lock const l;
    g_rendererPresents++;
    if (g_rendererPresents <= 3 || g_rendererPresents % 1800 == 0) {
        logf("SDL_RenderPresent #%llu", g_rendererPresents);
    }
    return r;
}

static bool SDLCALL H_SDL_Vulkan_CreateSurface(SDL_Window *a, VkInstance b, const struct VkAllocationCallbacks *c,
                                               VkSurfaceKHR *d) {
    bool const r = g_real.SDL_Vulkan_CreateSurface(a, b, c, d);
    Lock const l;
    logf("SDL_Vulkan_CreateSurface -> %d  (game owns a raw Vulkan instance)", static_cast<int>(r));
    return r;
}
