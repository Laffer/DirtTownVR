#include "test.h"

#include <cmath>
#include "mod/projection.h"

using namespace dtvr;

// Left eye of a wide headset: the outer (left) side is wider than the inner side, and down a little wider than up.
static const float L = -1.40f, R = 0.98f, U = 1.20f, D = -1.30f;

TEST(projection_symmetric_frustum_takes_the_wider_side) {
    const EyeFrustum e = eyeFrustum(L, R, U, D);
    CHECK_NEAR(e.tanH, 1.40f, 1e-6);
    CHECK_NEAR(e.tanV, 1.30f, 1e-6);
    CHECK(e.tL == L && e.tR == R && e.tU == U && e.tD == D);
}

TEST(projection_symmetric_frustum_covers_the_headset_view) {
    const EyeFrustum e = eyeFrustum(L, R, U, D);
    float a = NAN;
    float c = NAN;
    float sx = NAN;
    float sy = NAN;
    projectionParams(e, false, a, c, sx, sy);
    CHECK(sx == 0.0f && sy == 0.0f);
    // every edge of the headset's view lands inside the rendered image (-1..1)
    CHECK(a * L + sx >= -1.0f - 1e-6f && a * R + sx <= 1.0f + 1e-6f);
    CHECK(c * D + sy >= -1.0f - 1e-6f && c * U + sy <= 1.0f + 1e-6f);
}

TEST(projection_matched_frustum_maps_edges_exactly) {
    const EyeFrustum e = eyeFrustum(L, R, U, D);
    float a = NAN;
    float c = NAN;
    float sx = NAN;
    float sy = NAN;
    projectionParams(e, true, a, c, sx, sy);
    CHECK_NEAR(a * L + sx, -1.0f, 1e-5);
    CHECK_NEAR(a * R + sx, 1.0f, 1e-5);
    CHECK_NEAR(c * D + sy, -1.0f, 1e-5);
    CHECK_NEAR(c * U + sy, 1.0f, 1e-5);
}

TEST(projection_unusable_values_fall_back) {
    const EyeFrustum z = eyeFrustum(0.0f, 0.0f, 0.0f, 0.0f);  // runtime reported nothing
    CHECK(z.tanH == 1.0f && z.tanV == 1.0f);
    CHECK(z.tL == -1.0f && z.tR == 1.0f && z.tU == 1.0f && z.tD == -1.0f);
    const EyeFrustum n = eyeFrustum(0.5f, 0.4f, 1.0f, -1.0f);  // left of right: the asymmetric one is replaced
    CHECK(n.tL == -n.tanH && n.tR == n.tanH);
    CHECK(n.tU == n.tanV && n.tD == -n.tanV);
}
