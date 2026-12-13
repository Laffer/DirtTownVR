// frames.h - finding MP3 and ADTS-AAC frames in a live radio stream.
// Live streams are cut into MP3 / ADTS-AAC frames and fed straight into the Windows decoder (an MFT): the file
// sources of Media Foundation want a seekable file with an end, which a live stream is not.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace music {

struct FrameInfo {
    int len = 0, rate = 0, ch = 0;
};

// MPEG audio Layer III frame header at b (4 bytes): frame length in bytes, sample rate, channels.
inline bool mp3Header(const uint8_t *b, FrameInfo &f) {
    if (b[0] != 0xFF || (b[1] & 0xE0) != 0xE0) {
        return false;
    }
    const int ver = (b[1] >> 3) & 3;
    const int layer = (b[1] >> 1) & 3;
    const int bri = b[2] >> 4;
    const int sri = (b[2] >> 2) & 3;
    const int pad = (b[2] >> 1) & 1;
    if (ver == 1 || layer != 1 || bri == 0 || bri == 15 || sri == 3) {
        return false;  // Layer III only
    }
    static const int br1[15] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const int br2[15] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    static const int sr[3] = {44100, 48000, 32000};
    const bool v1 = ver == 3;
    f.rate = sr[sri] / (v1 ? 1 : (ver == 2 ? 2 : 4));
    const int kbps = v1 ? br1[bri] : br2[bri];
    f.len = (v1 ? 144 : 72) * kbps * 1000 / f.rate + pad;
    f.ch = ((b[3] >> 6) == 3) ? 1 : 2;
    return f.len > 4;
}

// ADTS (AAC) frame header at b (7 bytes).
inline bool adtsHeader(const uint8_t *b, FrameInfo &f) {
    if (b[0] != 0xFF || (b[1] & 0xF6) != 0xF0) {
        return false;
    }
    static const int sr[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
    const int sfi = (b[2] >> 2) & 0xF;
    const int chc = ((b[2] & 1) << 2) | (b[3] >> 6);
    if (sfi > 12) {
        return false;
    }
    f.rate = sr[sfi];
    f.ch = chc == 0 ? 2 : chc;
    f.len = ((b[3] & 3) << 11) | (b[4] << 3) | (b[5] >> 5);
    return f.len > 7;
}

// Finds the next frame start in acc (a header whose following frame also starts with a header, when that is already
// here).
inline int findFrame(const std::vector<uint8_t> &acc, size_t from, bool aac, FrameInfo &f) {
    for (size_t i = from; i + 7 <= acc.size(); i++) {
        if (!(aac ? adtsHeader(&acc[i], f) : mp3Header(&acc[i], f))) {
            continue;
        }
        const size_t n = i + static_cast<size_t>(f.len);
        if (n + 7 <= acc.size()) {
            FrameInfo g;
            if (!(aac ? adtsHeader(&acc[n], g) : mp3Header(&acc[n], g)) || g.rate != f.rate) {
                continue;
            }
        }
        return static_cast<int>(i);
    }
    return -1;
}

}  // namespace music
