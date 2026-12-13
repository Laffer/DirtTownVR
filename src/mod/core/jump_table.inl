// core/jump_table.inl - the SDL function table: the real functions in g_real.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// Jump table layout, generated from SDL's own X-macro list (same as SDL_dynapi.c)
// ---------------------------------------------------------------------------
extern "C" {
// NOLINTNEXTLINE(bugprone-macro-parentheses): rc is a type
#define SDL_DYNAPI_PROC(rc, fn, params, args, ret) typedef rc (SDLCALL *PFN_##fn) params;
#include "SDL_dynapi_procs.h"
#undef SDL_DYNAPI_PROC

typedef struct {
#define SDL_DYNAPI_PROC(rc, fn, params, args, ret) PFN_##fn fn;
#include "SDL_dynapi_procs.h"
#undef SDL_DYNAPI_PROC
} JumpTable;
}

#define VR_VERSION "v1.0"
#define VR_VERSION_W L"" VR_VERSION  // follows VR_VERSION (was a separate string that stopped at v0.9.49)
// Marker the launcher reads from vrprobe.dll to show which version is installed.
extern "C" {
__declspec(dllexport) extern const char vrprobe_version_tag[];
const char vrprobe_version_tag[] = "VRPROBE_VERSION=" VR_VERSION;
}

static JumpTable g_real;  // real SDL implementations (from SDL3_real.dll)

