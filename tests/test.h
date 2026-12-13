// test.h - a minimal unit test harness (no dependencies). TEST(name) { CHECK(...); } in any tests/*.cpp file.
#pragma once
#include <cmath>
#include <cstdio>
#include <vector>

namespace test {
struct Case {
    const char *name;
    void (*fn)();
};

inline std::vector<Case> &cases() {
    static std::vector<Case> all;
    return all;
}

inline int &failures() {
    static int count = 0;
    return count;
}

struct Register {
    Register(const char *name, void (*body)()) {
        cases().push_back({name, body});
    }
};

// The checks are functions rather than branches in the macros, so the lint measures a test's own complexity, not the
// harness's.
inline void check(bool passed, const char *file, int line, const char *condition) {
    if (!passed) {
        std::printf("  %s:%d: CHECK(%s) failed\n", file, line, condition);
        ++failures();
    }
}

inline void checkNear(double actual, double expected, double tolerance, const char *file, int line,
                      const char *actualText, const char *expectedText) {
    if (!(std::fabs(actual - expected) <= tolerance)) {
        std::printf("  %s:%d: CHECK_NEAR(%s, %s) failed: %g vs %g\n", file, line, actualText, expectedText, actual,
                    expected);
        ++failures();
    }
}
}  // namespace test

#define TEST(name)                                                                                                     \
    static void name();                                                                                                \
    static const test::Register name##_register(#name, name);                                                          \
    static void name()

#define CHECK(cond) test::check(static_cast<bool>(cond), __FILE__, __LINE__, #cond)

// The values go through constants: the expected values are the test's data, which readability-magic-numbers accepts in
// a constant's initialiser.
#define CHECK_NEAR(actual, expected, tolerance)                                                                        \
    do {                                                                                                               \
        const double actualValue = (actual);                                                                           \
        const double expectedValue = (expected);                                                                       \
        const double toleranceValue = (tolerance);                                                                     \
        test::checkNear(actualValue, expectedValue, toleranceValue, __FILE__, __LINE__, #actual, #expected);           \
    } while (false)
