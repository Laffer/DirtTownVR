// rear_cam.h - the reverse / parking camera (test): a camera behind the vehicle looking back and down. The game's mirror pass
// is drawn a second time with its matrices replaced by this camera's. Matrices are column-major like the game's blocks:
// element (row r, column c) = m[c * 4 + r], points are column vectors (clip = VP * p).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>
#include <emmintrin.h>

namespace rearcam {

inline void mul(const float *a, const float *b, float *out) {  // out = a * b
    float t[16];
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) {
            float s = 0.0f;
            for (int k = 0; k < 4; k++) s += a[k * 4 + r] * b[c * 4 + k];
            t[c * 4 + r] = s;
        }
    memcpy(out, t, sizeof t);
}

inline double det(const float *m) {
    double a[16];
    for (int i = 0; i < 16; i++) a[i] = m[i];
    double d = 1.0;
    for (int c = 0; c < 4; c++) {  // Gaussian elimination with partial pivoting (columns of the transpose: same determinant)
        int p = c;
        for (int r = c + 1; r < 4; r++) if (std::fabs(a[c * 4 + r]) > std::fabs(a[c * 4 + p])) p = r;
        if (a[c * 4 + p] == 0.0) return 0.0;
        if (p != c) { for (int k = 0; k < 4; k++) { const double t = a[k * 4 + c]; a[k * 4 + c] = a[k * 4 + p]; a[k * 4 + p] = t; } d = -d; }
        d *= a[c * 4 + c];
        for (int r = c + 1; r < 4; r++) {
            const double f = a[c * 4 + r] / a[c * 4 + c];
            for (int k = c; k < 4; k++) a[k * 4 + r] -= f * a[k * 4 + c];
        }
    }
    return d;
}

inline bool invert(const float *m, float *out) {  // general 4x4 inverse (Gauss-Jordan)
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) { a[r][c] = m[c * 4 + r]; a[r][c + 4] = r == c ? 1.0 : 0.0; }
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++) if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
        if (std::fabs(a[p][c]) < 1e-12) return false;
        if (p != c) for (int k = 0; k < 8; k++) { const double t = a[c][k]; a[c][k] = a[p][k]; a[p][k] = t; }
        const double iv = 1.0 / a[c][c];
        for (int k = 0; k < 8; k++) a[c][k] *= iv;
        for (int r = 0; r < 4; r++) {
            if (r == c) continue;
            const double f = a[r][c];
            for (int k = 0; k < 8; k++) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) out[c * 4 + r] = (float)a[r][c + 4];
    return true;
}

// The game's view matrix (float 48 of the camera block): rotation rows right, up, back; translation in column 3.
// Rigid inverse of it.
inline void invertRigid(const float *v, float *out) {
    float t[16] = {0};
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) t[c * 4 + r] = v[r * 4 + c];
    for (int r = 0; r < 3; r++) t[12 + r] = -(t[r] * v[12] + t[4 + r] * v[13] + t[8 + r] * v[14]);
    t[15] = 1.0f;
    memcpy(out, t, sizeof t);
}

// The projection a camera block was made with: P = VP * V^-1.
inline void projectionOf(const float *vp, const float *view, float *P) {
    float vi[16];
    invertRigid(view, vi);
    mul(vp, vi, P);
}

struct Cam {
    float view[16];  // rows right, up, back (+ translation), like the game's
    float vp[16];
    float inv[16];   // inverse of vp
    float pos[3];
    bool flipped = false;  // the picture was turned left-right to keep the game's winding (a mirror-like picture)
    bool valid = false;
};

// Water (v1.1.6-test4). The game draws water in cells of 32 x 32 grid points, only those its own camera sees, and never in mirrors.
// Its shaders take positions from the camera block's origin, which is also where they look from: rebase moves the origin of a
// copy of the block (at least 105 rows of 4) to our camera. vp / view: ours, relative to the old origin; e: our position there.
inline bool rebase(float *b, const float *vp, const float *view, const float e[3]) {
    memcpy(b, vp, 64);
    memcpy(b + 48, view, 64);
    b[60] = b[61] = b[62] = 0.0f;
    static const int kFromRel[] = {0, 8 * 4, 95 * 4, 101 * 4};  // our view-projection, and the shadow matrices
    for (int at : kFromRel)
        for (int r = 0; r < 4; r++) b[at + 12 + r] += b[at + r] * e[0] + b[at + 4 + r] * e[1] + b[at + 8 + r] * e[2];
    for (int i = 0; i < 3; i++) b[64 + i] += e[i];
    b[52 * 4] -= e[0];      // the grid's corner
    b[52 * 4 + 1] -= e[2];
    for (int i = 0; i < 4; i++) b[88 * 4 + i] -= e[(i & 1) * 2];
    return invert(b, b + 16);
}
// The water cells near our camera, as the game writes them (x, z << 12, finest regular detail). b: the block as the game sent it.
inline void waterCells(const float *b, const float *view, const float e[3], float reach, std::vector<unsigned> &out) {
    out.clear();
    const float w = b[17 * 4], h = b[89 * 4], cs = b[17 * 4 + 1];
    if (!(w >= 32.0f && w <= 16384.0f && h >= 32.0f && h <= 16384.0f && cs > 0.01f && cs < 10.0f)) return;
    float fx = -view[2], fz = -view[10];
    const float n = std::sqrt(fx * fx + fz * fz);
    if (n > 1e-3f) { fx /= n; fz /= n; } else fx = fz = 0.0f;
    const float side = 32.0f * cs;
    for (int j = 0; j < (int)h / 32; j++)
        for (int i = 0; i < (int)w / 32; i++) {
            const float dx = b[52 * 4] + (i + 0.5f) * side - e[0], dz = b[52 * 4 + 1] + (j + 0.5f) * side - e[2];
            if (dx * dx + dz * dz > reach * reach || dx * fx + dz * fz < -side) continue;
            if (out.size() < 1024) out.push_back((unsigned)i | (unsigned)j << 12);
        }
}

// pos: camera position; right / up / back: the vehicle's axes (unit, same space as pos). The camera looks along +back, turned
// down by pitchDeg. fovDeg: full field of view along the longer side; shapeX / shapeY: the sides of the picture against the
// longer one (1, 1 = square). Pz / Pw: rows 2 and 3 of the scene's projection (depth
// convention, no oblique clip plane). wantDetSign: the sign of the game's mirror view-projection determinant: the picture is
// turned left-right if needed so triangles face the same way as in the game's pass (its pipelines cull by winding).
inline Cam build(const float pos[3], const float right[3], const float up[3], const float back[3], float pitchDeg, float fovDeg,
                 const float Pz[4], const float Pw[4], double wantDetSign, float shapeX = 1.0f, float shapeY = 1.0f) {
    Cam c;
    const float p = pitchDeg * 0.0174532925f, cp = std::cos(p), sp = std::sin(p);
    float look[3], zc[3], xc[3], yc[3];
    for (int i = 0; i < 3; i++) look[i] = back[i] * cp - up[i] * sp;
    for (int i = 0; i < 3; i++) { zc[i] = -look[i]; xc[i] = -right[i]; }
    // y = z x x (right-handed: x cross y = z)
    yc[0] = zc[1] * xc[2] - zc[2] * xc[1];
    yc[1] = zc[2] * xc[0] - zc[0] * xc[2];
    yc[2] = zc[0] * xc[1] - zc[1] * xc[0];
    const float *rows[3] = {xc, yc, zc};
    memset(c.view, 0, sizeof c.view);
    for (int r = 0; r < 3; r++) {
        for (int k = 0; k < 3; k++) c.view[k * 4 + r] = rows[r][k];
        c.view[12 + r] = -(rows[r][0] * pos[0] + rows[r][1] * pos[1] + rows[r][2] * pos[2]);
    }
    c.view[15] = 1.0f;
    const float s = 1.0f / std::tan(0.5f * fovDeg * 0.0174532925f);
    float P[16] = {0};
    P[0] = s / shapeX;
    P[5] = s / shapeY;
    for (int k = 0; k < 4; k++) { P[k * 4 + 2] = Pz[k]; P[k * 4 + 3] = Pw[k]; }
    mul(P, c.view, c.vp);
    if (wantDetSign != 0.0 && det(c.vp) * wantDetSign < 0.0) {
        for (int k = 0; k < 4; k++) c.vp[k * 4] = -c.vp[k * 4];
        c.flipped = true;
    }
    memcpy(c.pos, pos, sizeof c.pos);
    c.valid = invert(c.vp, c.inv);
    return c;
}

// Reversing: speed along the vehicle's back axis (m/s). Once on, the picture stays for holdS seconds after the vehicle starts to
// move forward; standing still keeps it on, for half a minute (or holdS if that is longer).
struct Reverse {
    float speed = 0.0f;   // smoothed, + = backwards
    double lastBack = -1e9, forward = -1.0;  // last moment going backwards; when it began to move forward after that (-1: not yet)
    bool active = false;
    bool on(double t, float vBack, float holdS = 3.0f) {
        speed = 0.8f * speed + 0.2f * vBack;
        if (speed > 0.4f) { active = true; lastBack = t; forward = -1.0; }
        else if (speed < -0.4f && forward < 0.0) forward = t;
        if (active && ((forward >= 0.0 && t - forward >= holdS) || t - lastBack >= (std::max)(30.0f, holdS))) active = false;
        return active;
    }
};
// How strongly the picture shows: 1 while wanted, then down to 0 over fadeS seconds (0 = gone at once).
struct Fade {
    double lastOn = -1e9;
    float level(double t, bool wanted, float fadeS) {
        if (wanted) { lastOn = t; return 1.0f; }
        const double past = t - lastOn;
        return fadeS > 0.0f && past < fadeS ? (float)(1.0 - past / fadeS) : 0.0f;
    }
};

// The rear section of an articulated vehicle (hauler): how far it has turned against the cab, and about which point. Everything
// is in the cab's frame: x right, y up, z back. Told from the vehicle's parts: the frame, the tipping bed and the turning wheels
// of the rear all keep one axis across the vehicle, so each part's axis nearest to the cab's right gives the heading of the
// section it sits on, whatever the wheels and the bed do. The parts furthest back are the rear section.
struct RearPart {
    float axis[3][3];  // the part's three axes (unit), in the cab's frame
    float p[3];        // its origin
};
inline bool partHeading(const RearPart &part, float &angle) {  // false: none of its axes lies across the vehicle
    float bx = 0.0f, bz = 0.0f, best = 0.0f;
    for (int a = 0; a < 3; a++) {
        const float x = part.axis[a][0], z = part.axis[a][2], h = std::sqrt(x * x + z * z);
        if (h < 0.85f || std::fabs(x) <= best) continue;  // close to level
        best = std::fabs(x);
        const float s = x < 0.0f ? -1.0f : 1.0f;
        bx = s * x; bz = s * z;
    }
    if (best < 0.7f * std::sqrt(bx * bx + bz * bz) || best == 0.0f) return false;
    angle = std::atan2(bz, bx);
    return true;
}
struct RearBody {
    float angle = 0.0f;          // rad; the rear's right axis is (cos, sin) in x, z
    float pivotX = 0.0f, pivotZ = 0.0f;
    int parts = 0;               // rear parts that agree on it
    bool pivotKnown = false;
    float restX = 0.0f;          // the rear's middle line when straight
    bool restKnown = false;

    void reset() { *this = RearBody(); }
    // One frame's parts of the player's vehicle. Returns false when they say nothing (the last angle stays).
    bool update(const std::vector<RearPart> &all) {
        struct H { float a; const RearPart *p; };
        std::vector<float> zs;
        for (const RearPart &q : all) if (q.p[2] > 0.0f) zs.push_back(q.p[2]);
        if (zs.size() < 3) return false;
        const size_t k = zs.size() * 9 / 10 < zs.size() ? zs.size() * 9 / 10 : zs.size() - 1;
        std::nth_element(zs.begin(), zs.begin() + k, zs.end());
        const float reach = zs[k];
        if (reach < 1.0f) return false;
        std::vector<H> h;
        for (const RearPart &q : all) {
            float a;
            if (q.p[2] > 0.5f * reach && partHeading(q, a)) h.push_back({a, &q});
        }
        if (h.size() < 3) return false;
        std::nth_element(h.begin(), h.begin() + h.size() / 2, h.end(), [](const H &x, const H &y) { return x.a < y.a; });
        const float med = h[h.size() / 2].a, c = std::cos(med), s = std::sin(med);
        int n = 0;
        float sum = 0.0f, lo = 1e9f, hi = -1e9f, zl = 0.0f;
        for (const H &q : h) {
            if (std::fabs(q.a - med) > 0.05f) continue;
            const float across = q.p->p[0] * c + q.p->p[2] * s, along = -q.p->p[0] * s + q.p->p[2] * c;
            sum += q.a; n++;
            lo = std::fmin(lo, across); hi = std::fmax(hi, across);
            zl += along;
        }
        parts = n;
        if (n < 3 || n * 2 < (int)h.size()) return false;
        angle = sum / (float)n;
        const float mid = 0.5f * (lo + hi);  // the middle between the outermost parts: wheels sit on both sides
        zl /= (float)n;
        if (std::fabs(med) < 0.03f) {
            restX = restKnown ? 0.95f * restX + 0.05f * mid : mid;
            restKnown = true;
        } else if (std::fabs(med) > 0.10f) {  // where the rear's middle line crosses the straight one
            const float x = mid * c - zl * s, z = mid * s + zl * c;
            const float back = (x - (restKnown ? restX : 0.0f)) / s, pz = z + back * c;
            if (pz > -reach && pz < reach) {
                pivotZ = pivotKnown ? 0.95f * pivotZ + 0.05f * pz : pz;
                pivotKnown = true;
            }
        }
        if (!pivotKnown) pivotZ = 0.4f * reach;
        pivotX = restKnown ? restX : 0.0f;
        return true;
    }
    // A point and the axes behind the straight vehicle, carried along with the rear section.
    void apply(float p[3], float right[3], float back[3]) const {
        const float c = std::cos(angle), s = std::sin(angle), x = p[0] - pivotX, z = p[2] - pivotZ;
        p[0] = pivotX + x * c - z * s;
        p[2] = pivotZ + x * s + z * c;
        right[0] = c; right[1] = 0.0f; right[2] = s;
        back[0] = -s; back[1] = 0.0f; back[2] = c;
    }
};

// The rear section's own frame part (v1.1.6-test7), so the camera sits on it with its real place, heading, tilt and roll. The game
// lists a vehicle's parts in a fixed order; a body is several parts (one per material) with one origin and one attitude. Which of
// them is the rear frame shows once the vehicle bends: the body nearest to the cab that has turned with the rear section (the
// frame's origin is at the joint; the bed and the wheels are further back). RearBody serves until then.
struct RearFrame {
    int model = -1, count = 0;           // the vehicle: its model and its number of parts
    int index = -1, run = 0;             // the frame's first part and how many belong to it
    int map[3] = {0, 0, 0};              // which of the part's axes point right, up, back: +-1 .. +-3
    float ref[3] = {0.0f, 0.0f, 0.0f};   // its origin in the cab's frame when straight; camera places are kept against this

    static int runAt(const std::vector<RearPart> &v, size_t i) {
        size_t j = i + 1;
        for (; j < v.size(); j++) {
            for (int k = 0; k < 3; k++) if (std::fabs(v[j].p[k] - v[i].p[k]) > 0.01f) return (int)(j - i);
            for (int a = 0; a < 3; a++) for (int k = 0; k < 3; k++) if (std::fabs(v[j].axis[a][k] - v[i].axis[a][k]) > 0.003f) return (int)(j - i);
        }
        return (int)(j - i);
    }
    bool usable() const {
        if (index < 0 || run < 3 || index + run > count) return false;
        int seen = 0;
        for (int m : map) { if (m == 0 || m < -3 || m > 3) return false; seen |= 1 << (m < 0 ? -m : m); }
        return seen == 14;
    }
    // The frame now: origin and right, up, back in the cab's frame. False: the parts are not as expected.
    bool pose(const std::vector<RearPart> &v, float o[3], float f[3][3]) const {
        if (!usable() || (int)v.size() != count || runAt(v, (size_t)index) < run) return false;
        const RearPart &q = v[(size_t)index];
        for (int d = 0; d < 3; d++) {
            const int a = (map[d] < 0 ? -map[d] : map[d]) - 1;
            for (int k = 0; k < 3; k++) f[d][k] = map[d] < 0 ? -q.axis[a][k] : q.axis[a][k];
        }
        for (int k = 0; k < 3; k++) o[k] = q.p[k];
        return f[1][1] > 0.5f;
    }
    // A camera place given against the cab, carried by the frame.
    void carry(const float o[3], const float f[3][3], float p[3]) const {
        const float d[3] = {p[0] - ref[0], p[1] - ref[1], p[2] - ref[2]};
        for (int k = 0; k < 3; k++) p[k] = o[k] + f[0][k] * d[0] + f[1][k] * d[1] + f[2][k] * d[2];
    }
};
// Camera places are kept against the cab part the cockpit lock follows, and that can be another part each time the vehicle is entered
// (hooklift: 0.4 m higher and 0.6 m further forward on coming back). One part of the vehicle's list tells how far off it is.
struct CabAnchor {
    int model = -1, count = 0, index = -1;
    float ref[3] = {0.0f, 0.0f, 0.0f};  // that part's place when the camera's place was set
    static CabAnchor learn(int model, const std::vector<RearPart> &v) {
        CabAnchor a;
        float best = 1e9f;
        for (size_t i = 0; i < v.size(); i++) {
            const float *p = v[i].p, d = p[0] * p[0] + p[1] * p[1] + p[2] * p[2];
            if (d < best) { best = d; a.index = (int)i; for (int k = 0; k < 3; k++) a.ref[k] = p[k]; }
        }
        a.model = model;
        a.count = (int)v.size();
        return a;
    }
    // What to add to a kept place now. False: the parts are not as expected.
    bool shift(const std::vector<RearPart> &v, float out[3]) const {
        if (index < 0 || index >= (int)v.size() || (int)v.size() != count) return false;
        float s[3];
        for (int k = 0; k < 3; k++) { s[k] = v[(size_t)index].p[k] - ref[k]; if (!(std::fabs(s[k]) < 3.0f)) return false; }
        for (int k = 0; k < 3; k++) out[k] = s[k];
        return true;
    }
};
// The camera stays above the vehicle's lowest part: under the ground the picture shows the terrain from below, on top of the sky,
// which looks like an upside down picture.
constexpr float kAboveLowest = 0.15f;
inline float lowestPlace(const std::vector<RearPart> &v) {
    float y = 1e9f;
    for (const RearPart &q : v) y = std::fmin(y, q.p[1]);
    return v.empty() ? -1e9f : y + kAboveLowest;
}
struct RearFrameFinder {
    std::vector<RearPart> straight;
    int last = -1, times = 0;
    void reset() { straight.clear(); last = -1; times = 0; }
    // One frame's parts and the rear section's heading (RearBody). True once: `out` is the frame.
    bool update(const std::vector<RearPart> &v, float angle, RearFrame &out) {
        if (straight.size() != v.size()) reset();
        if (std::fabs(angle) < 0.02f) { straight = v; last = -1; times = 0; return false; }
        if (straight.empty() || std::fabs(angle) < 0.10f || std::fabs(angle) > 0.70f) return false;
        int best = -1, bestRun = 0;
        float closest = 1e9f;
        for (size_t i = 0; i < v.size();) {
            const int n = RearFrame::runAt(v, i);
            float a, was;
            if (n >= 3 && partHeading(v[i], a) && std::fabs(a - angle) < 0.02f && partHeading(straight[i], was) && std::fabs(was) < 0.05f) {
                const float d = std::sqrt(v[i].p[0] * v[i].p[0] + v[i].p[2] * v[i].p[2]);
                if (d < closest) { closest = d; best = (int)i; bestRun = n; }
            }
            i += (size_t)n;
        }
        if (best < 0) { last = -1; times = 0; return false; }
        times = best == last ? times + 1 : 1;
        last = best;
        if (times < 30) return false;
        const RearPart &q = v[(size_t)best];
        const float c = std::cos(angle), s = std::sin(angle), want[3][3] = {{c, 0, s}, {0, 1, 0}, {-s, 0, c}};
        RearFrame r;
        r.model = out.model; r.count = (int)v.size(); r.index = best; r.run = bestRun;
        for (int d = 0; d < 3; d++) {
            float top = 0.85f;
            for (int a = 0; a < 3; a++) {
                const float t = q.axis[a][0] * want[d][0] + q.axis[a][1] * want[d][1] + q.axis[a][2] * want[d][2];
                if (std::fabs(t) > top) { top = std::fabs(t); r.map[d] = t < 0.0f ? -(a + 1) : a + 1; }
            }
            r.ref[d] = straight[(size_t)best].p[d];
        }
        times = 0;
        if (!r.usable()) return false;
        out = r;
        return true;
    }
};

// Whatever goes wrong with the vehicle's pose, the picture must not stand on its head: camera axes (world, y up) whose up points
// down are set level again, looking the same way. True: it had to be done.
inline bool keepUpright(float right[3], float up[3], float back[3]) {
    if (up[1] > -0.1f) return false;
    const float l = std::sqrt(back[0] * back[0] + back[2] * back[2]);
    if (l < 0.1f) return false;
    back[0] /= l; back[1] = 0.0f; back[2] /= l;
    up[0] = 0.0f; up[1] = 1.0f; up[2] = 0.0f;
    right[0] = back[2]; right[1] = 0.0f; right[2] = -back[0];
    return true;
}

// Which way round a view-projection's triangles face, as a sign. Not the 4x4 determinant: that one also turns with the depth row,
// and the game's mirrors have their own depth rows.
inline double facing(const float *m) {
    const double a = m[0], b = m[4], c = m[8], d = m[1], e = m[5], f = m[9], g = m[3], h = m[7], i = m[11];  // rows x, y, w
    return a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
}

// Turns the camera's level axes about the up axis; + = towards the vehicle's left (to the right in the picture as built).
inline void turn(float right[3], float back[3], float yawDeg) {
    const float a = yawDeg * 0.0174532925f, c = std::cos(a), s = std::sin(a);
    for (int i = 0; i < 3; i++) {
        const float r = right[i], b = back[i];
        right[i] = r * c + b * s;
        back[i] = b * c - r * s;
    }
}

// The game's last picture step (composite_fs), so the camera's picture looks like the view through the windows. The game's
// picture buffers hold values encoded with 1 / 2.2: decode, exposure, film curve, encode, then colour grade and saturation.
// On top the user's own brightness (before the film curve), contrast, gamma and saturation.
struct Tone {
    float exposure = 1.0f, grade[3] = {1.0f, 1.0f, 1.0f}, gradeSat = 0.0f;
    float bright = 1.0f, gamma = 1.0f, contrast = 1.0f, sat = 1.0f;
};
inline float film(float x) {
    const float v = x * (2.51f * x + 0.03f) / (x * (2.43f * x + 0.59f) + 0.14f);
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}
struct ToneTable {  // one channel of a half float picture -> displayed value before the grade
    std::vector<float> decoded, out;
    float exposure = -1.0f;
    static float half(unsigned i) {
        const unsigned e = (i >> 10) & 31, m = i & 1023;
        return e == 0 ? (float)m / 1024.0f * 6.103515625e-05f : (e == 31 ? 65504.0f : std::ldexp(1.0f + (float)m / 1024.0f, (int)e - 15));
    }
    void set(float k) {
        if (decoded.empty()) {
            decoded.resize(32768);
            for (unsigned i = 0; i < 32768; i++) decoded[i] = std::pow(half(i), 2.2f);
            out.assign(65536, 0.0f);  // negative values: black
        }
        if (std::fabs(k - exposure) <= 0.004f * exposure) return;  // the game's exposure drifts with the time of day
        exposure = k;
        for (unsigned i = 0; i < 32768; i++) out[i] = std::pow(film(decoded[i] * k), 1.0f / 2.2f);
    }
};
struct FinishTable {  // the user's contrast and gamma, to bytes
    unsigned char out[1025];
    float gamma = -1.0f, contrast = -1.0f;
    void set(float g, float c) {
        if (g == gamma && c == contrast) return;
        gamma = g; contrast = c;
        for (int i = 0; i <= 1024; i++) {
            float v = ((float)i / 1024.0f - 0.5f) * c + 0.5f;
            v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
            out[i] = (unsigned char)(std::pow(v, 1.0f / g) * 255.0f + 0.5f);
        }
    }
};
// w x h pixels of four half floats, rows `pitch` bytes apart -> RGBA8. flip: turned left-right.
inline void tonePicture(const unsigned char *px, unsigned w, unsigned h, unsigned pitch, const Tone &t, bool flip, unsigned char *out) {
    static ToneTable tt;
    static FinishTable ft;
    tt.set(t.exposure * t.bright);
    ft.set(t.gamma, t.contrast);
    const float sat = (1.0f + t.gradeSat) * t.sat;
    const float *lut = tt.out.data();
    const __m128 g0 = _mm_set1_ps(t.grade[0]), g1 = _mm_set1_ps(t.grade[1]), g2 = _mm_set1_ps(t.grade[2]), vs = _mm_set1_ps(sat);
    const __m128 l0 = _mm_set1_ps(0.299f), l1 = _mm_set1_ps(0.587f), l2 = _mm_set1_ps(0.114f), top = _mm_set1_ps(1024.0f);
    const auto index = [&](__m128 v, __m128 l, int *i) {  // saturation, then the place in the finish table
        v = _mm_add_ps(l, _mm_mul_ps(_mm_sub_ps(v, l), vs));
        _mm_store_si128(reinterpret_cast<__m128i *>(i), _mm_cvtps_epi32(_mm_min_ps(_mm_max_ps(_mm_mul_ps(v, top), _mm_setzero_ps()), top)));
    };
    for (unsigned y = 0; y < h; y++) {
        const unsigned short *r = reinterpret_cast<const unsigned short *>(px + (size_t)y * pitch);
        unsigned char *o = out + (size_t)y * w * 4 + (flip ? (size_t)(w - 1) * 4 : 0);
        const int step = flip ? -4 : 4;
        for (unsigned x = 0; x < w; x += 4) {  // four pixels at a time (it runs on the game thread)
            const unsigned n = w - x < 4 ? w - x : 4;
            const unsigned p1 = n > 1 ? 4 : 0, p2 = n > 2 ? 8 : 0, p3 = n > 3 ? 12 : 0;
            const __m128 a = _mm_mul_ps(_mm_setr_ps(lut[r[0]], lut[r[p1]], lut[r[p2]], lut[r[p3]]), g0);
            const __m128 b = _mm_mul_ps(_mm_setr_ps(lut[r[1]], lut[r[p1 + 1]], lut[r[p2 + 1]], lut[r[p3 + 1]]), g1);
            const __m128 c = _mm_mul_ps(_mm_setr_ps(lut[r[2]], lut[r[p1 + 2]], lut[r[p2 + 2]], lut[r[p3 + 2]]), g2);
            const __m128 l = _mm_add_ps(_mm_add_ps(_mm_mul_ps(a, l0), _mm_mul_ps(b, l1)), _mm_mul_ps(c, l2));
            alignas(16) int ia[4], ib[4], ic[4];
            index(a, l, ia); index(b, l, ib); index(c, l, ic);
            for (unsigned k = 0; k < n; k++, o += step) {
                const unsigned v = ft.out[ia[k]] | (unsigned)ft.out[ib[k]] << 8 | (unsigned)ft.out[ic[k]] << 16 | 0xFF000000u;
                memcpy(o, &v, 4);
            }
            r += 4 * n;
        }
    }
}

// The screen's frame (v1.1.6-test5): a dark raised edge with rounded corners, drawn over the rim of the finished picture; the
// corners outside it become see-through (straight alpha). The picture is stretched over W x H metres, so shapes are worked out in
// metres and stay round and even on a wide screen.
struct Bezel {
    struct Px { unsigned at; unsigned char c, mix, alpha; };  // pixel, shade, how much of the frame covers it, its alpha
    unsigned w = 0, h = 0;
    float W = 0.0f, H = 0.0f;
    std::vector<Px> px;
    void set(unsigned w_, unsigned h_, float W_, float H_) {
        if (w == w_ && h == h_ && W == W_ && H == H_) return;
        w = w_; h = h_; W = W_; H = H_;
        px.clear();
        if (!w || !h || !(W > 0.0f) || !(H > 0.0f)) return;
        const float side = W < H ? W : H, edge = (std::min)((std::max)(side * 0.05f, 0.003f), 0.010f), rad = side * 0.14f;
        const float dx = W / (float)w, dy = H / (float)h;
        const auto unit = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };
        for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < w; x++) {
                const float X = ((float)x + 0.5f) * dx - W * 0.5f, Y = H * 0.5f - ((float)y + 0.5f) * dy;  // from the middle, up
                const float qx = std::fabs(X) - (W * 0.5f - rad), qy = std::fabs(Y) - (H * 0.5f - rad);
                float nx, ny, d;  // the way out of the frame, and how far outside its outline this is
                if (qx > 0.0f && qy > 0.0f) { const float l = std::sqrt(qx * qx + qy * qy); nx = qx / l; ny = qy / l; d = l - rad; }
                else if (qx > qy) { nx = 1.0f; ny = 0.0f; d = qx - rad; }
                else { nx = 0.0f; ny = 1.0f; d = qy - rad; }
                const float aa = std::sqrt(nx * nx * dx * dx + ny * ny * dy * dy);  // a pixel's size that way: smooth edges
                const float mix = unit(0.5f + (d + edge) / aa);
                if (mix <= 0.0f) continue;
                const float slope = std::cos(3.14159265f * unit(-d / edge)) * (Y < 0.0f ? -ny : ny);  // lit from above
                px.push_back({(y * w + x) * 4, (unsigned char)(42.0f + 30.0f * slope), (unsigned char)(mix * 255.0f + 0.5f), (unsigned char)(unit(0.5f - d / aa) * 255.0f + 0.5f)});
            }
    }
    void draw(unsigned char *rgba) const {
        for (const Px &p : px) {
            unsigned char *o = rgba + p.at;
            for (int i = 0; i < 3; i++) o[i] = (unsigned char)((o[i] * (255 - p.mix) + p.c * p.mix + 127) / 255);
            o[3] = p.alpha;
        }
    }
};

}  // namespace rearcam
