#include "test.h"

int main() {
    int failedCases = 0;
    for (const test::Case &c : test::cases()) {
        const int before = test::failures();
        c.fn();
        const bool ok = test::failures() == before;
        if (!ok) {
            failedCases++;
        }
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", c.name);
    }
    std::printf("%d of %d tests passed\n", (int)test::cases().size() - failedCases, (int)test::cases().size());
    return failedCases ? 1 : 0;
}
