// aim_math.h - v1.0.28: where the game's aim ray meets the scene, from the eye's depth buffer (pure logic, unit tested).
//
// The game aims the spray can along its own camera's centre line, from its own camera's position. In the headset you see from
// somewhere else (first person: from the head, metres from the game's chase camera), so the game's crosshair on the HUD panel
// and the paint part ways more the nearer or the more sideways the target. The mod samples the ray at points spread from near
// to far, projects each into the eye it rendered, and compares the point's depth with the depth buffer there: the first point
// that lies behind the surface drawn at its pixel has passed the surface the paint lands on.
//
// The eye's projection is the mod's own (patchCameraBlockXR): column-major, input = world point minus the game camera
// position, clip z = near (constant), clip w = the view depth. So the depth buffer holds near / view depth (reversed Z, infinite
// far plane): larger is nearer, sky is 0.
#pragma once
#include <cmath>

namespace aim {

constexpr int kSamples = 64;

struct Samples {
    float dist[kSamples];     // distance along the ray (world units = metres)
    float px[kSamples];       // pixel in the depth texture, or -1 when the point is off the picture or behind the eye
    float py[kSamples];
    float depth[kSamples];    // the depth the point itself would write (near / view depth)
    float w0 = 0.0f, wd = 0.0f;  // view depth along the ray: w(d) = w0 + d * wd
    float nearP = 0.0f;
};

// Samples spread geometrically from start to end metres along forward (unit vector, world axes).
inline void buildSamples(const float M[16], const float fwd[3], float start, float end, float texW, float texH, Samples &s) {
    s.nearP = M[14];
    s.w0 = M[15];
    s.wd = M[3] * fwd[0] + M[7] * fwd[1] + M[11] * fwd[2];
    const float k = std::log(end / start) / (float)(kSamples - 1);
    for (int i = 0; i < kSamples; i++) {
        const float d = start * std::exp(k * (float)i);
        const float p[3] = {d * fwd[0], d * fwd[1], d * fwd[2]};
        const float x = M[0] * p[0] + M[4] * p[1] + M[8] * p[2] + M[12];
        const float y = M[1] * p[0] + M[5] * p[1] + M[9] * p[2] + M[13];
        const float w = M[3] * p[0] + M[7] * p[1] + M[11] * p[2] + M[15];
        s.dist[i] = d;
        s.px[i] = s.py[i] = -1.0f;
        s.depth[i] = 0.0f;
        if (w <= 1e-4f) continue;
        const float u = (x / w * 0.5f + 0.5f) * texW, v = (0.5f - y / w * 0.5f) * texH;
        if (u < 0.0f || v < 0.0f || u >= texW || v >= texH) continue;
        s.px[i] = u;
        s.py[i] = v;
        s.depth[i] = s.nearP / w;
    }
}

// The distance along the ray where it meets the scene, from the depth buffer values read at the sample pixels (negative =
// not read). -1 when the ray meets nothing on the picture (sky, or it leaves the picture first).
inline float findHit(const Samples &s, const float read[kSamples]) {
    int prev = -1;
    for (int i = 0; i < kSamples; i++) {
        if (s.px[i] < 0.0f || read[i] < 0.0f) continue;
        if (read[i] > s.depth[i] * 1.002f) {  // the surface at this pixel is nearer than the ray point: the ray went through it
            const float lo = prev >= 0 ? s.dist[prev] : 0.0f, hi = s.dist[i];
            if (std::fabs(s.wd) < 1e-5f || read[i] <= 0.0f) return hi;
            float d = (s.nearP / read[i] - s.w0) / s.wd;  // where the ray reaches the surface's view depth
            if (!(d >= lo)) d = lo;
            if (d > hi) d = hi;
            return d;
        }
        prev = i;
    }
    return -1.0f;
}

}  // namespace aim
