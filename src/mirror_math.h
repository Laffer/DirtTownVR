// mirror_math.h - the vehicle mirrors seen from the real head position (pure, unit tested).
// The game renders each mirror as a planar reflection of its own camera's position: the mirror camera sits at
//   E' = c - k * (c - 2 (c.n) n)     c = mirror centre, n = its normal towards the viewer, all relative to the game camera,
// k = 1 / "mirror_wide" (1 = a flat mirror, smaller = a wider view), looking along n with the mirror as its window. The mirror
// glass is then drawn by projecting its surface points with the same view-projection. Head movement is not in the game camera,
// so the picture stood still. For an eye at offset o from the game camera, the picture the mirror should show is the one the
// game's mirror camera would take of a sheared scene:
//   S(X) = X + q * ((X - c).n),   q = (o - 2 (o.n) n) / D,   D = -(c - o).n  (the eye's distance from the mirror plane)
// Points on the mirror stay where they are, so the window, the near plane and the game's projection all still fit, and k drops
// out. Matrices are column-major, as the game uploads them.
#pragma once
#include <cmath>

namespace mirrors {

struct Shear {
    bool valid = false;
    double q[3] = {0, 0, 0}, n[3] = {0, 0, 0};
    double d = 0;  // c.n
};

constexpr double kMinEyeDistance = 0.10;  // m from the mirror plane
constexpr double kMaxOffset = 2.5;        // m: the head in a vehicle, not a first-person view far from the chase camera

inline double dot3(const double (&a)[3], const double (&b)[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

inline Shear shearFor(const double (&n)[3], double d, const double (&o)[3]) {
    Shear s;
    const double on = dot3(o, n), dist = -(d - on);
    if (!(dist > kMinEyeDistance) || !(dot3(o, o) < kMaxOffset * kMaxOffset)) return s;
    for (int i = 0; i < 3; i++) { s.q[i] = (o[i] - 2.0 * on * n[i]) / dist; s.n[i] = n[i]; }
    s.d = d;
    s.valid = 1.0 + dot3(s.q, s.n) > 0.05;
    return s;
}

// M' = M * S
inline void viewProj(const float *m, const Shear &s, float *out) {
    for (int r = 0; r < 4; r++) {
        const double mq = m[r] * s.q[0] + m[4 + r] * s.q[1] + m[8 + r] * s.q[2];
        for (int c = 0; c < 3; c++) out[4 * c + r] = (float)(m[4 * c + r] + mq * s.n[c]);
        out[12 + r] = (float)(m[12 + r] - mq * s.d);
    }
}

// (M')^-1 = S^-1 * M^-1, from the game's own inverse
inline void invViewProj(const float *inv, const Shear &s, float *out) {
    const double k = 1.0 / (1.0 + dot3(s.q, s.n));
    for (int c = 0; c < 4; c++) {
        const double h = inv[4 * c] * s.n[0] + inv[4 * c + 1] * s.n[1] + inv[4 * c + 2] * s.n[2] - inv[4 * c + 3] * s.d;
        for (int r = 0; r < 3; r++) out[4 * c + r] = (float)(inv[4 * c + r] - s.q[r] * h * k);
        out[4 * c + 3] = inv[4 * c + 3];
    }
}

// The mirror's k from its own data (the glass block has centre and normal): w of the view-projection is X.n - (1 + k) c.n
inline double widthFactor(const float *m, const float *centre, const float *normal) {
    const double d = (double)centre[0] * normal[0] + (double)centre[1] * normal[1] + (double)centre[2] * normal[2];
    return d < -1e-3 ? -m[15] / d - 1.0 : -1.0;
}

}  // namespace mirrors
