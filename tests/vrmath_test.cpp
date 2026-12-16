// Mirror shear and dynamic render scale.
#include <algorithm>
#include <cmath>
#include "dynres.h"
#include "mirror_math.h"
#include "test.h"

namespace {
using V = double[3];

// The game's mirror camera, built independently of mirror_math.h: where X shows up on the mirror plane (coordinates along two
// axes of the plane), seen from the reflected eye E' = c - k (c - 2 (c.n) n), all relative to `eye`.
void reference(const V &c, const V &n, const V &r, const V &u, double k, const V &eye, const V &X, double (&out)[2]) {
    double ce[3], E[3];
    for (int i = 0; i < 3; i++) ce[i] = c[i] - eye[i];
    const double d = mirrors::dot3(ce, n);
    for (int i = 0; i < 3; i++) E[i] = eye[i] + ce[i] - k * (ce[i] - 2 * d * n[i]);
    double ec = 0, xc = 0;
    for (int i = 0; i < 3; i++) { ec += (c[i] - E[i]) * n[i]; xc += (X[i] - E[i]) * n[i]; }
    out[0] = out[1] = 0;
    for (int i = 0; i < 3; i++) {
        const double p = E[i] + (X[i] - E[i]) * ec / xc - c[i];
        out[0] += p * r[i];
        out[1] += p * u[i];
    }
}

// A real mirror from a frame of the game (Dirt Town, cab mirror, mirror_wide 3): view-projection, its inverse's source, centre, normal.
const float kVp[16] = {-0.78919f, 0.27414f, 0.0014032f, -0.94177f, 1.0257f, 2.9801f, -0.000221f, 0.14832f,
                       -5.60502f, 0.49019f, 0.00045f, -0.30177f, 5.74174f, 0.07972f, 0.37029f, 1.47976f};
const float kCentre[3] = {0.86477f, -0.24733f, 0.85737f}, kNormal[3] = {-0.94177f, 0.14832f, -0.30177f};

void ndc(const float *m, const V &X, double (&out)[2]) {
    double c[4];
    for (int r = 0; r < 4; r++) c[r] = m[r] * X[0] + m[4 + r] * X[1] + m[8 + r] * X[2] + m[12 + r];
    out[0] = c[0] / c[3];
    out[1] = c[1] / c[3];
}
}  // namespace

TEST(mirror_shear_matches_the_reflected_eye) {
    const V c = {0.86, -0.25, 0.86}, n = {-0.6, 0.0, -0.8}, r = {0.8, 0.0, -0.6}, u = {0.0, 1.0, 0.0}, zero = {0, 0, 0};
    const V heads[] = {{0.1, 0.05, -0.08}, {-0.3, 0.2, 0.15}, {0.0, -0.1, 0.4}};
    const V points[] = {{-3, 0.5, -9}, {-20, 2, -4}, {-60, -3, -80}};
    for (double k : {1.0, 1.0 / 3.0})
        for (const V &o : heads) {
            const mirrors::Shear s = mirrors::shearFor(n, mirrors::dot3(c, n), o);
            CHECK(s.valid);
            for (const V &X : points) {
                const double h = X[0] * n[0] + X[1] * n[1] + X[2] * n[2] - s.d;
                const double SX[3] = {X[0] + s.q[0] * h, X[1] + s.q[1] * h, X[2] + s.q[2] * h};
                double want[2], got[2];
                reference(c, n, r, u, k, o, X, want);
                reference(c, n, r, u, k, zero, SX, got);
                CHECK(std::fabs(want[0] - got[0]) < 1e-9 && std::fabs(want[1] - got[1]) < 1e-9);
            }
        }
}

TEST(mirror_shear_on_a_real_game_matrix) {
    const double k = mirrors::widthFactor(kVp, kCentre, kNormal);
    CHECK(std::fabs(k - 1.0 / 3.0) < 1e-3);
    const V n = {kNormal[0], kNormal[1], kNormal[2]}, o = {0.12, 0.05, -0.1}, c = {kCentre[0], kCentre[1], kCentre[2]};
    const mirrors::Shear s = mirrors::shearFor(n, -kVp[15] / (1.0 + k), o);
    CHECK(s.valid);
    float m2[16];
    mirrors::viewProj(kVp, s, m2);
    double a[2], b[2];
    ndc(kVp, c, a);
    ndc(m2, c, b);
    CHECK(std::fabs(a[0] - b[0]) < 2e-3 && std::fabs(a[1] - b[1]) < 2e-3);  // a point on the glass stays
    const V far = {-30, 2, -12};
    ndc(kVp, far, a);
    ndc(m2, far, b);
    CHECK(std::fabs(a[0] - b[0]) > 0.02);  // the scene behind it moves
}

TEST(mirror_inverse_fits_the_changed_matrix) {
    // an affine "view-projection" with a known inverse is enough: the identity
    const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const V n = {-0.6, 0.0, -0.8}, o = {0.2, -0.1, 0.1};
    const mirrors::Shear s = mirrors::shearFor(n, -1.1, o);
    float m[16], inv[16];
    mirrors::viewProj(id, s, m);
    mirrors::invViewProj(id, s, inv);
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) {
            double v = 0;
            for (int j = 0; j < 4; j++) v += (double)inv[4 * j + r] * m[4 * c + j];
            CHECK(std::fabs(v - (r == c ? 1.0 : 0.0)) < 1e-5);
        }
}

TEST(mirror_no_head_offset_changes_nothing_and_bad_ones_are_refused) {
    const V n = {-0.6, 0.0, -0.8}, zero = {0, 0, 0}, behind = {-0.0 + 0.72, 0.0, 0.96}, farOff = {3.0, 0.0, -3.0};
    float m[16];
    mirrors::viewProj(kVp, mirrors::shearFor(n, -1.1, zero), m);
    for (int i = 0; i < 16; i++) CHECK(std::fabs(m[i] - kVp[i]) < 1e-6f);
    CHECK(!mirrors::shearFor(n, -1.1, behind).valid);
    CHECK(!mirrors::shearFor(n, -1.1, farOff).valid);
}

TEST(dynres_half_rate_is_not_the_headset_rate) {
    dynres::Refresh a;
    CHECK(std::fabs(a.update(11.1) - 11.1) < 1e-9);
    CHECK(std::fabs(a.update(22.2) - 11.1) < 1e-9);
    CHECK(std::fabs(a.update(33.3) - 11.1) < 1e-9);
    CHECK(std::fabs(a.update(13.9) - 13.9) < 1e-9);  // the user chose 72 Hz
    dynres::Refresh b;
    CHECK(std::fabs(b.update(22.2) - 11.1) < 1e-9);  // started slow
}

TEST(dynres_goes_down_at_half_rate_and_back_up) {
    dynres::Scaler s;
    int scale = 150;
    // a machine that holds 90 fps up to 110 %, else the runtime halves the rate; no spare time is ever reported
    for (int t = 0; t < 60; t++) scale = s.step(scale <= 110 ? 90 : 45, 11.1, 0.0, scale, 50, 150);
    CHECK(scale <= 110 && scale >= 100);
    int changes = 0, last = scale;
    for (int t = 0; t < 1800; t++) {
        scale = s.step(scale <= 110 ? 90 : 45, 11.1, 0.0, scale, 50, 150);
        if (scale != last) { changes++; last = scale; }
    }
    CHECK(scale >= 95 && scale <= 115);
    CHECK(changes < 40);  // half an hour: failed tries get rarer
    for (int t = 0; t < 1800; t++) scale = s.step(90, 11.1, 0.0, scale, 50, 150);
    CHECK(scale == 150);  // an easy scene: back to the full setting
    CHECK(s.step(90, 11.1, 0.0, 150, 50, 120) == 120);  // the setting was lowered
}
