// music.cpp - logging and text helpers, the state shared with the player thread, and the public API (music.h).
// Part of the music module (see music.h); state shared between its files is declared in music_internal.h.
#include "music_internal.h"
#include "radio_stream.h"
#include "player.h"

namespace music {

// ------------------------------------------------------------------------------------------------ logging / text
static void (*g_log)(const char *) = nullptr;

void setLogger(void (*fn)(const char *)) {
    g_log = fn;
}

void logf(const char *fmt, ...) {
    if (!g_log) {
        return;
    }
    char b[1024];
    va_list ap = nullptr;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    g_log(b);
}

std::string u8(const std::wstring &w) {
    if (w.empty()) {
        return std::string();
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring fromBytes(const std::string &s) {  // UTF-8 if valid, else Windows-1252 (older ICY servers)
    if (s.empty()) {
        return std::wstring();
    }
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD fl = MB_ERR_INVALID_CHARS;
    if (n <= 0) {
        cp = 1252;
        fl = 0;
        n = MultiByteToWideChar(cp, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    }
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) {
        MultiByteToWideChar(cp, fl, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    }
    return w;
}

std::wstring trimW(std::wstring s) {
    while (!s.empty() && (iswspace(s.back()) != 0)) {
        s.pop_back();
    }
    size_t i = 0;
    while (i < s.size() && (iswspace(s[i]) != 0)) {
        i++;
    }
    return s.substr(i);
}

std::string lowerA(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::wstring lowerW(std::wstring s) {
    for (wchar_t &c : s) {
        c = static_cast<wchar_t>(towlower(c));
    }
    return s;
}

std::mutex g_mx;  // guards g_info, g_cmds, g_curRadio
Info g_info;
std::deque<Cmd> g_cmds;
HANDLE g_cmdEv = nullptr;
static HANDLE g_doneEv = nullptr;  // set when the player thread has finished (the thread is detached: a joinable
                                   // std::thread at exit would abort)
static std::atomic<bool> g_running{false};

RadioStream *g_curRadio =
    nullptr;  // the stream being played (aborted from the command functions so a blocked read returns)

static Player *g_player = nullptr;

// ------------------------------------------------------------------------------------------------ API
static void push(CmdType t, int v = 0, const std::wstring &s = std::wstring()) {
    if (!g_running) {
        return;
    }
    {
        std::lock_guard<std::mutex> const l(g_mx);
        // these must not wait for a radio read that is blocked on the network
        if (g_curRadio && (t == C_NEXT || t == C_PREV || t == C_SOURCE || t == C_PAUSE || t == C_QUIT ||
                           (t == C_TOGGLE && g_info.state != ST_PAUSED && g_info.state != ST_STOPPED))) {
            g_curRadio->abort();
        }
        g_cmds.push_back(Cmd{t, v, s});
    }
    SetEvent(g_cmdEv);
}

void start(const std::wstring &folder, const std::wstring &stations, int source, int volume, bool shuffle,
           int lastLocal, int lastStation, bool autoplay) {
    if (g_running) {
        return;
    }
    if (!LoadLibraryW(L"mfplat.dll") || !LoadLibraryW(L"mfreadwrite.dll") ||
        !LoadLibraryW(L"xaudio2_9.dll")) {  // delay-loaded: check before the first call
        logf(
            "music: Media Foundation / XAudio2 not found (Windows N edition without the Media Feature Pack?), the player is off");
        std::lock_guard<std::mutex> const l(g_mx);
        g_info.started = true;
        g_info.state = ST_ERROR;
        g_info.error = L"Windows Media Feature Pack is not installed";
        g_info.change++;
        return;
    }
    g_cmdEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_player = new Player();
    Player &p = *g_player;
    p.folder = folder;
    p.stationsPath = stations;
    p.source = source == SRC_RADIO ? SRC_RADIO : SRC_LOCAL;
    p.volume = volume < 0 ? 0 : (volume > 100 ? 100 : volume);
    p.shuffle = shuffle;
    p.station = lastStation;
    p.wantPlay = autoplay;
    {
        std::lock_guard<std::mutex> const l(g_mx);
        g_info.started = true;
        g_info.source = p.source;
        g_info.volume = p.volume;
        g_info.shuffle = shuffle;
    }
    g_running = true;
    g_doneEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread([lastLocal] {
        Player &p = *g_player;
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        p.loadLibrary(lastLocal);
        p.loadStations();
        CoUninitialize();
        p.run();
        SetEvent(g_doneEv);
    }).detach();
}

void playPause() {
    push(C_TOGGLE);
}

void play() {
    push(C_PLAY);
}

void pause() {
    push(C_PAUSE);
}

void next() {
    push(C_NEXT);
}

void prev() {
    push(C_PREV);
}

void setSource(int src) {
    push(C_SOURCE, src == SRC_RADIO ? SRC_RADIO : SRC_LOCAL);
}

void setVolume(int pct) {
    pct = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
    {
        std::lock_guard<std::mutex> const l(g_mx);
        g_info.volume = pct;
    }
    push(C_VOLUME, pct);
}

void setShuffle(bool on) {
    {
        std::lock_guard<std::mutex> const l(g_mx);
        g_info.shuffle = on;
    }
    push(C_SHUFFLE, on ? 1 : 0);
}

void rescan(const std::wstring &folder) {
    push(C_RESCAN, 0, folder);
}

void reloadStations() {
    push(C_RELOAD);
}

Info info() {
    std::lock_guard<std::mutex> const l(g_mx);
    return g_info;
}

int lastFileIndex() {
    return g_player ? g_player->lastFile : -1;
}

void shutdown() {
    if (!g_running) {
        return;
    }
    push(C_QUIT);
    WaitForSingleObject(g_doneEv, 2000);
    g_running = false;
}

}  // namespace music
