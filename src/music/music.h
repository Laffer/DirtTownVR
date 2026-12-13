// music.h - in-game music player for the Dirt Town VR mod (v0.9.99): local files and internet radio.
// Decoding: Windows Media Foundation (MP3, FLAC, AAC / M4A, WMA, WAV, ALAC; whatever codecs Windows has).
// Output: XAudio2 on the default Windows audio device. Radio: HTTP / HTTPS (WinHTTP) MP3 or AAC streams with ICY
// titles. Everything runs on its own threads; the functions below only queue commands or copy the current state.
#pragma once
#include <cstdint>
#include <string>

namespace music {

enum : std::uint8_t {
    SRC_LOCAL = 0,
    SRC_RADIO = 1
};

enum : std::uint8_t {
    ST_STOPPED = 0,
    ST_PLAYING,
    ST_PAUSED,
    ST_CONNECTING,
    ST_ERROR
};

struct Info {
    bool started = false;
    int source = SRC_LOCAL;
    int state = ST_STOPPED;
    std::wstring title, artist,
        album;  // local: tags (title falls back to the file name); radio: stream title (artist - title as sent)
    std::wstring station;         // radio: station name
    std::wstring error;           // last error, shown while state == ST_ERROR
    double pos = 0.0, dur = 0.0;  // seconds (local files; dur 0 = unknown)
    int index = -1, count = 0;    // position in the playlist / station list (0-based), its size
    int volume = 60;
    bool shuffle = false;
    unsigned long long change = 0;  // changes whenever the track / station / title / play state changes
};

void setLogger(void (*fn)(const char *));
// folder: music folder (searched with its sub folders); stations: path of the station list (created with a few
// example stations if it does not exist). lastLocal / lastStation: where to continue.
void start(const std::wstring &folder, const std::wstring &stations, int source, int volume, bool shuffle,
           int lastLocal, int lastStation, bool autoplay);
void playPause();
void play();
void pause();
void next();
void prev();
void setSource(int src);  // switches and starts playing the other source
void setVolume(int pct);  // 0..100
void setShuffle(bool on);
void rescan(const std::wstring &folder);  // read the music folder again
void reloadStations();
Info info();
int lastFileIndex();  // file index (in the sorted library) of the last track that played, for "continue where you left
                      // off"
void shutdown();

}  // namespace music
