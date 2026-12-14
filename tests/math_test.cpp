#include "test.h"
#include "mod/history.h"
#include "mod/mathutil.h"

using namespace dtvr;

static const float kDeg = 3.14159265f / 180.0f;

static void axisAngle(float x, float y, float z, float deg, float q[4]) {
    const float s = std::sin(deg * kDeg * 0.5f);
    q[0] = x * s;
    q[1] = y * s;
    q[2] = z * s;
    q[3] = std::cos(deg * kDeg * 0.5f);
}

static bool sameMat(const float *a, const float *b, float eps = 1e-5f) {
    for (int i = 0; i < 9; i++) {
        if (std::fabs(a[i] - b[i]) > eps) {
            return false;
        }
    }
    return true;
}

static bool sameRotation(const float *qa, const float *qb, float eps = 1e-5f) {  // q and -q are the same rotation
    const float d = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3];
    return std::fabs(std::fabs(d) - 1.0f) < eps;
}

TEST(math_small_helpers) {
    CHECK(nearf(1.0f, 1.0005f));
    CHECK(!nearf(1.0f, 1.01f));
    CHECK(clampf(5.0f, 0.0f, 1.0f) == 1.0f);
    CHECK(clampf(-5.0f, 0.0f, 1.0f) == 0.0f);
    CHECK(clampf(0.5f, 0.0f, 1.0f) == 0.5f);
    CHECK_NEAR(wrapPi(270.0f * kDeg), -90.0f * kDeg, 1e-5);
    CHECK_NEAR(wrapPi(-270.0f * kDeg), 90.0f * kDeg, 1e-5);
    CHECK_NEAR(wrapPi(45.0f * kDeg), 45.0f * kDeg, 1e-6);
}

TEST(math_hash64) {
    CHECK(hash64("", 0) == 1469598103934665603ull);  // the start value
    CHECK(hash64("a", 1) == ((1469598103934665603ull ^ 'a') * 1099511628211ull));
    CHECK(hash64("abc", 3) == hash64("abc", 3));
    CHECK(hash64("abc", 3) != hash64("acb", 3));
}

TEST(math_quat_to_mat) {
    const float id[4] = {0, 0, 0, 1};
    float m[9];
    quatToMat(id, m);
    const float I[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    CHECK(sameMat(m, I));
    float q[4];
    axisAngle(0, 1, 0, 90, q);  // +90 deg about y turns x into -z
    quatToMat(q, m);
    const float R[9] = {0, 0, 1, 0, 1, 0, -1, 0, 0};
    CHECK(sameMat(m, R));
}

TEST(math_quat_mul_matches_matrix_product) {
    float a[4];
    float b[4];
    float ab[4];
    float ma[9];
    float mb[9];
    float mab[9];
    float prod[9];
    axisAngle(0, 1, 0, 30, a);
    axisAngle(0.6f, 0, 0.8f, -50, b);
    quatMul(a, b, ab);
    quatToMat(a, ma);
    quatToMat(b, mb);
    quatToMat(ab, mab);
    m3mul(ma, mb, prod);
    CHECK(sameMat(prod, mab));
}

TEST(math_mat_to_quat_round_trip_all_branches) {
    // trace > 0, and the three 180 degree turns that take the other branches
    const float axes[][4] = {{0, 1, 0, 40}, {1, 0, 0, 180}, {0, 1, 0, 180}, {0, 0, 1, 180}, {0.48f, 0.6f, 0.64f, 170}};
    for (const auto &a : axes) {
        float q[4];
        float m[9];
        float back[4];
        axisAngle(a[0], a[1], a[2], a[3], q);
        quatToMat(q, m);
        matToQuat(m, back);
        CHECK(sameRotation(q, back));
    }
}

TEST(math_transpose_inverts_rotation) {
    float q[4];
    float m[9];
    float t[9];
    float p[9];
    axisAngle(0.48f, 0.6f, 0.64f, 33, q);
    quatToMat(q, m);
    m3tr(m, t);
    m3mul(m, t, p);
    const float I[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    CHECK(sameMat(p, I));
    m3tr(m, m);  // in place
    CHECK(sameMat(m, t));
}

TEST(math_angle_between_orientations) {
    float qa[4];
    float qb[4];
    float ma[9];
    float mb[9];
    axisAngle(0, 0, 1, 10, qa);
    axisAngle(0, 0, 1, 40, qb);
    quatToMat(qa, ma);
    quatToMat(qb, mb);
    CHECK_NEAR(matAngle(ma, mb), 30.0f * kDeg, 1e-3);
    CHECK_NEAR(matAngle(ma, ma), 0.0f, 1e-3);
}

TEST(math_quat_normalize) {
    float q[4] = {0, 0, 0, 2};
    quatNormalize(q);
    CHECK_NEAR(q[3], 1.0f, 1e-6);
    float z[4] = {0, 0, 0, 0};
    quatNormalize(z);  // degenerate: identity
    CHECK(z[0] == 0 && z[1] == 0 && z[2] == 0 && z[3] == 1);
}

TEST(math_soft_limit) {
    CHECK(softLimit(10.0f, 60.0f) == 10.0f);  // linear below 70 %
    CHECK(softLimit(-42.0f, 60.0f) == -42.0f);
    const float a = softLimit(50.0f, 60.0f);
    const float b = softLimit(100.0f, 60.0f);
    const float c = softLimit(1000.0f, 60.0f);
    CHECK(a > 42.0f && a < b && b < c && c <= 60.0f);  // eases toward the limit, never past it
    CHECK(softLimit(-100.0f, 60.0f) == -b);
}

TEST(history_push_and_interpolate) {
    float h[HN];
    histFill(h, 0.0f);
    histPush(h, 1.0f);
    histPush(h, 2.0f);
    histPush(h, 3.0f);  // h = 3, 2, 1, 0, ...
    CHECK(histAt(h, 0.0f) == 3.0f);
    CHECK(histAt(h, 1.0f) == 2.0f);
    CHECK_NEAR(histAt(h, 1.5f), 1.5f, 1e-6);
    CHECK(histAt(h, -4.0f) == 3.0f);            // clamped to now
    CHECK_NEAR(histAt(h, 100.0f), 0.0f, 1e-6);  // clamped to the oldest
    histScale(h, 2.0f);
    CHECK(histAt(h, 0.0f) == 6.0f);
}
