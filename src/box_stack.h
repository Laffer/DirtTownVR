// box_stack.h - boxes of the game that share a face. A grade stick's two colour bands and the knot of its ribbon are boxes of exactly the same
// width around the same stick, and they overlap: where they do, two colours lie in one plane and flicker, more so in a headset. Each box that
// covers another gets 0.75 mm wider on every side than the one below (v1.1.8-test18).
// Rows as part_vs reads them: 24 floats, the first 12 a 3 x 4 matrix whose columns are the box's edges (m) and its middle.
#pragma once
#include <algorithm>
#include <cmath>
#include <vector>

namespace boxes {

constexpr int kRow = 24;
constexpr float kThick = 0.12f, kThin = 0.004f, kSame = 0.0003f, kStep = 0.0015f;  // only thin things: a stick, not a machine

struct Box { int row, up; float len[3], ax[9], at[3]; int level; };  // up: the axis they are stacked along

inline bool thin(float l) { return l > kThin && l < kThick; }
inline bool read(const float *r, int row, Box &b) {
    for (int j = 0; j < 3; j++) {
        const float x = r[j], y = r[4 + j], z = r[8 + j], l = std::sqrt(x * x + y * y + z * z);
        if (!(l > 1e-4f && l < 3.0f)) return false;
        b.len[j] = l;
        b.ax[3 * j] = x / l; b.ax[3 * j + 1] = y / l; b.ax[3 * j + 2] = z / l;
        b.at[j] = r[4 * j + 3];
        if (!(std::fabs(b.at[j]) < 200.0f)) return false;
    }
    if ((thin(b.len[0]) ? 1 : 0) + (thin(b.len[1]) ? 1 : 0) + (thin(b.len[2]) ? 1 : 0) < 2) return false;
    for (int j = 0; j < 3; j++) {
        const float *p = b.ax + 3 * j, *q = b.ax + 3 * ((j + 1) % 3);
        if (std::fabs(p[0] * q[0] + p[1] * q[1] + p[2] * q[2]) > 1e-3f) return false;
    }
    b.row = row; b.level = 0; b.up = -1;
    return true;
}
// The axis along which a and b lie over each other with faces in one plane, or -1.
inline int shared(const Box &a, const Box &b) {
    float d[3];
    for (int i = 0; i < 3; i++) d[i] = b.at[i] - a.at[i];
    if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 1.0f) return -1;
    for (int j = 0; j < 3; j++) if (std::fabs(a.ax[3 * j] * b.ax[3 * j] + a.ax[3 * j + 1] * b.ax[3 * j + 1] + a.ax[3 * j + 2] * b.ax[3 * j + 2]) < 0.99999f) return -1;
    for (int j = 0; j < 3; j++) {
        const float along = std::fabs(d[0] * a.ax[3 * j] + d[1] * a.ax[3 * j + 1] + d[2] * a.ax[3 * j + 2]);
        if (along > 0.5f * (a.len[j] + b.len[j]) - 0.0005f) continue;
        bool same = true;
        for (int k = 0; k < 3 && same; k++) {
            if (k == j) continue;
            const float off = std::fabs(d[0] * a.ax[3 * k] + d[1] * a.ax[3 * k + 1] + d[2] * a.ax[3 * k + 2]);
            same = thin(a.len[k]) && std::fabs(a.len[k] - b.len[k]) < kSame && off < kSame;
        }
        if (same && std::fabs(a.len[j] - b.len[j]) + along > kSame) return j;
    }
    return -1;
}
// Finds them in rows[0 .. n); put(row, matrix of 12 floats) gets each one that has to be wider. Returns how many.
template <class Put> int spread(const float *rows, int n, std::vector<Box> &work, Put put) {
    work.clear();
    for (int i = 0; i < n; i++) { Box b; if (read(rows + (size_t)i * kRow, i, b)) work.push_back(b); }
    std::sort(work.begin(), work.end(), [](const Box &a, const Box &b) { return a.at[0] < b.at[0]; });
    struct Pair { int under, over; };
    std::vector<Pair> pairs;
    int tries = 200000;  // never a long stop, whatever a world holds
    for (size_t i = 0; i < work.size() && tries > 0; i++)
        for (size_t k = i + 1; k < work.size() && work[k].at[0] - work[i].at[0] < 1.0f && tries-- > 0; k++) {
            const int j = shared(work[i], work[k]);
            if (j < 0 || (work[i].up >= 0 && work[i].up != j) || (work[k].up >= 0 && work[k].up != j)) continue;
            work[i].up = work[k].up = j;
            // the shorter one lies over the longer one (the knot over its band), of two alike the later
            const float l = work[k].len[j] - work[i].len[j];
            const bool second = std::fabs(l) > kSame ? l < 0.0f : work[k].row > work[i].row;
            pairs.push_back(second ? Pair{(int)i, (int)k} : Pair{(int)k, (int)i});
        }
    for (int pass = 0; pass < 4; pass++) for (const Pair &p : pairs) work[p.over].level = (std::min)((std::max)(work[p.over].level, work[p.under].level + 1), 4);
    int wide = 0;
    for (const Box &b : work) {
        if (!b.level) continue;
        float m[12];
        for (int i = 0; i < 12; i++) m[i] = rows[(size_t)b.row * kRow + i];
        for (int j = 0; j < 3; j++) {
            if (j == b.up) continue;
            const float k = (b.len[j] + kStep * b.level) / b.len[j];
            m[j] *= k; m[4 + j] *= k; m[8 + j] *= k;
        }
        put(b.row, m);
        wide++;
    }
    return wide;
}

}  // namespace boxes
