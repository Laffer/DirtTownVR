// parse_test.cpp - tests for src/common/parse.h.
#include "test.h"
#include "common/parse.h"

using dtvr::parseFloat;
using dtvr::parseList;
using dtvr::parseLong;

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
    CHECK_NEAR(parseFloat("1.5", 0.0f), 1.5, 1e-6);
    CHECK_NEAR(parseFloat(" -0.25 ", 0.0f), -0.25, 1e-6);
    CHECK_NEAR(parseFloat("1e-3", 0.0f), 0.001, 1e-9);
    CHECK_NEAR(parseFloat("1.5abc", 9.0f), 9.0, 1e-6);
    CHECK_NEAR(parseFloat("", 9.0f), 9.0, 1e-6);
}

TEST(parse_list_reads_until_the_first_non_number) {
    float f[8] = {};
    const char *rest = nullptr;
    CHECK(parseList("1,2.5, -3;4,5,6", ',', f, 8, &rest) == 3);
    CHECK_NEAR(f[1], 2.5, 1e-6);
    CHECK_NEAR(f[2], -3.0, 1e-6);
    CHECK(*rest == ';');
    int v[3] = {-1, -1, -1};
    CHECK(parseList("4,x,6", ',', v, 3) == 1);
    CHECK(v[0] == 4 && v[1] == -1);
    CHECK(parseList("", ',', v, 3) == 0);
    CHECK(parseList("1,2,3,4", ',', v, 3) == 3);
    int br = 0;
    CHECK(parseList("128,128", ',', &br, 1) == 1 && br == 128);
}
