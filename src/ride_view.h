#pragma once
// v1.1.6-test10: first person on the dirt bike / snowmobile. The game draws the rider as its character and keeps the chase camera
// close, so the mod sees somebody "on foot": this tells riding from walking, and keeps the view level.
#include <algorithm>
#include <cmath>

namespace ride {

constexpr float kTiltOn = 3.0f;      // deg: a walking character stands upright whatever the ground does
constexpr float kTiltFoot = 0.15f;   // deg: upright
constexpr float kFast = 7.0f;        // m/s: running reaches 5.0 (measured)
constexpr float kFoot = 5.3f;        // m/s: at most this on foot
constexpr float kOnS = 0.25f;        // s until it counts as riding
constexpr float kOffS = 1.0f;        // s of upright walking until it counts as on foot again

class Detector {
public:
    // Once per frame. tilt: of the character's own up axis (deg), speed: over the ground (m/s). Returns true while riding.
    bool update(bool tracked, float tilt, float speed, float dt) {
        if (!(dt > 0.0f)) return on_;
        dt = std::fmin(dt, 0.1f);
        if (!tracked) {
            lost_ += dt;
            if (lost_ > 1.0f) reset();
            return on_;
        }
        lost_ = 0.0f;
        if (!on_) {
            hold_ = tilt > kTiltOn || speed > kFast ? hold_ + dt : 0.0f;
            if (hold_ >= kOnS) { on_ = true; hold_ = 0.0f; }
        } else if (tilt > kTiltFoot || speed > kFoot) hold_ = 0.0f;
        else if (speed > 0.7f) {  // standing still upright says nothing: the bike may be waiting on level ground
            hold_ += dt;
            if (hold_ >= kOffS) reset();
        }
        return on_;
    }
    void reset() { on_ = false; hold_ = lost_ = 0.0f; }
    bool on() const { return on_; }

private:
    bool on_ = false;
    float hold_ = 0.0f, lost_ = 0.0f;
};

// The character's own up axis from its model matrix (columns of 4, any scale): the axis that points up while it stands, kept when it leans.
class UpAxis {
public:
    bool update(const float m[12], float up[3]) {
        float a[3][3];
        for (int c = 0; c < 3; c++) {
            const float *v = m + 4 * c, l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (!(l > 1e-4f && l < 1e4f)) return false;
            for (int k = 0; k < 3; k++) a[c][k] = v[k] / l;
        }
        for (int c = 0; c < 3; c++) if (std::fabs(a[c][1]) > 0.98f) { axis_ = c; sign_ = a[c][1] > 0.0f ? 1.0f : -1.0f; }
        if (axis_ < 0) return false;
        for (int k = 0; k < 3; k++) up[k] = sign_ * a[axis_][k];
        return true;
    }

private:
    int axis_ = -1;
    float sign_ = 1.0f;
};

inline float tiltDeg(const float up[3]) { return std::atan2(std::sqrt(up[0] * up[0] + up[2] * up[2]), up[1]) * 57.29578f; }

// Turns the view (rows right, up, back) level: keeps the heading, takes the share k (0..1) of pitch and roll out.
// False when it looks straight up or down (left as it was).
inline bool level(float (&V)[3][3], float k) {
    k = std::clamp(k, 0.0f, 1.0f);
    const float hl = std::sqrt(V[2][0] * V[2][0] + V[2][2] * V[2][2]);
    if (hl < 0.05f) return false;
    const float bx = V[2][0] / hl, bz = V[2][2] / hl;
    const float p = std::atan2(V[2][1], hl) * (1.0f - k), c = std::cos(p), s = std::sin(p);
    const float R[3] = {bz, 0.0f, -bx};
    const float U[3] = {-s * bx, c, -s * bz};
    // roll of the view about its back axis, against the level right and up
    const float r = std::atan2(V[0][1], V[1][1]) * (1.0f - k), cr = std::cos(r), sr = std::sin(r);
    for (int j = 0; j < 3; j++) {
        V[0][j] = cr * R[j] + sr * U[j];
        V[1][j] = cr * U[j] - sr * R[j];
    }
    V[2][0] = c * bx; V[2][1] = s; V[2][2] = c * bz;
    return true;
}

}  // namespace ride
