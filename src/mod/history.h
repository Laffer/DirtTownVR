// history.h - short per-frame value histories (head coupling): h[0] = this frame, h[1] = the previous frame, ...
#pragma once

namespace dtvr {

constexpr int HN = 10;

inline float histAt(const float *h, float d) {  // value d frames ago, linear interpolation
    if (d < 0.0f) {
        d = 0.0f;
    }
    if (d > HN - 1.001f) {
        d = HN - 1.001f;
    }
    const int i = static_cast<int>(d);
    const float f = d - static_cast<float>(i);
    return (1.0f - f) * h[i] + f * h[i + 1];
}

inline void histPush(float *h, float v) {
    for (int i = HN - 1; i > 0; i--) {
        h[i] = h[i - 1];
    }
    h[0] = v;
}

inline void histScale(float *h, float k) {
    for (int i = 0; i < HN; i++) {
        h[i] *= k;
    }
}

inline void histFill(float *h, float v) {
    for (int i = 0; i < HN; i++) {
        h[i] = v;
    }
}

}  // namespace dtvr
