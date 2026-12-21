// mirror_code.cpp - finding the mirror selection by its code, and writing a list entry (pure logic, unit tested).
#include "mirror_list.h"
#include <cstring>
#include <initializer_list>
#include <vector>

namespace gamedata {
namespace {

constexpr int kAny = -1;
using Pattern = std::vector<int>;

bool matches(const unsigned char *at, const Pattern &pattern) {
    for (std::size_t i = 0; i < pattern.size(); i++) {
        if (pattern[i] != kAny && at[i] != pattern[i]) {
            return false;
        }
    }
    return true;
}

std::uint32_t u32(const unsigned char *at) {
    std::uint32_t value = 0;
    std::memcpy(&value, at, sizeof value);
    return value;
}

// The only match in [from, to), or nothing.
std::optional<std::size_t> only(const unsigned char *code, std::size_t from, std::size_t to, const Pattern &pattern) {
    std::optional<std::size_t> found;
    for (std::size_t i = from; i + pattern.size() <= to; i++) {
        if (code[i] == pattern[0] && matches(code + i, pattern)) {
            if (found) {
                return std::nullopt;
            }
            found = i;
        }
    }
    return found;
}

const int X = kAny;

// mov rbx,[rdx+parts]; mov rdx,[rdx+count]; r15 = rbx + rdx*0x120; ...
const Pattern kWorld = {0x48, 0x8B, 0x9A, X, X, X, X, 0x48, 0x8B, 0x92, X, X, X, X, 0x4C, 0x8D, 0x3C, 0xD2, 0x49, 0xC1, 0xE7, 0x05,
                        0x49, 0x01, 0xDF};
// the loop: part.owner (0x98) == renderer.owner, part.type (0x6C) == 3, part.kind (0x7C) == 0x0B, part.model (0x78)
const Pattern kLoop = {0x8B, 0x87, X, X, X, X, 0x0F, 0xB7, 0x93, 0x98, 0, 0, 0, 0x39, 0xC2, 0x75, X, 0x83, 0x7B, 0x6C, 0x03, 0x75, X,
                       0x80, 0x7B, 0x7C, 0x0B, 0x75, X, 0x0F, 0xB7, 0x43, 0x78};
const Pattern kNextPart = {0x48, 0x81, 0xC3, 0x20, 0x01, 0, 0};  // add rbx, 0x120
// cmp rdx,[rdi+capacity]; je grow; vmovdqu; imul rax,rdx,0x170; add rax,[rdi+list]
const Pattern kAppend = {0x48, 0x3B, 0x97, X, X, X, X, 0x0F, 0x84, X, X, X, X, 0xC5, 0xFE, 0x6F, 0x84, 0x24, X, X, X, X,
                         0x48, 0x69, 0xC2, 0x70, 0x01, 0, 0, 0x48, 0x03, 0x87, X, X, X, X};
const Pattern kCount = {0x48, 0x89, 0x97, X, X, X, X, 0x48, 0x39, 0xDD, 0x74, X, 0x48, 0x83, 0xFB, 0x03};  // count = rdx; at most 3
const Pattern kAllocate = {0x49, 0x69, 0xCD, 0x70, 0x01, 0, 0, 0xC5, 0xF8, 0x77, 0xE8, X, X, X, X, 0x4C, 0x8B, 0xB7, X, X, X, X};
const Pattern kRelease = {0x4C, 0x89, 0xF1, 0xE8, X, X, X, X, 0x48, 0x8B, 0x97, X, X, X, X};
const Pattern kEdge = {0xC5, 0xF8, 0x2F, 0x81, X, X, X, X};  // vcomiss xmm0,[rcx+edge]: too small, no mirrors; before the rest
const Pattern kPosition = {0xC5, 0xFD, 0x58, 0x43, 0x40};  // vaddpd ymm0,ymm0,[rbx+0x40]: the part's position

}  // namespace

std::optional<MirrorCode> findMirrorCode(const unsigned char *code, std::size_t size, std::uint32_t codeRva) {
    const std::optional<std::size_t> world = only(code, 0, size, kWorld);
    if (!world) {
        return std::nullopt;
    }
    const std::size_t from = *world, to = from + 0x1000 < size ? from + 0x1000 : size;
    const auto loop = only(code, from, to, kLoop), next = only(code, from, to, kNextPart), append = only(code, from, to, kAppend);
    const auto count = only(code, from, to, kCount), allocate = only(code, from, to, kAllocate);
    const auto release = only(code, from, to, kRelease), position = only(code, from, to, kPosition);
    const auto edge = only(code, from > 0x400 ? from - 0x400 : 0, from, kEdge);
    if (!edge || !loop || !next || !append || !count || !allocate || !release || !position) {
        return std::nullopt;
    }
    const auto target = [&](std::size_t call) {  // E8 rel32 at `call`
        return static_cast<std::uint32_t>(codeRva + call + 5 + u32(code + call + 1));
    };
    MirrorCode m;
    m.function = codeRva + static_cast<std::uint32_t>(from);
    m.parts = u32(code + from + 3);
    m.partCount = u32(code + from + 10);
    m.owner = u32(code + *loop + 2);
    m.edge = u32(code + *edge + 4);
    m.capacity = u32(code + *append + 3);
    m.list = u32(code + *append + 32);
    m.count = u32(code + *count + 3);
    m.allocate = target(*allocate + 10);
    m.release = target(*release + 3);
    const bool consistent = u32(code + *allocate + 18) == m.list && u32(code + *release + 11) == m.count &&
                            m.count == m.list + 8 && m.capacity == m.list + 16 && m.partCount == m.parts + 8;
    return consistent ? std::optional<MirrorCode>(m) : std::nullopt;
}

void writeMirrorEntry(unsigned char *entry, const ExtraMirror &extra) {
    std::memset(entry, 0, kMirrorBytes);
    const float glass[18] = {1e6f, 1e6f, 1e6f, 1.0f,   // centre: a thousand kilometres away
                             0.0f, 0.5f, 0.0f, 0.0f,   // normal: not of length 1, so the mod's own mirror code skips it too
                             1.0f, 0.0f, 0.0f, 0.0f,   0.0f, 0.0f, 1.0f, 0.0f,
                             0.01f, 0.01f};            // half width and height
    std::memcpy(entry, glass, sizeof glass);
    std::memcpy(entry + 0x50, extra.view, 64);
    std::memcpy(entry + 0x90, extra.proj, 64);
    std::memcpy(entry + 0xD0, extra.viewProj, 64);
    const float eye[4] = {extra.pos[0], extra.pos[1], extra.pos[2], 1.0f};
    std::memcpy(entry + 0x110, eye, sizeof eye);
}

}  // namespace gamedata
