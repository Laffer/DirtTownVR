// mirror_list.h - the game's list of vehicle mirrors to draw this frame. The game picks up to three mirrors in one function and
// then culls and draws the world once per list entry with the entry's view-projection. The mod adds one entry with the reverse
// camera, so the game itself picks everything that camera sees. The function also gets the list of the world's parts, which
// tells how the vehicle's rear section stands.
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>

namespace gamedata {

// What the function's code says about the game's structures (byte offsets).
struct MirrorCode {
    std::uint32_t function = 0;   // RVA of an instruction inside it (the first matched one)
    std::uint32_t allocate = 0;   // RVA: operator new
    std::uint32_t release = 0;    // RVA: operator delete
    std::uint32_t parts = 0, partCount = 0;               // in the world
    std::uint32_t owner = 0;                              // in the renderer: the player's machine (0 = none)
    std::uint32_t list = 0, count = 0, capacity = 0;      // in the renderer: the mirror list
    std::uint32_t edge = 0;                               // in the renderer: a mirror picture's size in pixels (float)
};

// Finds the function by its code; nothing unless there is exactly one match and every part of it is as expected (pure logic).
std::optional<MirrorCode> findMirrorCode(const unsigned char *code, std::size_t size, std::uint32_t codeRva);

constexpr std::size_t kPartBytes = 0x120;  // one part: three axes (4 floats each), position at 0x40 (doubles)
constexpr std::size_t kPartPosition = 0x40;
constexpr std::size_t kPartType = 0x6C;    // u32
constexpr std::size_t kPartModel = 0x78;   // u16
constexpr std::size_t kPartKind = 0x7C;    // u8
constexpr std::size_t kPartOwner = 0x98;   // u16
constexpr float kMinEdge = 16.0f;          // below this the game draws no mirrors (switched off)
constexpr std::size_t kMaxMirrors = 3;     // the game's own limit: its picture strip and its view arrays have room for three

struct MirrorScene {
    const unsigned char *parts = nullptr;
    std::size_t partCount = 0;
    const double *camera = nullptr;     // the game camera's world position
    std::uint32_t owner = 0;            // the player's machine
    std::size_t gameMirrors = 0;        // mirrors the game picked
    const float *gameViewProj = nullptr;  // the first one's view-projection, if any
};
struct ExtraMirror {
    float view[16], proj[16], viewProj[16], pos[3];  // camera relative, column-major
};

// Fills one 0x170-byte list entry for the extra view. Its "glass" is far away and has no size: no real mirror shows it.
void writeMirrorEntry(unsigned char *entry, const ExtraMirror &extra);
constexpr std::size_t kMirrorBytes = 0x170;

// Hooks the function. fill: game thread, once per rendered frame; returns true to add the view. placed: the entry's index in
// the list, or -1 when none was added. Logs what it found (setLogger); false = not hooked, nothing changes.
// seen: called first, with or without a vehicle or mirrors (owner, mirrors and view-projection not set).
bool hookMirrors(bool (*fill)(const MirrorScene &, ExtraMirror &), void (*placed)(int slot), void (*seen)(const MirrorScene &) = nullptr);

}  // namespace gamedata
