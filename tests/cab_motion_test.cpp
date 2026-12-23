// Camera movement inside the cab.
#include <cmath>
#include "cab_motion.h"
#include "test.h"

namespace {
// Drives at `hz` frames per second while the game steps at 60 Hz. speed(t) along +x, height(t) in y.
template <class S, class H, class F>
void drive(cabmotion::BodySway &b, double hz, double from, double to, double &x, S speed, H height, F each, float noise = 0.0f) {
    static long long game = -1;
    if (from == 0.0) game = -1;
    for (long long n = std::llround(from * hz); n < std::llround(to * hz); n++) {
        const double t = n / hz;
        const long long g = static_cast<long long>(std::floor(t * 60.0 + 1e-6));
        const bool stepped = g != game;
        while (game < g) { game++; x += speed(game / 60.0) / 60.0; }
        const double p[3] = {1000.0 + x + noise * (n % 2 ? 1 : -1), height(game / 60.0), 5.0};
        b.update(p, stepped, 10.0 + t);
        float o[3];
        b.offset(1.0f, o);
        each(t, o);
    }
}
double flat(double) { return 0.0; }
}  // namespace

TEST(cab_sway_constant_speed_keeps_the_body_still) {
    for (const double hz : {60.0, 72.0, 90.0, 120.0}) {
        cabmotion::BodySway b;
        double x = 0;
        float most = 0;
        drive(b, hz, 0, 5, x, [](double) { return 15.0; }, flat,
              [&](double t, const float (&o)[3]) { if (t > 3) most = std::fmax(most, std::fabs(o[0])); }, 0.0002f);
        CHECK(most < 0.002f);
    }
}

TEST(cab_sway_braking_moves_the_body_forward_and_back_again) {
    for (const double hz : {72.0, 90.0}) {
        cabmotion::BodySway b;
        double x = 0;
        float brake = 0, rough = 0, last = 0, end = 1;
        // 15 m/s, 3 m/s2 of braking from 3 s to 8 s, then standing
        drive(b, hz, 0, 11, x, [](double t) { return t < 3 ? 15.0 : t < 8 ? 15.0 - 3.0 * (t - 3) : 0.0; }, flat, [&](double t, const float (&o)[3]) {
            if (t > 6 && t < 7) brake = o[0];
            if (t > 2) rough = std::fmax(rough, std::fabs(o[0] - last));
            last = o[0];
            end = o[0];
        });
        CHECK(brake > 0.03f && brake < 0.06f);  // +x is the driving direction
        CHECK(rough < 0.006f);                  // no jumps between frames
        CHECK(std::fabs(end) < 0.002f);
    }
}

TEST(cab_sway_bump_bounces_and_stays_small) {
    cabmotion::BodySway b;
    double x = 0;
    float up = 0, down = 0;
    drive(b, 90, 0, 6, x, [](double) { return 8.0; },
          [](double t) { return t > 3 && t < 3.4 ? 0.15 * std::sin((t - 3) / 0.4 * 3.14159265) : 0.0; },
          [&](double, const float (&o)[3]) { up = std::fmax(up, o[1]); down = std::fmin(down, o[1]); });
    CHECK(up > 0.01f && down < -0.01f);
    CHECK(up < cabmotion::kUpLimit && down > -cabmotion::kUpLimit);
}

TEST(cab_sway_hitch_teleport_and_pause_do_not_throw_the_body) {
    cabmotion::BodySway b;
    double x = 0;
    float most = 0;
    const auto watch = [&](double t, const float (&o)[3]) { if (t > 2.5) most = std::fmax(most, std::fabs(o[0])); };
    const auto fast = [](double) { return 15.0; };
    drive(b, 90, 0, 3, x, fast, flat, watch);
    x += 15.0 / 60.0;  // two game steps in one frame
    drive(b, 90, 3, 5, x, fast, flat, watch);
    CHECK(most < 0.02f);
    x += 500.0;
    drive(b, 90, 5, 7, x, fast, flat, watch);
    CHECK(most < 0.02f);
    const double p[3] = {1000.0 + x, 0, 5.0};
    for (int n = 0; n < 90; n++) b.update(p, false, 17.0 + n / 90.0);  // the game is paused for a second
    drive(b, 90, 8, 10, x, [](double t) { return t < 7.99 ? 0.0 : 15.0; }, flat, watch);
    CHECK(most < 0.02f);
}

TEST(cab_level_rotation_levels_the_view_by_the_chosen_amount) {
    const float deg = 3.14159265f / 180.0f;
    for (const float heading : {0.0f, 1.0f, 2.5f, -2.0f}) {
        const float t = 20.0f * deg;
        const float up[3] = {std::sin(t) * std::cos(heading), std::cos(t), std::sin(t) * std::sin(heading)};
        for (const float amount : {0.0f, 0.5f, 1.0f}) {
            float L[9];
            cabmotion::levelRotation(up, amount, L);
            const float y = L[3] * up[0] + L[4] * up[1] + L[5] * up[2];
            CHECK(std::fabs(std::acos(std::fmin(y, 1.0f)) / deg - 20.0f * (1.0f - amount)) < 0.1f);
            for (int r = 0; r < 3; r++)
                for (int c = 0; c < 3; c++)
                    CHECK(std::fabs(L[r * 3] * L[c * 3] + L[r * 3 + 1] * L[c * 3 + 1] + L[r * 3 + 2] * L[c * 3 + 2] - (r == c ? 1.0f : 0.0f)) < 1e-5f);
        }
    }
    const float side[3] = {1, 0, 0}, roof[3] = {0.01f, -1, 0};
    float L[9];
    CHECK(std::fabs(cabmotion::levelRotation(side, 1.0f, L)) < 1e-4f);
    CHECK(std::fabs(cabmotion::levelRotation(roof, 1.0f, L)) < 1e-4f);
}

TEST(cab_upright_frame_leaves_the_camera_tilt_out) {
    const float deg = 3.14159265f / 180.0f;
    for (const float down : {9.0f, 0.0f, -12.0f, 25.0f}) {
        for (const float heading : {0.0f, 30.0f, 170.0f}) {
            const float c = std::cos(down * deg), s = std::sin(down * deg), ch = std::cos(heading * deg), sh = std::sin(heading * deg);
            // heading about y, then looking down by `down`: columns right, up, back
            const float y[9] = {ch, -sh * -s, sh * c, 0, c, s, -sh, -ch * s, ch * c};
            // the same camera in a part whose up is its z axis (x, y, z) -> (x, -z, y), and in one that hangs upside down
            const float z[9] = {y[0], y[1], y[2], -y[6], -y[7], -y[8], y[3], y[4], y[5]};
            const float u[9] = {y[0], y[1], y[2], -y[3], -y[4], -y[5], -y[6], -y[7], -y[8]};
            const float *cams[3] = {y, z, u};
            const int axis[3] = {1, 2, 1};
            const float sign[3] = {1, 1, -1};
            for (int n = 0; n < 3; n++) {
                float cam[9], out[9];
                for (int i = 0; i < 9; i++) cam[i] = cams[n][i];
                CHECK(std::fabs(cabmotion::uprightFrame(cam, out) / deg - down) < 0.01f);
                CHECK(std::fabs(out[axis[n] * 3 + 1] - sign[n]) < 1e-5f);
                CHECK(std::fabs(out[axis[n] * 3 + 2]) < 1e-5f);  // forward is level in the cab
                float right = 0, det = 0;
                for (int i = 0; i < 3; i++) right += out[i * 3] * cam[i * 3];
                CHECK(std::fabs(right - 1.0f) < 1e-4f);  // same heading
                det = out[0] * (out[4] * out[8] - out[5] * out[7]) - out[1] * (out[3] * out[8] - out[5] * out[6]) + out[2] * (out[3] * out[7] - out[4] * out[6]);
                CHECK(std::fabs(det - 1.0f) < 1e-4f);
            }
        }
    }
}

TEST(walk_height_smooths_steps) {
    for (double hz : {72.0, 90.0, 120.0}) {
        cabmotion::WalkHeight w;
        double t = 1.0;
        float y = 0.0f, most = 0.0f;
        CHECK(w.update(5.0f, 0.15f, t) == 5.0f);  // starts where the character is
        y = 5.0f;
        for (int i = 0; i < static_cast<int>(hz); i++) {  // a 15 cm step up
            t += 1.0 / hz;
            const float n = w.update(5.15f, 0.15f, t);
            CHECK(n >= y - 1e-5f && n <= 5.15f + 1e-4f);  // no overshoot
            most = std::fmax(most, n - y);
            y = n;
        }
        CHECK(most * static_cast<float>(hz) < 0.80f);  // m/s, against 15 cm at once
        CHECK(std::fabs(y - 5.15f) < 1e-3f);
        float in = 5.15f;
        for (int i = 0; i < static_cast<int>(hz); i++) { t += 1.0 / hz; in += 1.0f / static_cast<float>(hz); y = w.update(in, 0.15f, t); }
        CHECK(in - y > 0.10f && in - y < 0.17f);  // 1 m/s uphill: trails a little
        for (int i = 0; i < static_cast<int>(hz) / 2; i++) { t += 1.0 / hz; in -= 8.0f / static_cast<float>(hz); y = w.update(in, 0.15f, t); CHECK(std::fabs(in - y) <= cabmotion::kWalkLimit + 1e-4f); }
        t += 1.0 / hz;
        CHECK(w.update(in + 3.0f, 0.15f, t) == in + 3.0f);  // moved elsewhere: at once
        t += 1.0 / hz;
        CHECK(w.update(in + 3.1f, 0.0f, t) == in + 3.1f);  // switched off
    }
}
