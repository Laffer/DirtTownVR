// First person on the dirt bike (src/ride_view.h).
#include <cmath>
#include "ride_view.h"
#include "test.h"

static void run(ride::Detector &d, float tilt, float speed, float s) { for (float t = 0.0f; t < s; t += 1.0f / 90.0f) d.update(true, tilt, speed, 1.0f / 90.0f); }

TEST(ride_told_from_walking) {
    ride::Detector d;
    run(d, 0.0f, 5.1f, 20.0f);  // running
    CHECK(!d.on());
    run(d, 5.0f, 1.0f, 0.1f);   // a moment only
    run(d, 0.0f, 1.0f, 0.1f);
    CHECK(!d.on());
    run(d, 0.0f, 9.0f, 0.4f);   // fast on level ground
    CHECK(d.on());
    run(d, 0.0f, 0.0f, 60.0f);  // waiting, upright
    CHECK(d.on());
    run(d, 1.0f, 3.0f, 10.0f);  // slowly over the ground
    CHECK(d.on());
    run(d, 0.0f, 3.0f, 1.2f);   // walks away
    CHECK(!d.on());
    run(d, 6.0f, 2.0f, 0.4f);   // slowly on a slope
    CHECK(d.on());
    for (int i = 0; i < 45; i++) d.update(false, 0.0f, 0.0f, 1.0f / 90.0f);
    CHECK(d.on());
    for (int i = 0; i < 60; i++) d.update(false, 0.0f, 0.0f, 1.0f / 90.0f);
    CHECK(!d.on());
}

TEST(ride_up_axis_kept_when_leaning) {
    ride::UpAxis u;
    float up[3];
    // z up in the model, scaled, leaning later
    const float stand[12] = {2, 0, 0, 0, 0, 0, -2, 0, 0, 2, 0, 0};
    CHECK(u.update(stand, up) && up[1] > 0.999f);
    CHECK(ride::tiltDeg(up) < 0.01f);
    const float a = 60.0f / 57.29578f, c = std::cos(a), s = std::sin(a);
    const float lean[12] = {2 * c, 2 * s, 0, 0, 0, 0, -2, 0, -2 * s, 2 * c, 0, 0};
    CHECK(u.update(lean, up) && std::fabs(ride::tiltDeg(up) - 60.0f) < 0.05f);
    ride::UpAxis w;
    CHECK(!w.update(lean, up));  // not seen standing yet
}

TEST(ride_view_level) {
    for (float yaw : {0.0f, 1.0f, -2.5f})
        for (float pitch : {0.0f, 0.4f, -0.7f}) {
            const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
            const float bk[3] = {cp * sy, sp, cp * cy}, rt[3] = {cy, 0, -sy}, up[3] = {-sp * sy, cp, -sp * cy};
            float V[3][3];
            auto fill = [&] { for (int j = 0; j < 3; j++) { V[0][j] = rt[j]; V[1][j] = up[j]; V[2][j] = bk[j]; } };
            fill();
            CHECK(ride::level(V, 0.0f));  // nothing taken out: unchanged
            for (int j = 0; j < 3; j++) CHECK(std::fabs(V[0][j] - rt[j]) < 1e-5f && std::fabs(V[1][j] - up[j]) < 1e-5f && std::fabs(V[2][j] - bk[j]) < 1e-5f);
            CHECK(ride::level(V, 1.0f));
            CHECK(std::fabs(V[1][1] - 1.0f) < 1e-5f && std::fabs(V[2][1]) < 1e-5f && std::fabs(V[0][1]) < 1e-5f);
            CHECK(std::fabs(std::atan2(V[2][0], V[2][2]) - yaw) < 1e-4f);
            const float det = V[0][0] * (V[1][1] * V[2][2] - V[1][2] * V[2][1]) - V[0][1] * (V[1][0] * V[2][2] - V[1][2] * V[2][0]) + V[0][2] * (V[1][0] * V[2][1] - V[1][1] * V[2][0]);
            CHECK(std::fabs(det - 1.0f) < 1e-4f);
        }
}
