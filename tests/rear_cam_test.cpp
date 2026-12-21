// The reverse camera's matrices.
#include <cmath>
#include "rear_cam.h"
#include "test.h"

namespace {
// A mirror camera block from a real frame (hauler, 256x256 mirror pass): view-projection (floats 0-15) and view (48-63).
const float kVP[16] = {-0.78919f, 0.27414f, 0.0014032f, -0.94177f, 1.0257f, 2.9801f, -0.000221f, 0.14832f,
                       -5.605f, 0.49019f, 0.00044963f, -0.30177f, 5.7417f, 0.079721f, 0.37029f, 1.4798f};
const float kView[16] = {0.32054f, 0.10156f, 0.94177f, 0, 0.12496f, 0.98101f, -0.14832f, 0,
                         -0.93896f, 0.16523f, 0.30177f, 0, 0.3725f, 0.0087634f, -1.4798f, 1};
void clip(const float *m, const float p[3], float out[4]) {
    for (int r = 0; r < 4; r++) out[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r];
}
}  // namespace

TEST(rear_cam_projection_of_the_game_mirror) {
    float P[16];
    rearcam::projectionOf(kVP, kView, P);
    // w row: -z of the view (perspective), x / y rows without depth terms beyond the oblique shift
    CHECK(std::fabs(P[3]) < 1e-3f && std::fabs(P[7]) < 1e-3f && std::fabs(P[11] + 1.0f) < 1e-3f && std::fabs(P[15]) < 1e-3f);
    CHECK(std::fabs(P[4]) < 1e-3f && std::fabs(P[1]) < 1e-3f);  // no skew between x and y
    CHECK(P[0] > 0.5f && P[5] > 0.5f);
}

TEST(rear_cam_looks_back_and_down) {
    const float right[3] = {1, 0, 0}, up[3] = {0, 1, 0}, back[3] = {0, 0, 1};
    const float pos[3] = {0, 2, 4};  // 2 m up, 4 m behind
    const float Pz[4] = {0, 0, 0, 0.05f}, Pw[4] = {0, 0, -1, 0};  // reverse-Z, infinite far
    const rearcam::Cam c = rearcam::build(pos, right, up, back, 30.0f, 100.0f, Pz, Pw, 0.0);
    CHECK(c.valid);
    float a[4];
    const float behind[3] = {0, 0, 4 + 2.0f / std::tan(30.0f * 0.0174533f)};  // where the view centre meets the ground
    clip(c.vp, behind, a);
    CHECK(a[3] > 0.0f && std::fabs(a[0] / a[3]) < 1e-3f && std::fabs(a[1] / a[3]) < 1e-3f);
    const float ahead[3] = {0, 0, -5};  // in front of the vehicle: behind the camera
    clip(c.vp, ahead, a);
    CHECK(a[3] < 0.0f);
    const float leftOfCar[3] = {-1.0f, 0.0f, 7.0f};  // the vehicle's left is on the picture's right (looking back)
    clip(c.vp, leftOfCar, a);
    CHECK(a[0] / a[3] > 0.0f);
    // inverse
    float id[16];
    rearcam::mul(c.vp, c.inv, id);
    for (int i = 0; i < 16; i++) CHECK(std::fabs(id[i] - ((i % 5) == 0 ? 1.0f : 0.0f)) < 1e-4f);
}

TEST(rear_cam_keeps_the_game_winding) {
    const float right[3] = {1, 0, 0}, up[3] = {0, 1, 0}, back[3] = {0, 0, 1}, pos[3] = {0, 2, 4};
    const float Pz[4] = {0, 0, 0, 0.05f}, Pw[4] = {0, 0, -1, 0};
    const double sGame = rearcam::det(kVP);
    const rearcam::Cam c = rearcam::build(pos, right, up, back, 30.0f, 100.0f, Pz, Pw, sGame);
    CHECK(rearcam::det(c.vp) * sGame > 0.0);
    const rearcam::Cam o = rearcam::build(pos, right, up, back, 30.0f, 100.0f, Pz, Pw, -sGame);
    CHECK(rearcam::det(o.vp) * sGame < 0.0);
    CHECK(c.flipped != o.flipped);
    float id[16];
    rearcam::mul(c.vp, c.inv, id);
    for (int i = 0; i < 16; i++) CHECK(std::fabs(id[i] - ((i % 5) == 0 ? 1.0f : 0.0f)) < 1e-4f);
}

TEST(rear_cam_reverse_detection) {
    rearcam::Reverse r;
    double t = 0.0;
    for (int i = 0; i < 30; i++, t += 0.1) CHECK(!r.on(t, 3.0f * 0.0f + 0.1f));  // creeping forward / standing: off
    bool seen = false;
    for (int i = 0; i < 30; i++, t += 0.1) seen = r.on(t, 1.5f) || seen;
    CHECK(seen);
    for (int i = 0; i < 10; i++, t += 0.1) CHECK(r.on(t, 0.0f));  // held for a moment after stopping
    for (int i = 0; i < 40; i++, t += 0.1) r.on(t, 0.0f);
    CHECK(!r.on(t, 0.0f));
}
