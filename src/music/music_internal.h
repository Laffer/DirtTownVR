// music_internal.h - helpers, state and types shared by the files of the music module. Not part of music.h.
#pragma once
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00  // NOLINT(bugprone-reserved-identifier): the Windows SDK's target version macro
#endif
#define NOMINMAX
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <xaudio2.h>
#include <winhttp.h>
#include <shobjidl.h>
#include <propkey.h>
#include <propvarutil.h>
#include <atomic>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <cstdio>
#include <cstdarg>
#include <cmath>
#include "music.h"
#include "frames.h"

namespace music {

// ------------------------------------------------------------------------------------------------ shared state
struct Station {
    std::wstring name, url;
};

enum CmdType : std::uint8_t {
    C_TOGGLE,
    C_PLAY,
    C_PAUSE,
    C_NEXT,
    C_PREV,
    C_SOURCE,
    C_VOLUME,
    C_SHUFFLE,
    C_RESCAN,
    C_RELOAD,
    C_QUIT
};

struct Cmd {
    CmdType t;
    int v;
    std::wstring s;
};

class RadioStream;

struct Url {
    bool https = false;
    std::wstring host, path;
    INTERNET_PORT port = 80;
};

// music.cpp
void logf(const char *fmt, ...);
std::string u8(const std::wstring &w);
std::wstring fromBytes(const std::string &s);
std::wstring trimW(std::wstring s);
std::string lowerA(std::string s);
std::wstring lowerW(std::wstring s);
extern std::mutex g_mx;
extern Info g_info;
extern std::deque<Cmd> g_cmds;
extern HANDLE g_cmdEv;
extern RadioStream *g_curRadio;

// radio.cpp
bool crack(const std::wstring &url, Url &u);
std::wstring resolvePlaylist(const std::wstring &url);
void radioThread(RadioStream *rs, const std::wstring &url);

}  // namespace music
