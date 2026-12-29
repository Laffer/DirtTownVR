// Trees that sway in the wind (v1.1.8-test11). The game's trees stand still: their vertex shaders know no time. shaders/tree.hlsl has both once
// more with sway, and they take the place of the game's only when those are exactly the ones they were written after; after a game update that
// changes them the game's own are used, and its trees stand still again.
#pragma once
#include <cstddef>
#include <cstdint>
#include "tree_vs_dxil.h"
#include "tree_shadow_vs_dxil.h"
namespace tree {
static const int kSway = 62 * 4 + 1;  // float of the camera block no shader of the game reads
inline uint64_t hash(const void *p, size_t n) {  // FNV-1a
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ ((const unsigned char *)p)[i]) * 0x100000001b3ull;
    return h;
}
struct Code { const unsigned char *code; size_t size; const char *name; };
// ours for the game's vertex shader, or code == nullptr
inline Code replacement(const void *code, size_t n) {
    if (n == 12632 && hash(code, n) == 0x9db441566575e757ull) return {g_tree_vs, sizeof g_tree_vs, "tree_vs"};
    if (n == 9124 && hash(code, n) == 0xacd616d1ddb8214full) return {g_tree_shadow_vs, sizeof g_tree_shadow_vs, "tree_shadow_vs"};
    return {nullptr, 0, nullptr};
}
}  // namespace tree
