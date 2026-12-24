// mirror_list.cpp - the hook on the game's mirror selection.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <MinHook.h>
#include <cinttypes>
#include <cstring>
#include "gamedata_internal.h"
#include "mirror_list.h"

namespace gamedata {
namespace {

// select(renderer, world, view-projection of the scene, camera position)
using Select = void (*)(unsigned char *, unsigned char *, const float *, const double *);
using Allocate = void *(*)(std::size_t);
using Release = void (*)(void *);

struct MirrorHook {
    MirrorCode code;
    Select original = nullptr;
    Allocate allocate = nullptr;
    Release release = nullptr;
    bool (*fill)(const MirrorScene &, ExtraMirror &) = nullptr;
    void (*placed)(int) = nullptr;
    void (*seen)(const MirrorScene &) = nullptr;
};
MirrorHook g_hook;

template <typename T>
T &field(unsigned char *base, std::uint32_t offset) {
    return *reinterpret_cast<T *>(base + offset);
}

void selectMirrors(unsigned char *renderer, unsigned char *world, const float *viewProj, const double *camera) {
    g_hook.original(renderer, world, viewProj, camera);
    const MirrorCode &code = g_hook.code;
    auto *&list = field<unsigned char *>(renderer, code.list);
    auto &count = field<std::size_t>(renderer, code.count);
    auto &capacity = field<std::size_t>(renderer, code.capacity);
    MirrorScene scene;
    scene.parts = field<unsigned char *>(world, code.parts);
    scene.partCount = field<std::size_t>(world, code.partCount);
    scene.camera = camera;
    if (g_hook.seen != nullptr) {
        g_hook.seen(scene);
    }
    const bool drawn = field<float>(renderer, code.edge) >= kMinEdge && field<std::uint32_t>(renderer, code.owner) != 0;
    if (!drawn || count > kMaxMirrors) {  // mirrors switched off, no vehicle, or not what we know: hands off
        g_hook.placed(-1);
        return;
    }
    scene.owner = field<std::uint32_t>(renderer, code.owner);
    scene.gameMirrors = count;
    scene.gameViewProj = count > 0 ? reinterpret_cast<const float *>(list + 0xD0) : nullptr;
    ExtraMirror extra;
    if (!g_hook.fill(scene, extra) || count >= kMaxMirrors) {
        g_hook.placed(-1);
        return;
    }
    if (count >= capacity) {  // grow the list the way the game does, with its own allocator
        auto *grown = static_cast<unsigned char *>(g_hook.allocate(kMaxMirrors * kMirrorBytes));
        if (count > 0) {
            std::memcpy(grown, list, count * kMirrorBytes);
        }
        unsigned char *const old = list;
        list = grown;
        capacity = kMaxMirrors;
        g_hook.release(old);
    }
    writeMirrorEntry(list + count * kMirrorBytes, extra);
    count += 1;
    g_hook.placed(static_cast<int>(count) - 1);
}

}  // namespace

bool hookMirrors(bool (*fill)(const MirrorScene &, ExtraMirror &), void (*placed)(int), void (*seen)(const MirrorScene &)) {
    auto *image = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
    if (image == nullptr || g_hook.original != nullptr) {
        return g_hook.original != nullptr;
    }
    std::optional<MirrorCode> code;
    for (const Section &section : imageSections(image)) {
        if (section.code && !code) {
            code = findMirrorCode(image + section.begin, section.size, section.begin);
        }
    }
    DWORD64 base = 0;
    const RUNTIME_FUNCTION *entry = code ? RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(image + code->function), &base, nullptr) : nullptr;
    constexpr unsigned char kStart[] = {0x41, 0x57, 0x41, 0x56};  // push r15; push r14: a whole function, not a part of one
    if (entry == nullptr || std::memcmp(image + entry->BeginAddress, kStart, sizeof kStart) != 0) {
        logLine("game data: mirror selection not found (a game update?); the reverse camera shows only what the mirrors see");
        return false;
    }
    unsigned char *const target = image + entry->BeginAddress;
    g_hook.code = *code;
    g_hook.allocate = reinterpret_cast<Allocate>(image + code->allocate);
    g_hook.release = reinterpret_cast<Release>(image + code->release);
    g_hook.fill = fill;
    g_hook.placed = placed;
    g_hook.seen = seen;
    const MH_STATUS initialised = MH_Initialize();
    MH_STATUS status = initialised == MH_ERROR_ALREADY_INITIALIZED ? MH_OK : initialised;
    void *original = nullptr;
    if (status == MH_OK) {
        status = MH_CreateHook(target, reinterpret_cast<void *>(&selectMirrors), &original);
    }
    if (status == MH_OK) {
        g_hook.original = reinterpret_cast<Select>(original);
        status = MH_EnableHook(target);
    }
    if (status != MH_OK) {
        g_hook.original = nullptr;
        logLine("game data: mirror selection not hooked: %s", MH_StatusToString(status));
        return false;
    }
    logLine("game data: mirror selection at game+0x%" PRIx32 " hooked: the reverse camera can be one of the game's views",
            static_cast<std::uint32_t>(entry->BeginAddress));
    return true;
}

}  // namespace gamedata
