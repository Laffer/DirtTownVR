// Width of the game's outlines in VR.
#include <cmath>
#include "outline_math.h"
#include "test.h"

namespace {
// The game's ring: which pixels along a line across a stick `stick` pixels wide are dark, with taps at 2 * width to both sides.
// True when there is a gap between the stick and its outline.
bool gap(float stick, float width) {
    const float r = 2.0f * width, h = stick * 0.5f;
    const float x = h + 0.01f;  // just outside the stick
    return std::fabs(x - r) > h && std::fabs(x + r) > h;
}
}  // namespace

TEST(outline_matches_the_monitor) {
    // a 3 cm stick at 4 m: whole on a 1080p monitor (55 degrees), so it has to be whole in the headset (105 degrees) too
    const float tanMon = std::tan(27.5f / 57.29578f), tanVr = std::tan(52.5f / 57.29578f);
    for (float dist = 1.0f; dist < 8.0f; dist += 0.5f) {
        const float mon = 0.03f / dist * 1080.0f / (2.0f * tanMon);
        CHECK(!gap(mon, 1.3f * 1.08f));
        for (float h : {2292.0f, 3380.0f}) {
            const float vr = 0.03f / dist * h / (2.0f * tanVr), own = 1.3f * h / 1000.0f;
            CHECK(!gap(vr, outline::width(own, 1.0f / tanVr, 100)));
            if (dist > 6.0f) CHECK(gap(vr, own));  // what it did before
        }
    }
}

TEST(outline_limits) {
    CHECK(outline::width(2.98f, 0.78f, 100) < 1.3f);
    CHECK(outline::width(2.98f, 0.78f, 100) >= 1.0f);
    CHECK(outline::width(2.98f, 0.78f, 300) == 2.98f);   // never wider than the game's own
    CHECK(outline::width(1.4f, 0.78f, 50) == 1.0f);      // at least a pixel
    CHECK(outline::width(0.0f, 0.78f, 100) == 0.0f);     // outlines switched off stay off
    CHECK(outline::width(1.0f, 0.78f, 100) == 1.0f);
    CHECK(outline::width(2.98f, 0.0f, 100) == 2.98f);    // no view yet
}
