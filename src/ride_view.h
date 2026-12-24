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

// The bike's own frame (rows right, up, back) from the rider's model matrix: he looks along its third column (checked against the
// camera and the direction of travel in five recorded turns).
inline bool bikeFrame(const float m[12], const float up[3], float R[9]) {
    const float *f = m + 8, d = f[0] * up[0] + f[1] * up[1] + f[2] * up[2];
    float b[3] = {-(f[0] - d * up[0]), -(f[1] - d * up[1]), -(f[2] - d * up[2])};
    const float l = std::sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]);
    if (!(l > 1e-3f)) return false;
    for (float &v : b) v /= l;
    const float r[3] = {up[1] * b[2] - up[2] * b[1], up[2] * b[0] - up[0] * b[2], up[0] * b[1] - up[1] * b[0]};
    for (int k = 0; k < 3; k++) { R[k] = r[k]; R[3 + k] = up[k]; R[6 + k] = b[k]; }
    return true;
}
// Lying on its side: the bike has fallen over, nobody is driving.
inline bool fallen(float tilt, float speed) { return tilt > 62.0f && speed < 1.5f; }  // it leans 55 deg at most in turns (measured)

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

// Where the rider is in the frame being drawn. The rider itself is drawn after the view is needed, but the bike's parts are known
// before it: this learns which parts the rider sits on (his place in the part's own frame stays put) and gives his place from them.
// Rows: 3 x 4, columns = the part's axes (any scale), place in the last column. All places relative to any common origin.
class Anchor {
public:
    static constexpr int kMax = 96;
    static constexpr float kSteady = 0.012f;  // m per frame the rider may move in the part's frame (smoothed)
    void reset() { n_ = 0; }
    // One part near the rider, for the frame the rider was just drawn in.
    void learn(int id, const float *row, const float rider[3], const float up[3], unsigned long long frame) {
        float a[3][3], len;
        if (!axes(row, a, len)) return;
        const float d[3] = {rider[0] - row[3], rider[1] - row[7], rider[2] - row[11]};
        if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 2.5f * 2.5f) return;
        float p[3], u[3];
        for (int c = 0; c < 3; c++) {
            p[c] = a[c][0] * d[0] + a[c][1] * d[1] + a[c][2] * d[2];
            u[c] = a[c][0] * up[0] + a[c][1] * up[1] + a[c][2] * up[2];
        }
        Part *e = nullptr, *oldest = nullptr;
        for (int i = 0; i < n_; i++) {
            if (part_[i].id == id) { e = &part_[i]; break; }
            if (!oldest || part_[i].frame < oldest->frame) oldest = &part_[i];
        }
        if (!e) {
            if (n_ < kMax) e = &part_[n_++];
            else if (oldest && oldest->frame + 30 < frame) e = oldest;
            else return;
            *e = Part{};
            e->id = id;
        }
        if (e->seen > 0 && std::fabs(len - e->len) > 0.01f * e->len) e->seen = 0;  // another part has this place in the list now
        if (e->seen > 0) {
            const float x = p[0] - e->p[0], y = p[1] - e->p[1], z = p[2] - e->p[2];
            const float m = std::fmin(0.1f, std::sqrt(x * x + y * y + z * z));
            e->rate = e->seen == 1 ? m : 0.85f * e->rate + 0.15f * m;
        }
        const float k = e->seen < 8 ? 1.0f / (float)(e->seen + 1) : 0.12f;  // the rider moves a little on the seat: follow slowly
        for (int c = 0; c < 3; c++) {
            e->p[c] += (p[c] - e->p[c]) * k;
            e->u[c] += (u[c] - e->u[c]) * k;
        }
        e->len = len;
        e->frame = frame;
        if (e->seen < 1000) e->seen++;
    }
    // rowOf(id): that part's row in this frame, or nullptr. guess: about where the rider should be. Returns the number of parts used.
    template <typename RowOf>
    int solve(RowOf rowOf, const float guess[3], unsigned long long frame, float rider[3], float up[3]) const {
        float q[kMax][3], v[kMax][3], w[kMax];
        int n = 0;
        for (int i = 0; i < n_; i++) {
            const Part &e = part_[i];
            if (e.seen < 8 || e.rate > kSteady || e.frame + 3 < frame) continue;
            const float *row = rowOf(e.id);
            float a[3][3], len;
            if (!row || !axes(row, a, len) || std::fabs(len - e.len) > 0.01f * e.len) continue;
            const float at[3] = {row[3], row[7], row[11]};
            float far2 = 0.0f;
            for (int k = 0; k < 3; k++) {
                q[n][k] = at[k] + a[0][k] * e.p[0] + a[1][k] * e.p[1] + a[2][k] * e.p[2];
                v[n][k] = a[0][k] * e.u[0] + a[1][k] * e.u[1] + a[2][k] * e.u[2];
                far2 += (q[n][k] - guess[k]) * (q[n][k] - guess[k]);
            }
            if (far2 > 1.0f) continue;
            w[n++] = e.rate;
        }
        if (n == 0) return 0;
        float mid[3], t[kMax];
        for (int k = 0; k < 3; k++) {
            for (int i = 0; i < n; i++) t[i] = q[i][k];
            std::nth_element(t, t + n / 2, t + n);
            mid[k] = t[n / 2];
        }
        float sum = 0.0f;
        int used = 0;
        for (int k = 0; k < 3; k++) rider[k] = up[k] = 0.0f;
        for (int i = 0; i < n; i++) {
            const float x = q[i][0] - mid[0], y = q[i][1] - mid[1], z = q[i][2] - mid[2];
            if (x * x + y * y + z * z > 0.05f * 0.05f) continue;
            const float g = 1.0f / (w[i] * w[i] + 1e-6f);  // the steadiest ones count most
            for (int k = 0; k < 3; k++) { rider[k] += g * q[i][k]; up[k] += g * v[i][k]; }
            sum += g;
            used++;
        }
        if (used == 0) return 0;
        const float l = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        if (!(l > 1e-6f)) return 0;
        for (int k = 0; k < 3; k++) { rider[k] /= sum; up[k] /= l; }
        return used;
    }
    int known() const { return n_; }
    float bestRate() const {
        float b = 1.0f;
        for (int i = 0; i < n_; i++) if (part_[i].seen >= 8) b = std::fmin(b, part_[i].rate);
        return b;
    }

private:
    struct Part { int id = -1, seen = 0; float len = 0.0f, rate = 1.0f, p[3] = {0, 0, 0}, u[3] = {0, 0, 0}; unsigned long long frame = 0; };
    static bool axes(const float *row, float (&a)[3][3], float &len) {
        for (int c = 0; c < 3; c++) {
            const float x = row[c], y = row[4 + c], z = row[8 + c], l = std::sqrt(x * x + y * y + z * z);
            if (!(l > 1e-4f && l < 1e4f)) return false;
            a[c][0] = x / l; a[c][1] = y / l; a[c][2] = z / l;
            if (c == 0) len = l;
        }
        return true;
    }
    Part part_[kMax];
    int n_ = 0;
};

}  // namespace ride
