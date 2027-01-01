// air_test.cpp - tests for the parts of src/air.h that need no graphics card.
#include "air.h"
#include "tree.h"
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
    s.cloudAmount = 0.0f;
    s.cloudThick = 150.0f;
    CHECK(!s.clouds);  // off unless asked for
    s.clouds = true;
    const air::Params p = air::makeParams(c.data(), off, s, true);
    CHECK(p.cam[0] == 25.0f && p.cam[3] == 3600.0f && p.off[0] == 0.03f && p.off[3] == 1.0f);
    CHECK(p.cld[0] == 320.0f && std::fabs(p.cld[2] - 0.36f) < 1e-6f && p.cld[3] == 1.0f && p.cld2[2] == 6.0f);
    CHECK(p.farVP[0] == 0.0014f && p.shFar[3] == 0.333f);
    CHECK(std::fabs(p.sunDir[0] * p.sunDir[0] + p.sunDir[1] * p.sunDir[1] + p.sunDir[2] * p.sunDir[2] - 1.0f) < 1e-5f);
}

TEST(cloud_contrast_darkens_shade_brightens_sun_and_spares_the_games_own_clouds) {
    std::vector<float> cam(532, 1.0f);
    const float off[3] = {0, 0, 0};
    air::Settings s;
    s.clouds = true; s.cloudContrast = 0.0f;
    const air::Params none = air::makeParams(cam.data(), off, s, false);
    CHECK(none.lit[0] == 1.0f && none.shade[0] == 1.0f && none.shade[3] == 0.0f);
    s.cloudContrast = 2.0f;
    const air::Params most = air::makeParams(cam.data(), off, s, false);
    CHECK(most.lit[0] > 1.1f && most.shade[0] > 0.3f && most.shade[0] < 0.6f && most.shade[3] == 2.0f);
    s.clouds = false;
    const air::Params flat = air::makeParams(cam.data(), off, s, false);
    CHECK(flat.lit[0] == 1.0f && flat.shade[0] == 1.0f && flat.shade[3] == 0.0f);
}

TEST(air_cloud_amount_stays_in_range_and_can_clear_the_sky) {
    auto c = camBlock();
    const float off[3] = {0, 0, 0};
    air::Settings s;
    s.clouds = true;
    s.cloudAmount = -50.0f;
    CHECK(air::makeParams(c.data(), off, s, false).cld[3] == 0.0f);
    c[123] = 0.9f;
    s.cloudAmount = 50.0f;
    CHECK(air::makeParams(c.data(), off, s, false).cld[2] == 1.0f);
}

TEST(air_no_sun_from_below_the_ground) {
    auto c = camBlock();
    c[73] = -0.4f;
    const float off[3] = {0, 0, 0};
    const air::Params p = air::makeParams(c.data(), off, air::Settings(), true);
    CHECK(p.sunCol[0] == 0.0f && p.sunCol[1] == 0.0f);
}

TEST(water_ray_back_to_the_picture) {
    auto c = camBlock();
    c[16] = 1.1f; c[17] = 0.1f; c[18] = -0.3f; c[20] = 0.05f; c[21] = 0.9f; c[22] = 0.2f; c[28] = 0.2f; c[29] = -0.35f; c[30] = 0.95f;  // an off-centre eye, head tilted
    const float off[3] = {0, 0, 0};
    air::Settings s;
    s.water = true;
    const air::Params p = air::makeParams(c.data(), off, s, true);
    const float z = 7.0f, x = 0.3f, y = -0.6f;  // place in the picture and distance
    float q[3], r[3] = {0, 0, 0};
    for (int i = 0; i < 3; i++) q[i] = z * (p.rayC[i] + x * p.rayX[i] + y * p.rayY[i]);
    for (int i = 0; i < 3; i++) { r[0] += p.invX[i] * q[i]; r[1] += p.invY[i] * q[i]; r[2] += p.invZ[i] * q[i]; }
    CHECK(std::fabs(r[0] / r[2] - x) < 1e-4f && std::fabs(r[1] / r[2] - y) < 1e-4f && std::fabs(r[2] - z) < 1e-3f);
    s.water = false;
    CHECK(air::makeParams(c.data(), off, s, true).wat[2] == 0.0f);
}

TEST(water_mirrors_the_clouds_that_are_shown) {
    auto c = camBlock();
    const float off[3] = {0, 0, 0};
    air::Settings s;
    CHECK(air::makeParams(c.data(), off, s, true).cld3[2] == 1.0f);  // the game's
    s.clouds = true;
    CHECK(air::makeParams(c.data(), off, s, true).cld3[2] == 2.0f);  // ours
    s.cloudAmount = -50.0f;
    CHECK(air::makeParams(c.data(), off, s, true).cld3[2] == 0.0f);  // cleared sky
}

TEST(air_noise_repeats_without_a_seam) {
    for (float t : {0.1f, 1.7f, 3.4f}) {
        CHECK(std::fabs(air::nValue(3.9999f, t, t, 4, 1) - air::nValue(0.0f, t, t, 4, 1)) < 1e-2f);
        CHECK(std::fabs(air::nCell(t, 3.9999f, t, 4, 11) - air::nCell(t, 0.0f, t, 4, 11)) < 1e-2f);
    }
}

TEST(water_mark_keeps_the_distance_and_leaves_blended_targets_alone) {
    SDL_GPUColorTargetDescription t{};
    t.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    CHECK(air::markWater(t) && t.blend_state.src_alpha_blendfactor == SDL_GPU_BLENDFACTOR_ONE && t.blend_state.dst_color_blendfactor == SDL_GPU_BLENDFACTOR_ZERO);
    CHECK(!air::markWater(t));  // blends already
    CHECK(std::fabs(0.4f * air::kWaterMark.r - 0.36f) < 1e-6f);  // fs isWater
}

TEST(water_murk_hides_the_bed_and_zero_is_the_games) {
    std::vector<float> c(532, 0.0f);
    c[air::kWaterSight] = 2.5f; c[air::kWaterLeast] = 0.35f;
    auto opacity = [&](float m, float depth) {
        std::vector<float> b = c;
        air::murkWater(b.data(), m);
        return b[air::kWaterLeast] + (1.0f - b[air::kWaterLeast]) * (1.0f - std::exp(-depth / b[air::kWaterSight]));
    };
    CHECK(std::fabs(opacity(0.0f, 0.3f) - 0.4235f) < 1e-3f);
    CHECK(opacity(0.5f, 0.3f) > 0.68f && opacity(0.5f, 1.0f) > 0.84f);
    CHECK(opacity(1.0f, 0.3f) > opacity(0.5f, 0.3f) && opacity(1.0f, 5.0f) <= 1.0f);
}

TEST(look_marks_can_be_told_apart_and_leave_the_ink_lines) {
    const float ground = 0.4f * air::kGroundMark.r, water = 0.4f * air::kWaterMark.r;
    CHECK(std::fabs(ground - 0.38f) < 0.001f && ground - water > 0.014f && 0.4f - ground > 0.006f);  // isGround, isWater, unmarked
    for (int level = 1; level <= 4; level++) CHECK(std::lround(((1.0f + 0.5f * level) * air::kGroundMark.r - 1.0f) * 2.0f) == level);  // a selection stays one
    // machines, trees, grass: in the alpha alone, so that every length the game writes (its ink) is left as it is
    const SDL_FColor k[4] = {air::kMachineMark, air::kTreeMark, air::kGrassMark, air::kNoMark};
    for (int i = 0; i < 4; i++) {
        CHECK(k[i].r == 1.0f && k[i].g == 1.0f && k[i].b == 1.0f);
        for (int j = 0; j < i; j++) CHECK(std::fabs(k[i].a - k[j].a) > 0.2f);
    }
    SDL_GPUColorTargetDescription t{};
    t.format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    CHECK(air::markKind(t) && t.blend_state.src_color_blendfactor == SDL_GPU_BLENDFACTOR_ONE && t.blend_state.dst_color_blendfactor == SDL_GPU_BLENDFACTOR_ZERO && t.blend_state.dst_alpha_blendfactor == SDL_GPU_BLENDFACTOR_ZERO);
    CHECK(!air::markKind(t));  // blends already
}

TEST(grass_height_and_sway_scale_the_games_own) {
    std::vector<float> c(532, 0.0f);
    for (int i = 0; i < 532; i++) c[i] = (float)i;
    std::vector<float> b = c;
    air::grassBlock(b.data(), 1.0f, 1.0f);
    CHECK(b == c);
    air::grassBlock(b.data(), 1.5f, 0.0f);
    CHECK(b[39 * 4 + 1] == 157 * 1.5f && b[39 * 4 + 3] == 0.0f);
    b[157] = c[157]; b[159] = c[159];
    CHECK(b == c);
}

TEST(tree_shaders_replace_only_the_ones_they_were_written_after) {
    CHECK(tree::kSway == 62 * 4 + 1 && tree::hash("a", 1) == 0xaf63dc4c8601ec8cull);
    std::vector<unsigned char> any(12632, 7);
    CHECK(!tree::replacement(any.data(), any.size()).code && !tree::replacement(any.data(), 9124).code && !tree::replacement(any.data(), 100).code);
}

TEST(looks_each_have_an_off_switch) {
    air::Settings s;
    s.clouds = s.water = false;
    CHECK(s.looks() && s.any());
    s.shore = s.detail = s.shine = s.leaf = s.patches = 0.0f;
    CHECK(!s.looks() && !s.any());
    for (float *v : {&s.shore, &s.detail, &s.shine, &s.leaf, &s.patches}) { *v = 0.1f; CHECK(s.looks() && s.any()); *v = 0.0f; }
}

TEST(distances_are_from_the_eye_not_the_games_camera) {
    // the eye turned (yaw 0.6, pitch 0.4) and moved off the game's camera; the distance as terrain_fs and the others write it
    const float cy = std::cos(0.6f), sy = std::sin(0.6f), cp = std::cos(0.4f), sp = std::sin(0.4f);
    const float V[3][3] = {{cy, 0, -sy}, {sy * sp, cp, cy * sp}, {sy * cp, -sp, cy * cp}};
    const float off[3] = {0.4f, -0.3f, 2.1f}, at[3] = {-3.0f, -1.7f, -6.0f};
    float t[3], cam[532] = {}, want = 0.0f;
    for (int i = 0; i < 3; i++) t[i] = -(V[i][0] * off[0] + V[i][1] * off[1] + V[i][2] * off[2]);
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) cam[48 + 4 * j + i] = V[i][j];
    auto written = [&] { return -(cam[50] * at[0] + cam[54] * at[1] + cam[58] * at[2] + cam[62]); };
    for (int j = 0; j < 3; j++) want -= V[2][j] * (at[j] - off[j]);
    CHECK(std::fabs(written() - want) > 1.0f);  // the fault: the ground slid by this much
    air::eyeDistance(cam, t);
    CHECK(std::fabs(written() - want) < 1e-4f);
}

TEST(graphics_master_switch_turns_everything_off) {
    air::Settings s;
    s.clouds = s.water = true;
    CHECK(s.any());
    s.graphics = false;
    CHECK(!s.any());
}

TEST(graphics_switches_keep_the_numbers_and_give_the_games_own) {
    air::Settings s;
    s.clouds = true;
    s.cloudAmount = 20.0f; s.shine = 0.7f; s.grassTall = 1.6f; s.treeSway = 2.0f; s.cloudLayers = 3;
    for (int w = 0; w < air::Settings::kSwitches; w++) { CHECK(s.isOn(w)); s.turn(w, false); CHECK(!s.isOn(w)); }
    const air::Settings a = s.active();
    CHECK(a.cloudAmount == 0.0f && a.shine == 0.0f && a.grassTall == 1.0f && a.treeSway == 0.0f && a.cloudLayers == 1 && a.mirror == 0.0f && a.murk == 0.0f && !s.looks());
    for (int w = 0; w < air::Settings::kSwitches; w++) s.turn(w, true);
    CHECK(s.off == 0 && s.active().shine == 0.7f && s.active().grassTall == 1.6f && s.active().cloudAmount == 20.0f && s.looks());
}

TEST(cloud_shadows_follow_our_clouds_and_the_clouds_do_not_grow_twice) {
    auto c = camBlock();
    c[air::kCloudDark] = 0.35f;
    const float off[3] = {0, 0, 0};
    air::Settings s;
    auto b = c;
    air::cloudLight(b.data(), s);  // the game's flat clouds: its own shadows
    CHECK(b == c);
    s.clouds = true; s.cloudAmount = 20.0f; s.cloudShadow = 0.8f;
    air::cloudLight(b.data(), s.active());
    CHECK(b[air::kCloudDark] == 0.8f && std::fabs(b[air::kCloudShare] - 0.56f) < 1e-5f);
    const air::Params p = air::makeParams(b.data(), off, s, true, true), q = air::makeParams(c.data(), off, s, true);
    CHECK(std::fabs(p.cld[2] - 0.56f) < 1e-5f && std::fabs(q.cld[2] - p.cld[2]) < 1e-5f && p.sunCol[3] == 0.8f && q.sunCol[3] == 0.8f);
    s.turn(air::Settings::kShadow, false);  // off: as dark as the game has them
    b = c;
    air::cloudLight(b.data(), s.active());
    CHECK(b[air::kCloudDark] == 0.35f);
    s.graphics = false;
    b = c;
    air::cloudLight(b.data(), s.active());
    CHECK(b == c);
}

TEST(rain_is_told_from_snow_and_fades_with_the_game) {
    float b[20] = {};
    b[0] = 24.0f; b[1] = 12.0f; b[2] = 9.0f; b[7] = 0.5f; b[11] = 0.4f;
    air::Rain r;
    auto run = [&](unsigned n, int frames) { for (int i = 0; i < frames; i++) { if (n) r.drawn(b, n); r.frame(1.0f / 90.0f); } };
    run(8000, 400);
    CHECK(r.now > 0.98f && r.most == 8000.0f);
    run(4000, 400);
    CHECK(std::fabs(r.now - 0.5f) < 0.02f);  // a quarter of the rainfall
    run(0, 400);
    CHECK(r.now == 0.0f);
    b[11] = 0.0f;  // snow: no streaks
    run(8000, 400);
    CHECK(r.now == 0.0f);
    air::Settings s;
    s.water = true;
    const float off[3] = {0, 0, 0};
    CHECK(air::makeParams(camBlock().data(), off, s, true).look[1] == s.rain && s.rain > 0.0f);
    s.turn(air::Settings::kRain, false);
    CHECK(air::makeParams(camBlock().data(), off, s, true).look[1] == 0.0f);
}

TEST(the_sky_picture_is_kept_while_driving_and_drawn_anew_after_a_jump) {
    const float a[4] = {100.0f, 10.0f, 50.0f, 3600.0f}, drive[4] = {115.0f, 11.0f, 50.0f, 3600.7f}, away[4] = {400.0f, 10.0f, 50.0f, 3600.0f}, later[4] = {100.0f, 10.0f, 50.0f, 3700.0f};
    CHECK(!air::domeFar(a, a) && !air::domeFar(a, drive));
    CHECK(air::domeFar(a, away) && air::domeFar(a, later) && air::domeFar(later, a));
    const float bad[4] = {std::nanf(""), 0.0f, 0.0f, 0.0f};
    CHECK(air::domeFar(bad, a));
    for (int q = 0; q < 3; q++) CHECK(air::domeSize(q) % air::domeFrames(q) == 0);
}
