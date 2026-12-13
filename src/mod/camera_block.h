// camera_block.h - recognising the game's scene-constants block (the camera) among its uniform pushes.
//
// The block is 1744 bytes in the demo and 2128 in the full game (v0.1.0). The fields the mod uses sit at the same
// place in both (the full game appended data):
//   f[0..15]   M, the view-projection matrix; f[3], f[7], f[11] (its w row) are the camera forward direction and
//              f[5] is the projection's vertical scale, 1 / tan(fovY / 2)
//   f[48..59]  the world-to-view rotation, stored as three columns of four floats (the 4th is 0):
//              right = (f[48], f[52], f[56]), up = (f[49], f[53], f[57]), back = (f[50], f[54], f[58]); forward = -back
//   f[63]      1
//   f[64..66]  the camera position in the world
#pragma once
#include <cstdint>
#include <cmath>
#include "mathutil.h"

namespace dtvr {

constexpr uint32_t kCamMax = 2128;

inline bool isCamLen(uint32_t n) {
    return n == 1744 || n == 2128;
}

inline bool isCameraBlock(const float *f) {
    if (!nearf(f[63], 1.0f, 1e-3f) || std::fabs(f[51]) > 1e-3f || std::fabs(f[55]) > 1e-3f ||
        std::fabs(f[59]) > 1e-3f) {
        return false;
    }
    for (std::size_t c = 0; c < 3; c++) {
        const float *v = f + 48 + 4 * c;
        if (std::fabs(std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) - 1.0f) > 0.02f) {
            return false;
        }
    }
    // M's w row must equal the camera forward direction (= -row 2 of the view rotation)
    return nearf(f[3], -f[50], 2e-3f) && nearf(f[7], -f[54], 2e-3f) && nearf(f[11], -f[58], 2e-3f);
}

}  // namespace dtvr
