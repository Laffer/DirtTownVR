// air_test.cpp - tests for the parts of src/air.h that need no graphics card.
#include "air.h"
#include "test.h"

#include <vector>

static std::vector<float> camBlock() {
    std::vector<float> c(532, 0.0f);
    c[16] = 1.2f; c[21] = 0.9f; c[30] = 1.0f;                                  // rays
    c[64] = 25.0f; c[65] = 11.0f; c[66] = 141.0f; c[70] = 3600.0f;             // place, time
    c[72] = 0.83f; c[73] = 0.39f; c[74] = 0.38f;                               // sun
    c[84] = 0.80f; c[92] = 1.0f; c[93] = 0.95f; c[94] = 0.80f;
    c[120] = 0.93f; c[123] = 0.36f; c[124] = 0.60f; c[127] = 0.055f;
    c[128] = 320.0f; c[129] = 260.0f; c[130] = 6.0f; c[131] = 2.0f;            // clouds
    c[328] = c[329] = c[330] = 1.0f;
    c[396] = 0.667f; c[404] = 0.0014f; c[420] = 1.0f; c[423] = 0.333f;
    return c;
}

TEST(air_params_follow_the_game) {
    const auto c = camBlock();
    const float off[3] = {0.03f, 0.0f, 0.0f};
    air::Settings s;
    CHECK(!s.any());  // off unless asked for
    s.clouds = s.fog = true;
    const air::Params p = air::makeParams(c.data(), off, s, 9.0f, true);
    CHECK(p.cam[0] == 25.0f && p.cam[3] == 3600.0f && p.off[0] == 0.03f && p.off[3] == 1.0f);
    CHECK(p.cld[0] == 320.0f && std::fabs(p.cld[2] - 0.36f) < 1e-6f && p.cld[3] == 1.0f && p.cld2[2] == 6.0f);
    CHECK(p.fog[2] == 9.0f && std::fabs(p.fog[0] * s.fogSight - 3.0f) < 1e-5f && p.farVP[0] == 0.0014f && p.shFar[3] == 0.333f);
    CHECK(std::fabs(p.sunDir[0] * p.sunDir[0] + p.sunDir[1] * p.sunDir[1] + p.sunDir[2] * p.sunDir[2] - 1.0f) < 1e-5f);
}

TEST(air_cloud_amount_stays_in_range_and_can_clear_the_sky) {
    auto c = camBlock();
    const float off[3] = {0, 0, 0};
    air::Settings s;
    s.clouds = true;
    s.cloudAmount = -50.0f;
    CHECK(air::makeParams(c.data(), off, s, 0.0f, false).cld[3] == 0.0f);
    c[123] = 0.9f;
    s.cloudAmount = 50.0f;
    CHECK(air::makeParams(c.data(), off, s, 0.0f, false).cld[2] == 1.0f);
}

TEST(air_no_sun_from_below_the_ground) {
    auto c = camBlock();
    c[73] = -0.4f;
    const float off[3] = {0, 0, 0};
    const air::Params p = air::makeParams(c.data(), off, air::Settings(), 0.0f, true);
    CHECK(p.sunCol[0] == 0.0f && p.sunCol[1] == 0.0f);
}

TEST(air_fog_ground_moves_slowly_and_follows_a_new_site) {
    air::Base b;
    CHECK(b.step(12.0f, 0.0f) == 10.0f);
    const float y = b.step(17.0f, 0.011f);  // climbing a bank
    CHECK(y > 10.0f && y < 10.01f);
    CHECK(b.step(300.0f, 0.011f) == 298.0f);  // another site
}

TEST(air_noise_repeats_without_a_seam) {
    for (float t : {0.1f, 1.7f, 3.4f}) {
        CHECK(std::fabs(air::nValue(3.9999f, t, t, 4, 1) - air::nValue(0.0f, t, t, 4, 1)) < 1e-2f);
        CHECK(std::fabs(air::nCell(t, 3.9999f, t, 4, 11) - air::nCell(t, 0.0f, t, 4, 11)) < 1e-2f);
    }
}
