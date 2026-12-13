// openxr_cursor.cpp - the mouse cursor image drawn as its own layer.
// Part of the vrxr module (see vrxr.h); state shared between its files is declared in xr_internal.h.
#include "../xr_internal.h"

namespace vrxr {

// ---- mouse cursor image (64x64 straight-alpha RGBA, arrow tip at the top-left) ----
uint8_t g_curPix[64 * 64 * 4];
bool g_curMade = false;
static ID3D12Resource *g_curUpload = nullptr;
static UINT64 g_curUploadSize = 0, g_curFenceVal = 0;

void makeCursor() {
    static const float P[7][2] = {{2, 2}, {2, 38}, {11, 30}, {17, 43}, {24, 40}, {18, 28}, {30, 28}};
    auto const inside = [&](float x, float y) {
        bool in = false;
        for (int i = 0, j = 6; i < 7; j = i++) {
            if (((P[i][1] > y) != (P[j][1] > y)) &&
                (x < (P[j][0] - P[i][0]) * (y - P[i][1]) / (P[j][1] - P[i][1]) + P[i][0])) {
                in = !in;
            }
        }
        return in;
    };
    auto const dist = [&](float x, float y) {
        float best = 1e9f;
        for (int i = 0, j = 6; i < 7; j = i++) {
            const float ax = P[j][0];
            const float ay = P[j][1];
            const float bx = P[i][0];
            const float by = P[i][1];
            const float dx = bx - ax;
            const float dy = by - ay;
            float t = ((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy);
            t = t < 0 ? 0 : (t > 1 ? 1 : t);
            const float cx = ax + t * dx - x;
            const float cy = ay + t * dy - y;
            const float d = std::sqrt(cx * cx + cy * cy);
            if (d < best) {
                best = d;
            }
        }
        return best;
    };
    for (int y = 0; y < 64; y++) {
        for (int x = 0; x < 64; x++) {
            int nW = 0;
            int nB = 0;
            for (int sy = 0; sy < 4; sy++) {
                for (int sx = 0; sx < 4; sx++) {
                    const float fx = static_cast<float>(x) + (static_cast<float>(sx) + 0.5f) / 4.0f;
                    const float fy = static_cast<float>(y) + (static_cast<float>(sy) + 0.5f) / 4.0f;
                    const bool in = inside(fx, fy);
                    const float d = dist(fx, fy);
                    if (in && d > 2.0f) {
                        nW++;
                    } else if (in || d <= 2.0f) {
                        nB++;
                    }
                }
            }
            uint8_t *px = &g_curPix[(static_cast<std::size_t>(y) * 64 + x) * 4];
            const int n = nW + nB;
            px[0] = px[1] = px[2] = (n != 0) ? static_cast<uint8_t>(255 * nW / n) : 0;
            px[3] = static_cast<uint8_t>(255 * n / 16);
        }
    }
}

bool uploadCursor(Swap &s) {
    if (!g_curMade) {
        makeCursor();
        g_curMade = true;
    }
    return uploadImage(s, g_curUpload, g_curUploadSize, g_curFenceVal, g_curPix, 64, 64);
}

}  // namespace vrxr
