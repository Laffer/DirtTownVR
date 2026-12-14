#include "test.h"
#include "music/frames.h"

using namespace music;

// MPEG-1 Layer III, 128 kbit/s, 44.1 kHz, no padding, stereo: 417-byte frames
static const uint8_t kMp3[4] = {0xFF, 0xFB, 0x90, 0x00};
// ADTS AAC-LC, 44.1 kHz, 2 channels, 200-byte frames
static const uint8_t kAdts[7] = {0xFF, 0xF1, 0x50, 0x80, 0x19, 0x00, 0xFC};

static void put(std::vector<uint8_t> &buf, const uint8_t *hdr, size_t hdrLen, int frameLen) {
    const size_t at = buf.size();
    buf.resize(at + frameLen, 0x00);
    for (size_t i = 0; i < hdrLen; i++) {
        buf[at + i] = hdr[i];
    }
}

TEST(music_mp3_header) {
    FrameInfo f;
    CHECK(mp3Header(kMp3, f));
    CHECK(f.len == 417 && f.rate == 44100 && f.ch == 2);
    const uint8_t padded[4] = {0xFF, 0xFB, 0x92, 0xC0};  // padding bit, mono
    CHECK(mp3Header(padded, f));
    CHECK(f.len == 418 && f.ch == 1);
    const uint8_t layer2[4] = {0xFF, 0xFD, 0x90, 0x00};
    CHECK(!mp3Header(layer2, f));
    const uint8_t badRate[4] = {0xFF, 0xFB, 0xF0, 0x00};
    CHECK(!mp3Header(badRate, f));
}

TEST(music_adts_header) {
    FrameInfo f;
    CHECK(adtsHeader(kAdts, f));
    CHECK(f.len == 200 && f.rate == 44100 && f.ch == 2);
    CHECK(!adtsHeader(kMp3, f));  // an MP3 header is not ADTS
}

TEST(music_find_frame_skips_false_sync) {
    std::vector<uint8_t> buf = {0x00, 0x12, 0xFF, 0xFB,
                                0x90, 0x00, 0x55};  // a lone header that is not followed by another
    buf.resize(buf.size() + 20, 0x00);
    const size_t first = buf.size();
    put(buf, kMp3, 4, 417);
    put(buf, kMp3, 4, 417);
    FrameInfo f;
    CHECK(findFrame(buf, 0, false, f) == (int)first);
    CHECK(findFrame(buf, first + 1, false, f) == (int)(first + 417));
}

TEST(music_find_frame_aac_and_short_buffers) {
    std::vector<uint8_t> buf;
    put(buf, kAdts, 7, 200);
    put(buf, kAdts, 7, 200);
    FrameInfo f;
    CHECK(findFrame(buf, 0, true, f) == 0);
    const std::vector<uint8_t> tiny = {0xFF, 0xF1, 0x50};
    CHECK(findFrame(tiny, 0, true, f) == -1);
}
