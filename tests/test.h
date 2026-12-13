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
    static std::vector<Case> c;
    return c;
}

inline int &failures() {
    static int f = 0;
    return f;
}

struct Register {
    Register(const char *n, void (*f)()) {
        cases().push_back({n, f});
    }
};
}  // namespace test

#define TEST(name)                                                                                                     \
    static void name();                                                                                                \
    static test::Register name##_register(#name, name);                                                                \
    static void name()

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            std::printf("  %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond);                                     \
            ++test::failures();                                                                                        \
        }                                                                                                              \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                                                          \
    do {                                                                                                               \
        const double a_ = (a), b_ = (b);                                                                               \
        if (!(std::fabs(a_ - b_) <= (eps))) {                                                                          \
            std::printf("  %s:%d: CHECK_NEAR(%s, %s) failed: %g vs %g\n", __FILE__, __LINE__, #a, #b, a_, b_);         \
            ++test::failures();                                                                                        \
        }                                                                                                              \
    } while (0)
