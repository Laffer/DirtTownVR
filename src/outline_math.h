// v1.1.6: width of the game's black outlines in VR.
// The game's outline pass draws its lines a fixed share of the picture height wide (1.3 px per 1000 rows) and looks for the edge of a
// highlighted object at 8 points on a circle of twice that width. The headset shows a much taller view than the monitor, so every
// object covers fewer rows while the line stays as wide; a thin object (a grade stick) is then narrower than the circle and its
// outline falls apart into loose copies. Scaling the width with the view keeps the line as wide against the objects as on a monitor.
#pragma once
#include <cmath>

namespace outline {
constexpr float kMonitorScale = 1.921f;  // 1 / tan(half of 55 degrees): the game's own vertical view on foot
constexpr int kFloat = 100;              // outline.x in the camera block (byte 400)

// viewScale: 1 / tan(half the vertical view) the eye is rendered with; pct: 100 = as on a monitor. Never wider than the game's own.
inline float factor(float viewScale, int pct) {
    if (!(viewScale > 0.01f)) return 1.0f;
    const float k = viewScale / kMonitorScale * (float)pct / 100.0f;
    return k < 1.0f ? k : 1.0f;
}
// own: the width the game asked for, in pixels. At least one pixel, or lines would drop out between the samples.
inline float width(float own, float viewScale, int pct) {
    if (!(own > 1.0f) || !(own < 50.0f)) return own;  // already a single pixel, or not a width
    const float w = own * factor(viewScale, pct);
    return w > 1.0f ? w : 1.0f;
}
}  // namespace outline
