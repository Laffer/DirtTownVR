#include "test.h"
#include "mod/camera_block.h"
#include "mod/mathutil.h"
#include <vector>

using namespace dtvr;

// A scene-constants block the way the game writes it, for a camera turned by yaw and pitch (degrees).
static std::vector<float> gameBlock(float yawDeg, float pitchDeg) {
    std::vector<float> f(kCamMax / 4, 0.0f);
    const float y = yawDeg * 3.14159265f / 180.0f;
    const float p = pitchDeg * 3.14159265f / 180.0f;
    const float fwd[3] = {std::sin(y) * std::cos(p), std::sin(p), -std::cos(y) * std::cos(p)};
    const float right[3] = {std::cos(y), 0.0f, std::sin(y)};
    const float back[3] = {-fwd[0], -fwd[1], -fwd[2]};
    const float up[3] = {back[1] * right[2] - back[2] * right[1], back[2] * right[0] - back[0] * right[2],
                         back[0] * right[1] - back[1] * right[0]};  // up = back x right
    for (int k = 0; k < 3; k++) {
        f[48 + 4 * k] = right[k];
        f[49 + 4 * k] = up[k];
        f[50 + 4 * k] = back[k];
    }
    f[3] = fwd[0];
    f[7] = fwd[1];
    f[11] = fwd[2];  // M's w row: the forward direction
    f[5] = 1.0f / std::tan(0.5f * 70.0f * 3.14159265f / 180.0f);
    f[63] = 1.0f;
    f[64] = 10.0f;
    f[65] = 2.0f;
    f[66] = -5.0f;
    return f;
}

TEST(camera_block_fixture_is_a_camera) {  // level and facing -z: right +x, up +y
    const std::vector<float> f = gameBlock(0.0f, 0.0f);
    CHECK_NEAR(f[48], 1.0f, 1e-6);
    CHECK_NEAR(f[53], 1.0f, 1e-6);
    CHECK_NEAR(f[58], 1.0f, 1e-6);
}

TEST(camera_block_sizes) {
    CHECK(isCamLen(1744));  // demo
    CHECK(isCamLen(2128));  // full game
    CHECK(!isCamLen(240));
    CHECK(!isCamLen(0));
}

TEST(camera_block_recognised_at_any_angle) {
    for (int yaw = -180; yaw <= 180; yaw += 30) {
        for (int pitch = -80; pitch <= 80; pitch += 20) {
            CHECK(isCameraBlock(gameBlock(static_cast<float>(yaw), static_cast<float>(pitch)).data()));
        }
    }
}

TEST(camera_block_rejects_other_data) {
    std::vector<float> f = gameBlock(20.0f, -10.0f);
    f[63] = 0.5f;
    CHECK(!isCameraBlock(f.data()));
    f = gameBlock(20.0f, -10.0f);
    f[51] = 0.3f;  // the rotation's 4th value must be 0
    CHECK(!isCameraBlock(f.data()));
    f = gameBlock(20.0f, -10.0f);
    f[48] *= 1.5f;  // not a rotation any more
    CHECK(!isCameraBlock(f.data()));
    f = gameBlock(20.0f, -10.0f);
    f[3] = -f[3];  // M looks the other way
    CHECK(!isCameraBlock(f.data()));
    const std::vector<float> zeros(kCamMax / 4, 0.0f);
    CHECK(!isCameraBlock(zeros.data()));
}
