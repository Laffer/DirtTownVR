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

TEST(ride_view_held_on_the_bike) {
    // a bike at uneven steps, leaning and turning; a wheel spinning; the ground standing still
    ride::Anchor an;
    float rows[4][12], rider[3], up[3];
    auto place = [&](int n) {
        const float x = 0.25f * n + 0.02f * std::sin(n * 2.3f), y = 30.0f + 0.01f * std::sin(n * 1.7f), z = 3.0f * std::sin(n * 0.01f);
        const float yaw = 0.01f * n, roll = 0.7f * std::sin(n * 0.03f), cy = std::cos(yaw), sy = std::sin(yaw), cr = std::cos(roll), sr = std::sin(roll);
        const float A[3][3] = {{cy * cr, sr, -sy * cr}, {-cy * sr, cr, sy * sr}, {sy, 0, cy}};  // right, up, back
        auto put = [&](float *r, const float off[3], float spin, float scale) {
            const float c = std::cos(spin), s = std::sin(spin);
            for (int k = 0; k < 3; k++) {
                r[k * 4] = scale * A[0][k];
                r[k * 4 + 1] = c * A[1][k] + s * A[2][k];
                r[k * 4 + 2] = -s * A[1][k] + c * A[2][k];
                r[k * 4 + 3] = (k == 0 ? x : k == 1 ? y : z) + A[0][k] * off[0] + A[1][k] * off[1] + A[2][k] * off[2];
            }
        };
        const float frame[3] = {0, 0.3f, 0}, tank[3] = {0, 0.6f, -0.3f}, wheel[3] = {0, 0, 0.7f}, seat[3] = {0, 0.5f, 0.2f};
        put(rows[0], frame, 0.0f, 1.0f); put(rows[1], tank, 0.4f, 0.5f); put(rows[2], wheel, 0.8f * n, 1.0f);
        const float g[12] = {1, 0, 0, 0.25f * n, 0, 1, 0, 30, 0, 0, 1, z};
        for (int k = 0; k < 12; k++) rows[3][k] = g[k];
        rows[3][3] = 10.0f;
        for (int k = 0; k < 3; k++) { rider[k] = (k == 0 ? x : k == 1 ? y : z) + A[0][k] * seat[0] + A[1][k] * seat[1] + A[2][k] * seat[2]; up[k] = A[1][k]; }
    };
    auto rowOf = [&](int id) -> const float * { return id < 4 ? rows[id] : nullptr; };
    float p[3], u[3], guess[3];
    int held = 0;
    for (int n = 0; n < 400; n++) {
        for (int k = 0; k < 3; k++) guess[k] = rider[k];  // last frame's place
        place(n);
        if (n == 0) for (int k = 0; k < 3; k++) guess[k] = rider[k];
        const int used = an.solve(rowOf, guess, n, p, u);
        if (n > 12) {
            CHECK(used == 2);
            for (int k = 0; k < 3; k++) CHECK(std::fabs(p[k] - rider[k]) < 0.001f && std::fabs(u[k] - up[k]) < 0.001f);
            held++;
        }
        for (int i = 0; i < 4; i++) an.learn(i, rows[i], rider, up, n);
    }
    CHECK(held > 380);
    for (int k = 0; k < 3; k++) guess[k] = rider[k] + 5.0f;
    CHECK(an.solve(rowOf, guess, 400, p, u) == 0);  // nowhere near: not the bike
}

TEST(ride_bike_frame) {
    // recorded: camera heading 120 deg, riding that way, leaning
    const float m[12] = {0.21f, 0.82f, -0.54f, 0, -0.41f, 0.57f, 0.71f, 0, 0.89f, 0.08f, 0.46f, 0}, up[3] = {-0.41f, 0.57f, 0.71f};
    float R[9];
    CHECK(ride::bikeFrame(m, up, R));
    const float h = 120.0f / 57.29578f;
    CHECK(-R[6] * std::sin(h) + R[8] * std::cos(h) > 0.95f);        // forward = (sin h, -cos h)
    for (int k = 0; k < 3; k++) CHECK(std::fabs(R[k] + m[k]) < 0.03f);  // right = minus the first column
    const float cx = R[1] * R[5] - R[2] * R[4], cy = R[2] * R[3] - R[0] * R[5], cz = R[0] * R[4] - R[1] * R[3];
    CHECK(cx * R[6] + cy * R[7] + cz * R[8] > 0.98f);
    CHECK(ride::fallen(76.7f, 0.0f) && !ride::fallen(55.0f, 0.5f) && !ride::fallen(70.0f, 8.0f));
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
