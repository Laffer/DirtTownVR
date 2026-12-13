// projection.h - the frustum each eye is rendered with, from the field of view the headset runtime reports.
// Tangents are of the half angles: left and down are negative.
#pragma once
#include <cmath>

namespace dtvr {

struct EyeFrustum {
    float tanH, tanV;      // symmetric frustum used for rendering (the larger side of each axis)
    float tL, tR, tU, tD;  // the headset's own (asymmetric) frustum, used when "match headset projection" is on
};

// Builds both frustums from the runtime's tangents, with fallbacks for unusable values.
inline EyeFrustum eyeFrustum(float tanL, float tanR, float tanU, float tanD) {
    EyeFrustum f{};
    f.tanH = std::fmax(std::fabs(tanL), std::fabs(tanR));
    f.tanV = std::fmax(std::fabs(tanU), std::fabs(tanD));
    if (!(f.tanH > 0.1f)) {
        f.tanH = 1.0f;
    }
    if (!(f.tanV > 0.1f)) {
        f.tanV = 1.0f;
    }
    f.tL = tanL;
    f.tR = tanR;
    f.tU = tanU;
    f.tD = tanD;
    if (!(f.tR - f.tL > 0.2f) || !(f.tU - f.tD > 0.2f)) {  // unusable values: fall back to the symmetric frustum
        f.tL = -f.tanH;
        f.tR = f.tanH;
        f.tU = f.tanV;
        f.tD = -f.tanV;
    }
    return f;
}

// Projection scale (a horizontal, c vertical) and centre shift (sx, sy) for the eye's frustum: symmetric, or the
// headset's own when matchFov is set.
inline void projectionParams(const EyeFrustum &e, bool matchFov, float &a, float &c, float &sx, float &sy) {
    a = 1.0f / e.tanH;
    c = 1.0f / e.tanV;
    sx = sy = 0.0f;
    if (matchFov) {
        a = 2.0f / (e.tR - e.tL);
        c = 2.0f / (e.tU - e.tD);
        sx = -(e.tR + e.tL) / (e.tR - e.tL);
        sy = -(e.tU + e.tD) / (e.tU - e.tD);
    }
}

}  // namespace dtvr
