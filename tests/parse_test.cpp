// parse_test.cpp - tests for src/common/parse.h.
#include "test.h"
#include "common/parse.h"

using dtvr::parseFloat;
using dtvr::parseList;
using dtvr::parseLong;

namespace {
constexpr double kTolerance = 1e-6;      // well under the float precision of the values parsed here
constexpr double kTinyTolerance = 1e-9;  // for 0.001, where 1e-6 would hide a wrong exponent
}  // namespace

TEST(parse_long_whole_numbers_only) {
    CHECK(parseLong("42", -1) == 42);
    CHECK(parseLong("  -7 ", 0) == -7);
    CHECK(parseLong("", 5) == 5);
    CHECK(parseLong("12x", 5) == 5);
    CHECK(parseLong("x12", 5) == 5);
    CHECK(parseLong(nullptr, 5) == 5);
    CHECK(parseLong("99999999999999999999", 5) == 5);
}

TEST(parse_float_whole_numbers_only) {
    CHECK_NEAR(parseFloat("1.5", 0.0f), 1.5, kTolerance);
    CHECK_NEAR(parseFloat(" -0.25 ", 0.0f), -0.25, kTolerance);
    CHECK_NEAR(parseFloat("1e-3", 0.0f), 0.001, kTinyTolerance);
    CHECK_NEAR(parseFloat("1.5abc", 9.0f), 9.0, kTolerance);
    CHECK_NEAR(parseFloat("", 9.0f), 9.0, kTolerance);
}

TEST(parse_list_reads_until_the_first_non_number) {
    float floats[8] = {};
    const char *rest = nullptr;
    CHECK(parseList("1,2.5, -3;4,5,6", ',', floats, 8, &rest) == 3);
    CHECK_NEAR(floats[1], 2.5, kTolerance);
    CHECK_NEAR(floats[2], -3.0, kTolerance);
    CHECK(*rest == ';');
    int ints[3] = {-1, -1, -1};
    CHECK(parseList("4,x,6", ',', ints, 3) == 1);
    CHECK(ints[0] == 4 && ints[1] == -1);
    CHECK(parseList("", ',', ints, 3) == 0);
    CHECK(parseList("1,2,3,4", ',', ints, 3) == 3);
    int brightness = 0;
    CHECK(parseList("128,128", ',', &brightness, 1) == 1 && brightness == 128);
}
