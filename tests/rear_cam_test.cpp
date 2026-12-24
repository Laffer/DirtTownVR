// The reverse camera's matrices.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "rear_cam.h"
#include "rear_cam_defaults.h"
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
    for (int i = 0; i < 100; i++, t += 0.1) CHECK(r.on(t, 0.0f));  // standing still keeps it on
    double left = 0.0;
    for (int i = 0; i < 100; i++, t += 0.1) if (r.on(t, -1.5f, 5.0f)) left += 0.1;  // forward: the set time, then off
    CHECK(left > 4.9 && left < 5.4);
    for (int i = 0; i < 30; i++, t += 0.1) r.on(t, 1.5f, 5.0f);
    CHECK(r.on(t, 1.5f, 5.0f));  // backwards again
    for (int i = 0; i < 10; i++, t += 0.1) r.on(t, -1.5f, 0.0f);
    CHECK(!r.on(t, -1.5f, 0.0f));  // no time: off as soon as it moves forward
    for (int i = 0; i < 30; i++, t += 0.1) r.on(t, 1.5f);
    for (int i = 0; i < 320; i++, t += 0.1) r.on(t, 0.0f);
    CHECK(!r.on(t, 0.0f));  // parked: off after half a minute
}

TEST(rear_cam_fade_out) {
    rearcam::Fade f;
    CHECK(f.level(5.0, false, 2.0f) == 0.0f);
    CHECK(f.level(10.0, true, 2.0f) == 1.0f);
    CHECK(std::fabs(f.level(11.0, false, 2.0f) - 0.5f) < 1e-4f && f.level(12.1, false, 2.0f) == 0.0f);
    CHECK(f.level(13.0, true, 0.0f) == 1.0f && f.level(13.01, false, 0.0f) == 0.0f);  // fading switched off
}

namespace {
// A made-up hauler: cab at the origin, joint 2.5 m behind it, rear frame with a tipped bed and spinning wheels on both sides,
// front wheels steered, a ram between the halves.
std::vector<rearcam::RearPart> hauler(float bend, float jointX, float spin, float tip) {
    std::vector<rearcam::RearPart> v;
    const auto add = [&](float x, float y, float z, float yaw, float pitch, bool rear, int order) {
        rearcam::RearPart q;
        const float t = yaw + (rear ? bend : 0.0f), c = std::cos(t), s = std::sin(t), cp = std::cos(pitch), sp = std::sin(pitch);
        const float ax[3][3] = {{c, 0, s}, {-s * sp, cp, c * sp}, {-s * cp, -sp, c * cp}};
        for (int a = 0; a < 3; a++) for (int k = 0; k < 3; k++) q.axis[(a + order) % 3][k] = (a + order) % 2 ? -ax[a][k] : ax[a][k];
        const float cb = std::cos(rear ? bend : 0.0f), sb = std::sin(rear ? bend : 0.0f), dx = x - jointX, dz = z - 2.5f;
        q.p[0] = jointX + dx * cb - dz * sb; q.p[1] = y; q.p[2] = 2.5f + dx * sb + dz * cb;
        v.push_back(q);
    };
    add(0, 0, 0, 0, 0, false, 0);
    add(-1.4f, -1, -0.5f, 0.3f, spin, false, 1);
    add(1.4f, -1, -0.5f, 0.3f, spin, false, 0);
    add(0.5f, -1, 2.0f, 0.5f * bend, 0.2f, false, 2);
    add(jointX, -1, 5, 0, 0, true, 0);
    add(jointX, 0, 6, 0, tip, true, 2);
    for (float z : {5.0f, 7.0f}) for (float side : {-1.4f, 1.4f}) add(jointX + side, -1, z, 0, spin + z, true, 1);
    return v;
}
}  // namespace

TEST(rear_body_follows_the_bend) {
    rearcam::RearBody b;
    for (int i = 0; i < 50; i++) CHECK(b.update(hauler(0.0f, 0.2f, 0.1f * i, 0.0f)));
    CHECK(std::fabs(b.angle) < 1e-3f && std::fabs(b.pivotX - 0.2f) < 1e-2f);
    for (float bend : {0.3f, -0.6f, 0.7f}) {
        for (int i = 0; i < 200; i++) CHECK(b.update(hauler(bend, 0.2f, 0.1f * i, 0.8f)));
        CHECK(std::fabs(b.angle - bend) < 1e-3f);
        CHECK(std::fabs(b.pivotZ - 2.5f) < 0.02f);
        float p[3] = {0.2f, 1.5f, 9.0f}, r[3], k[3];
        b.apply(p, r, k);
        CHECK(std::fabs(p[0] - (0.2f - 6.5f * std::sin(bend))) < 0.02f && std::fabs(p[2] - (2.5f + 6.5f * std::cos(bend))) < 0.02f);
        CHECK(std::fabs(k[0] + std::sin(bend)) < 1e-3f && std::fabs(r[0] - std::cos(bend)) < 1e-3f);
    }
}

namespace {
// The same hauler with its frames as bodies of several parts, both with their origin at the joint, the rear one tilted and rolled
// on rough ground.
std::vector<rearcam::RearPart> haulerBodies(float bend, float tilt, float roll, float spin, float tip) {
    std::vector<rearcam::RearPart> v = hauler(bend, 0.0f, spin, tip);
    const auto body = [&](float yaw, float t, float r, int n, float px, float pz, int order) {
        const float c = std::cos(yaw), s = std::sin(yaw), ct = std::cos(t), st = std::sin(t), cr = std::cos(r), sr = std::sin(r);
        const float right[3] = {c, 0, s}, up[3] = {-s * st, ct, c * st}, back[3] = {-s * ct, -st, c * ct};
        rearcam::RearPart q;
        for (int k = 0; k < 3; k++) {
            q.axis[order][k] = right[k] * cr + up[k] * sr;
            q.axis[(order + 1) % 3][k] = up[k] * cr - right[k] * sr;
            q.axis[(order + 2) % 3][k] = -back[k];
        }
        q.p[0] = px; q.p[1] = -1.5f; q.p[2] = pz;
        for (int i = 0; i < n; i++) v.push_back(q);
    };
    body(0.0f, 0.0f, 0.0f, 5, 0.0f, 2.5f, 0);
    body(bend, tilt, roll, 4, 0.0f, 2.5f, 1);
    body(bend, tilt + tip, roll, 6, -4.0f * std::sin(bend), 2.5f + 4.0f * std::cos(bend), 0);  // the bed
    return v;
}
}  // namespace

TEST(rear_frame_found_and_followed) {
    rearcam::RearBody b;
    rearcam::RearFrameFinder find;
    rearcam::RearFrame f;
    f.model = 6;
    bool got = false;
    const auto run = [&](float bend, float tilt, float roll, int n) {
        for (int i = 0; i < n && !got; i++) {
            const auto v = haulerBodies(bend, tilt, roll, 0.1f * i, 0.3f);
            if (b.update(v)) got = find.update(v, b.angle, f);
        }
    };
    run(0.0f, 0.0f, 0.0f, 50);
    CHECK(!got);  // straight: nothing tells the two frames apart
    run(0.3f, 0.03f, 0.0f, 20);
    CHECK(!got);
    run(0.3f, 0.03f, 0.0f, 40);
    CHECK(got && f.usable() && f.run == 4 && f.model == 6);
    CHECK(std::fabs(f.ref[0]) < 1e-3f && std::fabs(f.ref[1] + 1.5f) < 1e-3f && std::fabs(f.ref[2] - 2.5f) < 1e-3f);
    float o[3], x[3][3], p[3] = {0.2f, 1.5f, 9.0f};
    CHECK(f.pose(haulerBodies(0.0f, 0.0f, 0.0f, 1.0f, 0.0f), o, x));
    f.carry(o, x, p);
    CHECK(std::fabs(p[0] - 0.2f) < 1e-3f && std::fabs(p[1] - 1.5f) < 1e-3f && std::fabs(p[2] - 9.0f) < 1e-3f);  // straight: as set
    // any bend, tilt and roll: always the same place and direction as seen from the rear frame, whatever the bed does
    for (float bend : {-0.75f, -0.2f, 0.5f})
        for (float tilt : {-0.2f, 0.15f}) {
            const float roll = 0.2f;
            CHECK(f.pose(haulerBodies(bend, tilt, roll, 2.0f, 0.9f), o, x));
            float q[3] = {0.2f, 1.5f, 9.0f};
            f.carry(o, x, q);
            const float c = std::cos(bend), s = std::sin(bend), ct = std::cos(tilt), st = std::sin(tilt), cr = std::cos(roll), sr = std::sin(roll);
            const float r0[3] = {c, 0, s}, u0[3] = {-s * st, ct, c * st}, back[3] = {-s * ct, -st, c * ct};
            for (int k = 0; k < 3; k++) {
                const float right = r0[k] * cr + u0[k] * sr, up = u0[k] * cr - r0[k] * sr, joint = k == 1 ? -1.5f : (k == 2 ? 2.5f : 0.0f);
                CHECK(std::fabs(q[k] - (joint + right * 0.2f + up * 3.0f + back[k] * 6.5f)) < 1e-3f);
                CHECK(std::fabs(x[0][k] - right) < 1e-3f && std::fabs(x[1][k] - up) < 1e-3f && std::fabs(x[2][k] - back[k]) < 1e-3f);
            }
        }
    auto fewer = haulerBodies(0.2f, 0.0f, 0.0f, 1.0f, 0.0f);
    fewer.pop_back();
    CHECK(!f.pose(fewer, o, x));  // another vehicle
}

TEST(rear_body_straight_vehicle_keeps_the_camera) {
    rearcam::RearBody b;
    CHECK(b.update(hauler(0.0f, 0.0f, 0.4f, 0.0f)));
    float p[3] = {0.0f, 1.5f, 3.0f}, r[3], k[3];
    b.apply(p, r, k);
    CHECK(std::fabs(p[0]) < 1e-4f && std::fabs(p[2] - 3.0f) < 1e-4f && k[2] > 0.9999f);
    CHECK(!b.update({}));  // no parts: nothing changes
}

TEST(rear_cam_picture_like_the_game) {
    // composite_fs worked out by hand for one value: 0.5 in the buffer = 0.2176 linear, film curve, encoded again
    const float lin = std::pow(0.5f, 2.2f), f = lin * (2.51f * lin + 0.03f) / (lin * (2.43f * lin + 0.59f) + 0.14f), want = std::pow(f, 1.0f / 2.2f);
    const unsigned short half = 0x3800, one = 0x3C00;  // 0.5, 1.0
    const unsigned short px[8] = {half, half, half, one, 0, one, 0x8000 | half, one};
    unsigned char o[8], m[8];
    rearcam::Tone t;
    rearcam::tonePicture(reinterpret_cast<const unsigned char *>(px), 2, 1, 16, t, false, o);
    CHECK(std::abs((int)o[0] - (int)std::lround(want * 255.0f)) <= 1 && o[0] == o[1] && o[1] == o[2] && o[3] == 255);
    CHECK(o[4] == 0 && o[5] > 200 && o[6] == 0);
    rearcam::tonePicture(reinterpret_cast<const unsigned char *>(px), 2, 1, 16, t, true, m);
    CHECK(m[0] == o[4] && m[1] == o[5] && m[4] == o[0]);
    t.gamma = 1.5f;  // brighter middle tones
    rearcam::tonePicture(reinterpret_cast<const unsigned char *>(px), 2, 1, 16, t, false, m);
    CHECK(m[0] > o[0] && m[4] == 0);
    t.gamma = 1.0f; t.sat = 0.0f;  // grey
    rearcam::tonePicture(reinterpret_cast<const unsigned char *>(px), 2, 1, 16, t, false, m);
    CHECK(m[4] == m[5] && m[5] == m[6]);
}

TEST(rear_cam_picture_is_quick) {  // it runs on the game thread for every picture
    std::vector<unsigned short> px(512 * 512 * 4, 0x3800);
    std::vector<unsigned char> o(512 * 512 * 4);
    rearcam::Tone t;
    rearcam::tonePicture(reinterpret_cast<const unsigned char *>(px.data()), 512, 512, 4096, t, false, o.data());
    const auto a = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; i++) rearcam::tonePicture(reinterpret_cast<const unsigned char *>(px.data()), 512, 512, 4096, t, false, o.data());
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a).count() / 20.0;
    std::printf("  picture conversion: %.2f ms\n", ms);
    CHECK(ms < 20.0);
}

TEST(rear_cam_turn_and_shape) {
    float right[3] = {1, 0, 0}, back[3] = {0, 0, 1};
    const float up[3] = {0, 1, 0}, pos[3] = {0, 0, 0}, Pz[4] = {0, 0, 0, 0.05f}, Pw[4] = {0, 0, -1, 0};
    rearcam::turn(right, back, 20.0f);
    CHECK(back[0] < -0.3f && std::fabs(right[0] * back[0] + right[2] * back[2]) < 1e-6f);  // towards the vehicle's left
    const float r0[3] = {1, 0, 0}, b0[3] = {0, 0, 1}, p[3] = {-1.0f, 0.5f, 1.0f};
    float out[4];
    const rearcam::Cam wide = rearcam::build(pos, r0, up, b0, 0.0f, 90.0f, Pz, Pw, 0.0, 1.0f, 0.5f);  // twice as wide as high
    clip(wide.vp, p, out);
    CHECK(std::fabs(out[0] / out[3] - 1.0f) < 1e-3f && std::fabs(out[1] / out[3] - 1.0f) < 1e-3f);  // the corner of the picture; the vehicle's left is right
}

TEST(rear_cam_water_block_and_cells) {
    const float r0[3] = {1, 0, 0}, u0[3] = {0, 1, 0}, b0[3] = {0, 0, 1}, pos[3] = {3.0f, 1.5f, -4.0f}, Pz[4] = {0, 0, 0, 0.05f}, Pw[4] = {0, 0, -1, 0};
    const rearcam::Cam c = rearcam::build(pos, r0, u0, b0, 20.0f, 100.0f, Pz, Pw, 0.0);
    std::vector<float> g(134 * 4, 0.0f);
    g[17 * 4] = 512.0f; g[17 * 4 + 1] = 0.25f; g[89 * 4] = 1056.0f;            // the grid, as in the game's own block
    g[64] = 25.4f; g[65] = 11.0f; g[66] = 141.25f; g[52 * 4] = -25.4f; g[52 * 4 + 1] = -237.25f;
    for (int i = 0; i < 16; i++) g[32 + i] = 0.1f * (float)((i * 7) % 5) - 0.2f;  // a shadow matrix
    std::vector<float> b = g;
    CHECK(rearcam::rebase(b.data(), c.vp, c.view, pos));
    const float p[3] = {5.0f, -2.0f, 6.0f}, q[3] = {p[0] - pos[0], p[1] - pos[1], p[2] - pos[2]};  // one point from both origins
    float was[4], now[4];
    clip(c.vp, p, was); clip(b.data(), q, now);
    for (int i = 0; i < 4; i++) CHECK(std::fabs(was[i] - now[i]) < 1e-4f);
    clip(g.data() + 32, p, was); clip(b.data() + 32, q, now);
    for (int i = 0; i < 4; i++) CHECK(std::fabs(was[i] - now[i]) < 1e-4f);
    CHECK(std::fabs((g[52 * 4] - b[52 * 4]) - pos[0]) < 1e-4f && std::fabs((g[52 * 4 + 1] - b[52 * 4 + 1]) - pos[2]) < 1e-4f);
    float o[4];
    const float zero[3] = {0, 0, 0};
    clip(b.data(), zero, o);
    CHECK(std::fabs(o[0]) < 1e-4f && std::fabs(o[1]) < 1e-4f && std::fabs(o[3]) < 1e-4f);  // our camera is the origin
    std::vector<unsigned> cells;
    rearcam::waterCells(g.data(), c.view, pos, 70.0f, cells);
    CHECK(cells.size() > 40 && cells.size() < 300);
    bool ahead = true, spot = false;
    for (unsigned v : cells) {
        const float x = g[52 * 4] + ((v & 0xfff) + 0.5f) * 8.0f, z = g[52 * 4 + 1] + ((v >> 12 & 0xfff) + 0.5f) * 8.0f;
        if (z - pos[2] < -8.0f) ahead = false;  // the camera looks along +z
        if (std::fabs(x - 5.0f) <= 4.0f && std::fabs(z - 6.0f) <= 4.0f) spot = true;
    }
    CHECK(ahead && spot && (cells[0] >> 24) == 0);
    g[17 * 4] = 0.0f;  // no grid: nothing
    rearcam::waterCells(g.data(), c.view, pos, 70.0f, cells);
    CHECK(cells.empty());
}

TEST(rear_cam_frame) {
    const unsigned n = 512;
    std::vector<unsigned char> o((size_t)n * n * 4, 200);
    for (size_t i = 3; i < o.size(); i += 4) o[i] = 255;
    rearcam::Bezel z;
    z.set(n, n, 0.31f, 0.10f);  // a wide screen: 5 mm of frame is 8 pixels at the side, 26 above
    z.draw(o.data());
    const auto at = [&](unsigned x, unsigned y) { return &o[((size_t)y * n + x) * 4]; };
    CHECK(at(0, 0)[3] == 0 && at(n - 1, 0)[3] == 0 && at(0, n - 1)[3] == 0 && at(n - 1, n - 1)[3] == 0);  // corners cut off
    CHECK(at(n / 2, n / 2)[0] == 200 && at(n / 2, n / 2)[3] == 255);                                      // the picture is untouched
    CHECK(at(4, n / 2)[0] < 90 && at(4, n / 2)[3] == 255 && at(12, n / 2)[0] == 200);                     // the side
    CHECK(at(n / 2, 13)[0] < 90 && at(n / 2, 13)[3] == 255 && at(n / 2, 32)[0] == 200);                   // the top: as thick in metres
    CHECK(at(n / 2, 4)[0] > at(n / 2, n - 5)[0]);                                                         // lit from above
    if (const char *out = std::getenv("DTVR_FRAME_OUT")) if (FILE *f = std::fopen(out, "wb")) { std::fwrite(o.data(), 1, o.size(), f); std::fclose(f); }
}

TEST(rear_cam_never_upside_down) {
    const float a = 0.8f, c = std::cos(a), s = std::sin(a);
    float r[3] = {c, 0, -s}, u[3] = {0, 1, 0}, b[3] = {s, 0, c};
    CHECK(!rearcam::keepUpright(r, u, b) && r[0] == c && u[1] == 1.0f);
    float r2[3] = {-c, 0, s}, u2[3] = {0, -1, 0}, b2[3] = {s, 0, c};  // rolled over
    CHECK(rearcam::keepUpright(r2, u2, b2));
    for (int i = 0; i < 3; i++) CHECK(std::fabs(r2[i] - r[i]) < 1e-5f && std::fabs(u2[i] - u[i]) < 1e-5f && std::fabs(b2[i] - b[i]) < 1e-5f);
}

TEST(rear_cam_facing_ignores_depth) {
    float m[16];
    std::memcpy(m, kVP, sizeof m);
    const double f = rearcam::facing(m);
    CHECK(f != 0.0);
    for (int k = 0; k < 4; k++) m[k * 4 + 2] = -m[k * 4 + 2];  // another depth row: the triangles face the same way
    CHECK(rearcam::facing(m) * f > 0.0 && rearcam::det(m) * rearcam::det(kVP) < 0.0);
    for (int k = 0; k < 4; k++) m[k * 4] = -m[k * 4];  // turned left-right: the other way
    CHECK(rearcam::facing(m) * f < 0.0);
}

TEST(rear_cam_place_whatever_part_is_followed) {
    std::vector<rearcam::RearPart> v(5);
    for (int i = 0; i < 5; i++) { v[i] = {}; v[i].p[0] = 0.5f * i; v[i].p[1] = 0.1f * i - 0.2f; v[i].p[2] = 1.0f * i - 2.0f; }
    const auto a = rearcam::CabAnchor::learn(7, v);
    float s[3] = {9, 9, 9};
    CHECK(a.index == 2 || a.index == 1);
    CHECK(a.shift(v, s) && s[0] == 0.0f && s[1] == 0.0f && s[2] == 0.0f);
    for (auto &p : v) { p.p[0] -= 0.04f; p.p[1] -= 0.39f; p.p[2] += 0.57f; }  // the lock follows another part
    CHECK(a.shift(v, s) && std::fabs(s[0] + 0.04f) < 1e-5f && std::fabs(s[1] + 0.39f) < 1e-5f && std::fabs(s[2] - 0.57f) < 1e-5f);
    v.pop_back();
    CHECK(!a.shift(v, s));
}

TEST(rear_cam_hooklift_place_on_every_entry) {
    // Recorded: the lock part's place against the game camera (right, up, back) on three entries; the camera's place as set.
    const float lock[3][3] = {{0.00f, -1.18f, -0.11f}, {-0.39f, 0.42f, 0.86f}, {0.04f, -0.79f, -0.68f}};
    const float part[3][3] = {{0.04f, 0.39f, -0.57f}, {0.43f, -1.20f, -1.55f}, {0.0f, 0.0f, 0.0f}};  // part 36 against it
    rearcam::CabAnchor a;
    a.model = 7; a.count = 37; a.index = 36;
    a.ref[0] = 0.43f; a.ref[1] = -1.20f; a.ref[2] = -1.55f;
    for (int e = 0; e < 3; e++) {
        std::vector<rearcam::RearPart> v(37);
        for (auto &q : v) q = {};
        for (int k = 0; k < 3; k++) v[36].p[k] = part[e][k];
        float s[3];
        CHECK(a.shift(v, s));
        const float kept[3] = {1.0f, -2.0f, 6.2f}, want[3] = {0.61f, -1.58f, 7.06f};  // on the centre line, above the axles (-2.12)
        for (int k = 0; k < 3; k++) CHECK(std::fabs(lock[e][k] + kept[k] + s[k] - want[k]) < 0.08f);
    }
    std::vector<rearcam::RearPart> v(2);
    for (auto &q : v) q = {};
    v[1].p[1] = -1.45f;
    CHECK(std::fabs(rearcam::lowestPlace(v) + 1.30f) < 1e-5f);
    CHECK(rearcam::lowestPlace({}) < -1e6f);
}

TEST(rear_cam_default_vehicles) {
    int n = 0;
    for (const char *d : rearcam::kDefaultCabs) {
        n++;
        float v[21];
        int at = 0, used = 0, commas = 0, points = 0;
        const char *p = d;
        for (; at < 21 && std::sscanf(p, "%f%n", &v[at], &used) == 1; at++) p += used + (p[used] == ',' ? 1 : 0);
        CHECK(at == 21);
        CHECK(v[0] > 0.0f && v[0] < 15.0f && v[5] > 60.0f && v[5] <= 150.0f && v[10] > 0.05f && v[11] > 0.05f);
        const float q = v[17] * v[17] + v[18] * v[18] + v[19] * v[19] + v[20] * v[20];
        CHECK(std::fabs(q - 1.0f) < 1e-3f);
        for (const char *c = d; *c; c++) { if (*c == ';') points++; if (*c == ',') commas++; }
        CHECK(points >= 6 && commas == 21 + 2 * points);
    }
    CHECK(n == 6);
}
