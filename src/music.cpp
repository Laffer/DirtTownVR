// music.cpp - in-game music player (v0.9.99): local files and internet radio. See music.h.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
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
#include "i18n.h"
#include "music.h"

namespace music {

// ------------------------------------------------------------------------------------------------ logging / text
static void (*g_log)(const char *) = nullptr;
void setLogger(void (*fn)(const char *)) { g_log = fn; }
static void logf(const char *fmt, ...) {
    if (!g_log) return;
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    g_log(b);
}
static std::string u8(const std::wstring &w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring fromBytes(const std::string &s) {  // UTF-8 if valid, else Windows-1252 (older ICY servers)
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD fl = MB_ERR_INVALID_CHARS;
    if (n <= 0) { cp = 1252; fl = 0; n = MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), nullptr, 0); }
    std::wstring w((size_t)(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(cp, fl, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
static std::wstring trimW(std::wstring s) {
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && iswspace(s[i])) i++;
    return s.substr(i);
}
static std::string lowerA(std::string s) { for (char &c : s) c = (char)tolower((unsigned char)c); return s; }
static std::wstring lowerW(std::wstring s) { for (wchar_t &c : s) c = (wchar_t)towlower(c); return s; }

// ------------------------------------------------------------------------------------------------ shared state
struct Station { std::wstring name, url; };
enum CmdType { C_TOGGLE, C_PLAY, C_PAUSE, C_NEXT, C_PREV, C_SOURCE, C_VOLUME, C_SHUFFLE, C_RESCAN, C_RELOAD, C_QUIT };
struct Cmd { CmdType t; int v; std::wstring s; };

static std::mutex g_mx;                 // guards g_info, g_cmds, g_curRadio
static Info g_info;
static std::deque<Cmd> g_cmds;
static HANDLE g_cmdEv = nullptr;
static HANDLE g_doneEv = nullptr;  // set when the player thread has finished (the thread is detached: a joinable std::thread at exit would abort)
static std::atomic<bool> g_running{false};
class RadioStream;
static RadioStream *g_curRadio = nullptr;  // the stream being played (aborted from the command functions so a blocked read returns)

// ------------------------------------------------------------------------------------------------ HTTP helpers
struct Url { bool https = false; std::wstring host, path; INTERNET_PORT port = 80; };
static bool crack(const std::wstring &url, Url &u) {
    URL_COMPONENTS c{};
    c.dwStructSize = sizeof c;
    wchar_t host[256] = L"", path[2048] = L"", extra[2048] = L"";
    c.lpszHostName = host; c.dwHostNameLength = 256;
    c.lpszUrlPath = path; c.dwUrlPathLength = 2048;
    c.lpszExtraInfo = extra; c.dwExtraInfoLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &c)) return false;
    u.https = c.nScheme == INTERNET_SCHEME_HTTPS;
    u.host = host;
    u.path = std::wstring(path) + extra;
    if (u.path.empty()) u.path = L"/";
    u.port = c.nPort;
    return !u.host.empty();
}
static HINTERNET g_session = nullptr;
static HINTERNET session() {
    if (!g_session) {
        g_session = WinHttpOpen(L"DirtTownVR-music/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!g_session) g_session = WinHttpOpen(L"DirtTownVR-music/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (g_session) WinHttpSetTimeouts(g_session, 10000, 10000, 10000, 20000);
    }
    return g_session;
}
// Small GET (playlists): the body, up to 64 KB.
static bool httpGetSmall(const std::wstring &url, std::string &body) {
    Url u;
    if (!crack(url, u) || !session()) return false;
    HINTERNET c = WinHttpConnect(session(), u.host.c_str(), u.port, 0);
    if (!c) return false;
    HINTERNET r = WinHttpOpenRequest(c, L"GET", u.path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, u.https ? WINHTTP_FLAG_SECURE : 0);
    bool ok = false;
    if (r && WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr)) {
        char b[4096];
        DWORD n = 0;
        while (body.size() < 65536 && WinHttpReadData(r, b, sizeof b, &n) && n > 0) body.append(b, n);
        ok = !body.empty();
    }
    if (r) WinHttpCloseHandle(r);
    WinHttpCloseHandle(c);
    return ok;
}
// .pls / .m3u station links: the first stream URL in them.
static std::wstring resolvePlaylist(const std::wstring &url) {
    std::wstring p = lowerW(url);
    const size_t q = p.find_first_of(L"?#");
    if (q != std::wstring::npos) p = p.substr(0, q);
    const bool pls = p.size() > 4 && p.compare(p.size() - 4, 4, L".pls") == 0;
    const bool m3u = p.size() > 4 && p.compare(p.size() - 4, 4, L".m3u") == 0;
    if (!pls && !m3u) return url;
    std::string body;
    if (!httpGetSmall(url, body)) return url;
    size_t i = 0;
    while (i < body.size()) {
        size_t e = body.find_first_of("\r\n", i);
        if (e == std::string::npos) e = body.size();
        std::string line = body.substr(i, e - i);
        i = e + 1;
        if (pls) {
            const std::string l = lowerA(line);
            if (l.rfind("file", 0) == 0) {
                const size_t eq = line.find('=');
                if (eq != std::string::npos) line = line.substr(eq + 1); else continue;
            } else continue;
        }
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
        const std::string l = lowerA(line);
        if (l.rfind("http://", 0) == 0 || l.rfind("https://", 0) == 0) {
            logf("music: playlist %s -> %s", u8(url).c_str(), line.c_str());
            return fromBytes(line);
        }
    }
    return url;
}

// ------------------------------------------------------------------------------------------------ radio stream
// An IMFByteStream fed by an HTTP download thread. Reads block until data arrives. A window of recent data is kept so
// the media source can seek back a little while it probes the format.
class ReadCount : public IUnknown {
    LONG m_ref = 1;
public:
    ULONG n = 0;
    STDMETHODIMP QueryInterface(REFIID iid, void **pp) override {
        if (iid == __uuidof(IUnknown)) { *pp = this; AddRef(); return S_OK; }
        *pp = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_ref); }
    STDMETHODIMP_(ULONG) Release() override { const LONG r = InterlockedDecrement(&m_ref); if (!r) delete this; return r; }
};

class RadioStream : public IMFByteStream {
    LONG m_ref = 1;
    static const size_t CAP = 4u << 20, HIST = 1u << 20;
    std::mutex m;
    std::condition_variable cv;
    std::vector<uint8_t> ring;
    QWORD written = 0, pos = 0;
    bool ended = false, aborted = false, headers = false;
    bool phantom = false;  // positioned past the data (tag probing at the end of a live stream): reads return nothing
    QWORD phantomPos = 0;
    HINTERNET req = nullptr;
public:
    std::string contentType, icyName, error;
    std::wstring title;
    unsigned titleGen = 0;
    int bitrate = 0;
    RadioStream() : ring(CAP) {}
    // --- producer side
    void setReq(HINTERNET r) { std::lock_guard<std::mutex> l(m); req = r; }
    bool isAborted() { std::lock_guard<std::mutex> l(m); return aborted; }
    void setHeaders(const std::string &ct, const std::string &name, int br) {
        std::lock_guard<std::mutex> l(m);
        contentType = ct; icyName = name; bitrate = br; headers = true;
        cv.notify_all();
    }
    void setTitle(const std::wstring &t) { std::lock_guard<std::mutex> l(m); if (t != title) { title = t; titleGen++; } }
    void getTitle(std::wstring &t, unsigned &gen) { std::lock_guard<std::mutex> l(m); t = title; gen = titleGen; }
    void finish(const std::string &err) {
        std::lock_guard<std::mutex> l(m);
        if (!ended) { ended = true; if (error.empty()) error = err; }
        headers = true;
        cv.notify_all();
    }
    void abort() {
        std::lock_guard<std::mutex> l(m);
        aborted = true;
        if (req) { WinHttpCloseHandle(req); req = nullptr; }  // makes a blocked WinHttpReadData return
        cv.notify_all();
    }
    HINTERNET takeReq() { std::lock_guard<std::mutex> l(m); HINTERNET r = req; req = nullptr; return r; }
    bool waitHeaders(DWORD ms) {
        std::unique_lock<std::mutex> l(m);
        cv.wait_for(l, std::chrono::milliseconds(ms), [&] { return headers || aborted; });
        return headers && !aborted && error.empty();
    }
    bool waitBytes(QWORD n, DWORD ms) {  // until n bytes have arrived (format probing wants a good start)
        std::unique_lock<std::mutex> l(m);
        cv.wait_for(l, std::chrono::milliseconds(ms), [&] { return written >= n || ended || aborted; });
        return written >= n || (ended && written > 0);
    }
    void push(const uint8_t *d, size_t n) {
        while (n > 0) {
            std::unique_lock<std::mutex> l(m);
            const QWORD floor = pos > HIST ? pos - HIST : 0;
            cv.wait(l, [&] { return aborted || written - floor < CAP; });
            if (aborted) return;
            const QWORD fl2 = pos > HIST ? pos - HIST : 0;
            size_t room = (size_t)(CAP - (written - fl2));
            size_t k = n < room ? n : room;
            for (size_t i = 0; i < k;) {  // copy, wrapping round the ring
                const size_t at = (size_t)((written + i) % CAP), run = (std::min)(k - i, CAP - at);
                memcpy(&ring[at], d + i, run);
                i += run;
            }
            written += k; d += k; n -= k;
            cv.notify_all();
        }
    }
    // --- IUnknown
    STDMETHODIMP QueryInterface(REFIID iid, void **pp) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFByteStream)) { *pp = static_cast<IMFByteStream *>(this); AddRef(); return S_OK; }
        *pp = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&m_ref); }
    STDMETHODIMP_(ULONG) Release() override { const LONG r = InterlockedDecrement(&m_ref); if (!r) delete this; return r; }
    // --- IMFByteStream
    // The MP3 / AAC sources refuse a stream that is not seekable (MF_E_BYTESTREAM_NOT_SEEKABLE). It is: within the data kept.
    STDMETHODIMP GetCapabilities(DWORD *c) override { *c = MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE | MFBYTESTREAM_IS_REMOTE | MFBYTESTREAM_HAS_SLOW_SEEK; return S_OK; }
    STDMETHODIMP GetLength(QWORD *l) override { *l = 1ull << 40; return S_OK; }  // a live stream has no length; a large one keeps the probing sane
    STDMETHODIMP SetLength(QWORD) override { return E_NOTIMPL; }
    STDMETHODIMP GetCurrentPosition(QWORD *p) override { std::lock_guard<std::mutex> l(m); *p = phantom ? phantomPos : pos; return S_OK; }
    STDMETHODIMP SetCurrentPosition(QWORD p) override {
        std::unique_lock<std::mutex> l(m);
        const QWORD oldest = written > CAP ? written - CAP : 0;
        if (p < oldest) return E_INVALIDARG;
        if (p > written + (1u << 20)) {  // the source looks for tags at the "end" of a live stream: there is nothing there
            phantom = true;
            phantomPos = p;
            return S_OK;
        }
        phantom = false;
        if (p > written) cv.wait_for(l, std::chrono::seconds(15), [&] { return written >= p || ended || aborted; });
        if (aborted) return E_ABORT;
        if (p > written) return E_INVALIDARG;
        pos = p;
        cv.notify_all();
        return S_OK;
    }
    STDMETHODIMP IsEndOfStream(BOOL *e) override { std::lock_guard<std::mutex> l(m); *e = phantom || (ended && pos >= written); return S_OK; }
    STDMETHODIMP Read(BYTE *pb, ULONG cb, ULONG *pcb) override {
        std::unique_lock<std::mutex> l(m);
        *pcb = 0;
        if (phantom) return S_OK;
        if (!cv.wait_for(l, std::chrono::seconds(20), [&] { return written > pos || ended || aborted; })) return MF_E_NET_READ;
        if (aborted) return E_ABORT;
        const QWORD avail = written - pos;
        const ULONG k = (ULONG)(std::min)((QWORD)cb, avail);
        for (ULONG i = 0; i < k;) {
            const size_t at = (size_t)((pos + i) % CAP), run = (std::min)((size_t)(k - i), CAP - at);
            memcpy(pb + i, &ring[at], run);
            i += (ULONG)run;
        }
        pos += k;
        *pcb = k;
        cv.notify_all();
        return S_OK;
    }
    STDMETHODIMP BeginRead(BYTE *pb, ULONG cb, IMFAsyncCallback *callback, IUnknown *state) override {
        ReadCount *rc = new ReadCount();
        const HRESULT hr = Read(pb, cb, &rc->n);
        IMFAsyncResult *res = nullptr;
        HRESULT h2 = MFCreateAsyncResult(rc, callback, state, &res);
        rc->Release();
        if (FAILED(h2)) return h2;
        res->SetStatus(hr);
        h2 = MFInvokeCallback(res);
        res->Release();
        return h2;
    }
    STDMETHODIMP EndRead(IMFAsyncResult *res, ULONG *pcb) override {
        *pcb = 0;
        IUnknown *o = nullptr;
        if (SUCCEEDED(res->GetObject(&o)) && o) { *pcb = static_cast<ReadCount *>(o)->n; o->Release(); }
        return res->GetStatus();
    }
    STDMETHODIMP Write(const BYTE *, ULONG, ULONG *) override { return E_NOTIMPL; }
    STDMETHODIMP BeginWrite(const BYTE *, ULONG, IMFAsyncCallback *, IUnknown *) override { return E_NOTIMPL; }
    STDMETHODIMP EndWrite(IMFAsyncResult *, ULONG *) override { return E_NOTIMPL; }
    STDMETHODIMP Seek(MFBYTESTREAM_SEEK_ORIGIN o, LONGLONG off, DWORD, QWORD *cur) override {
        QWORD base = 0;
        if (o == msoCurrent) { std::lock_guard<std::mutex> l(m); base = phantom ? phantomPos : pos; }
        const HRESULT hr = SetCurrentPosition((QWORD)((LONGLONG)base + off));
        if (cur) { std::lock_guard<std::mutex> l(m); *cur = phantom ? phantomPos : pos; }
        return hr;
    }
    STDMETHODIMP Flush() override { return S_OK; }
    STDMETHODIMP Close() override { return S_OK; }
};

// The download: headers (content type, icy-metaint, station name), then the audio with the ICY title blocks taken out.
static void radioThread(RadioStream *rs, std::wstring url) {
    Url u;
    HINTERNET c = nullptr, r = nullptr;
    std::string err;
    for (;;) {
        if (!crack(url, u) || !session()) { err = i18n::tr("mus.err_bad_addr", "bad station address"); break; }
        c = WinHttpConnect(session(), u.host.c_str(), u.port, 0);
        if (!c) { err = i18n::tr("mus.err_connect", "cannot connect"); break; }
        r = WinHttpOpenRequest(c, L"GET", u.path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, u.https ? WINHTTP_FLAG_SECURE : 0);
        if (!r) { err = i18n::tr("mus.err_request", "cannot open the request"); break; }
        rs->setReq(r);
        WinHttpAddRequestHeaders(r, L"Icy-MetaData: 1\r\n", (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD);
        if (rs->isAborted()) break;
        if (!WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(r, nullptr)) {
            err = std::string(i18n::tr("mus.err_no_answer", "no answer from the station")) + " (" + std::to_string(GetLastError()) + ")";
            break;
        }
        DWORD code = 0, sz = sizeof code;
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX);
        if (code != 200) { err = std::string(i18n::tr("mus.err_http", "the station answered HTTP ")) + std::to_string(code); break; }
        sz = 0;
        WinHttpQueryHeaders(r, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &sz, WINHTTP_NO_HEADER_INDEX);
        std::wstring raw(sz / sizeof(wchar_t) + 1, L'\0');
        if (sz) WinHttpQueryHeaders(r, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, &raw[0], &sz, WINHTTP_NO_HEADER_INDEX);
        std::string ct, name;
        int metaint = 0, br = 0;
        {
            const std::string h = u8(raw.c_str());
            size_t i = 0;
            while (i < h.size()) {
                size_t e = h.find("\r\n", i);
                if (e == std::string::npos) e = h.size();
                const std::string line = h.substr(i, e - i);
                i = e + 2;
                const size_t col = line.find(':');
                if (col == std::string::npos) continue;
                const std::string k = lowerA(line.substr(0, col));
                std::string v = line.substr(col + 1);
                while (!v.empty() && v[0] == ' ') v.erase(0, 1);
                if (k == "content-type") ct = lowerA(v);
                else if (k == "icy-metaint") metaint = atoi(v.c_str());
                else if (k == "icy-name") name = v;
                else if (k == "icy-br") br = atoi(v.c_str());
            }
        }
        logf("music: radio connected, content type '%s', bitrate %d, title interval %d, station name '%s'", ct.c_str(), br, metaint, name.c_str());
        rs->setHeaders(ct, name, br);
        std::vector<uint8_t> buf(16384), audio;
        audio.reserve(16384);
        int toMeta = metaint;   // audio bytes until the next title block
        int metaLen = -1;       // -1: next byte is the length byte (when toMeta == 0)
        std::string meta;
        for (;;) {
            DWORD n = 0;
            if (!WinHttpReadData(r, buf.data(), (DWORD)buf.size(), &n)) { if (!rs->isAborted()) err = i18n::tr("mus.err_conn_lost", "connection lost"); break; }
            if (n == 0) { err = i18n::tr("mus.err_closed", "the station closed the stream"); break; }
            audio.clear();
            for (DWORD i = 0; i < n;) {
                if (metaint <= 0) { audio.insert(audio.end(), buf.begin() + i, buf.begin() + n); break; }
                if (toMeta > 0) {
                    const DWORD k = (std::min)((DWORD)toMeta, n - i);
                    audio.insert(audio.end(), buf.begin() + i, buf.begin() + i + k);
                    i += k; toMeta -= (int)k;
                    continue;
                }
                if (metaLen < 0) { metaLen = buf[i++] * 16; meta.clear(); if (metaLen == 0) { toMeta = metaint; metaLen = -1; } continue; }
                const DWORD k = (std::min)((DWORD)(metaLen - (int)meta.size()), n - i);
                meta.append((const char *)&buf[i], k);
                i += k;
                if ((int)meta.size() >= metaLen) {
                    const size_t p = meta.find("StreamTitle='");
                    if (p != std::string::npos) {
                        const size_t s0 = p + 13;
                        size_t e = meta.find("';", s0);
                        if (e == std::string::npos) e = meta.find('\'', s0);
                        if (e != std::string::npos) rs->setTitle(trimW(fromBytes(meta.substr(s0, e - s0))));
                    }
                    toMeta = metaint;
                    metaLen = -1;
                }
            }
            if (!audio.empty()) rs->push(audio.data(), audio.size());
            if (rs->isAborted()) break;
        }
        break;
    }
    if (rs->isAborted()) err.clear();
    else if (!err.empty()) logf("music: radio: %s", err.c_str());
    rs->finish(err.empty() ? "stopped" : err);
    if (HINTERNET rr = rs->takeReq()) WinHttpCloseHandle(rr);
    if (c) WinHttpCloseHandle(c);
    rs->Release();
}

// ------------------------------------------------------------------------------------------------ radio frames
// Live streams are cut into MP3 / ADTS-AAC frames here and fed straight into the Windows decoder (an MFT): the file
// sources of Media Foundation want a seekable file with an end, which a live stream is not.
struct FrameInfo { int len = 0, rate = 0, ch = 0; };
static bool mp3Header(const uint8_t *b, FrameInfo &f) {
    if (b[0] != 0xFF || (b[1] & 0xE0) != 0xE0) return false;
    const int ver = (b[1] >> 3) & 3, layer = (b[1] >> 1) & 3, bri = b[2] >> 4, sri = (b[2] >> 2) & 3, pad = (b[2] >> 1) & 1;
    if (ver == 1 || layer != 1 || bri == 0 || bri == 15 || sri == 3) return false;  // Layer III only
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
static bool adtsHeader(const uint8_t *b, FrameInfo &f) {
    if (b[0] != 0xFF || (b[1] & 0xF6) != 0xF0) return false;
    static const int sr[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
    const int sfi = (b[2] >> 2) & 0xF, chc = ((b[2] & 1) << 2) | (b[3] >> 6);
    if (sfi > 12) return false;
    f.rate = sr[sfi];
    f.ch = chc == 0 ? 2 : chc;
    f.len = ((b[3] & 3) << 11) | (b[4] << 3) | (b[5] >> 5);
    return f.len > 7;
}
// Finds the next frame start in acc (a header whose following frame also starts with a header, when that is already here).
static int findFrame(const std::vector<uint8_t> &acc, size_t from, bool aac, FrameInfo &f) {
    for (size_t i = from; i + 7 <= acc.size(); i++) {
        if (!(aac ? adtsHeader(&acc[i], f) : mp3Header(&acc[i], f))) continue;
        const size_t n = i + (size_t)f.len;
        if (n + 7 <= acc.size()) { FrameInfo g; if (!(aac ? adtsHeader(&acc[n], g) : mp3Header(&acc[n], g)) || g.rate != f.rate) continue; }
        return (int)i;
    }
    return -1;
}

// ------------------------------------------------------------------------------------------------ audio output
struct VoiceCb : public IXAudio2VoiceCallback {
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    void STDMETHODCALLTYPE OnBufferEnd(void *) override { SetEvent(ev); }
    void STDMETHODCALLTYPE OnStreamEnd() override {}
    void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) override {}
    void STDMETHODCALLTYPE OnBufferStart(void *) override {}
    void STDMETHODCALLTYPE OnLoopEnd(void *) override {}
    void STDMETHODCALLTYPE OnVoiceError(void *, HRESULT) override {}
};
struct EngineCb : public IXAudio2EngineCallback {
    std::atomic<bool> lost{false};
    void STDMETHODCALLTYPE OnProcessingPassStart() override {}
    void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnCriticalError(HRESULT) override { lost = true; }  // e.g. the audio device went away
};

// ------------------------------------------------------------------------------------------------ the player
struct Player {
    // configuration
    std::wstring folder, stationsPath;
    std::vector<std::wstring> files;
    std::vector<int> order;
    int orderPos = 0;
    std::vector<Station> stations;
    int station = 0;
    int source = SRC_LOCAL;
    int volume = 60;
    bool shuffle = false;
    bool wantPlay = false;
    // output
    IXAudio2 *xa = nullptr;
    IXAudio2MasteringVoice *mv = nullptr;
    IXAudio2SourceVoice *sv = nullptr;
    VoiceCb vcb;
    EngineCb ecb;
    WAVEFORMATEX *wfx = nullptr;
    UINT32 wfxSize = 0;
    std::vector<uint8_t> bufs[4];
    int nextBuf = 0;
    UINT64 baseSamples = 0;
    // input
    IMFSourceReader *rd = nullptr;
    IMFMediaSource *src = nullptr;
    RadioStream *rs = nullptr;
    IMFTransform *mft = nullptr;      // radio: the MP3 / AAC decoder
    bool radioAac = false;
    std::vector<uint8_t> acc;         // radio: received bytes not yet fed to the decoder
    std::vector<uint8_t> pcmOut;
    unsigned titleGen = 0;
    bool eos = false;
    int failStreak = 0;
    ULONGLONG retryAt = 0;
    std::mt19937 rng{(unsigned)GetTickCount64()};

    void setInfo(const std::function<void(Info &)> &f, bool changed) {
        std::lock_guard<std::mutex> l(g_mx);
        f(g_info);
        if (changed) g_info.change++;
    }
    void setState(int st, const std::wstring &err = std::wstring()) {
        setInfo([&](Info &i) { i.state = st; if (st == ST_ERROR) i.error = err; }, true);
    }

    // --- library / stations
    void scan(const std::wstring &dir, int depth) {
        if (depth > 12 || files.size() >= 50000) return;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        static const wchar_t *ext[] = {L".mp3", L".flac", L".wav", L".m4a", L".aac", L".wma", L".mp4", L".ogg", L".opus", L".aiff", L".aif", L".alac"};
        do {
            const std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { scan(dir + L"\\" + n, depth + 1); continue; }
            const size_t dot = n.find_last_of(L'.');
            if (dot == std::wstring::npos) continue;
            const std::wstring e = lowerW(n.substr(dot));
            for (const wchar_t *x : ext) if (e == x) { files.push_back(dir + L"\\" + n); break; }
        } while (FindNextFileW(h, &fd) && files.size() < 50000);
        FindClose(h);
    }
    void makeOrder(int keepFile) {
        order.resize(files.size());
        for (size_t i = 0; i < order.size(); i++) order[i] = (int)i;
        if (shuffle && order.size() > 1) {
            std::shuffle(order.begin(), order.end(), rng);
            if (keepFile >= 0) for (size_t i = 0; i < order.size(); i++) if (order[i] == keepFile) { std::swap(order[0], order[i]); break; }
            orderPos = 0;
        } else orderPos = (keepFile >= 0 && keepFile < (int)files.size()) ? keepFile : 0;
    }
    void loadLibrary(int keepFile) {
        files.clear();
        std::wstring d = folder;
        while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
        if (!d.empty()) scan(d, 0);
        std::sort(files.begin(), files.end(), [](const std::wstring &a, const std::wstring &b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
        makeOrder(keepFile);
        logf("music: %zu music files in %s", files.size(), u8(folder).c_str());
    }
    void loadStations() {
        stations.clear();
        FILE *f = _wfopen(stationsPath.c_str(), L"rb");
        if (!f) {
            f = _wfopen(stationsPath.c_str(), L"wb");
            if (f) {
                const char *def =
                    "# Dirt Town VR internet radio stations. One station per line: Name | stream address\r\n"
                    "# MP3 or AAC streams (http or https); links to .pls / .m3u playlists work too. Lines starting with # are skipped.\r\n"
                    "# After editing, choose \"Reload stations\" in the VR menu (Music tab) or restart the game.\r\n"
                    "TruckersFM | https://radio.truckers.fm/\r\n"
                    "Simulator Radio | http://radio.simulatorradio.com:8002/stream.mp3\r\n"
                    "TruckSimFM | http://radio.trucksim.fm:8000/stream\r\n"
                    "BigRig FM (country) | https://radio.bigrig.fm/\r\n"
                    "TruckStopRadio | https://oreo.truckstopradio.co.uk/radio/8000/radio.mp3\r\n"
                    "181.FM Highway 181 (country) | http://relay.181.fm:8018\r\n"
                    "Smooth Radio London | http://media-ice.musicradio.com/SmoothLondonMP3\r\n"
                    "Smooth Chill | http://media-sov.musicradio.com/ChillMP3\r\n"
                    "Island FM (dance) | https://sp3.streams.ovh/8014/stream\r\n"
                    "Radio Bloodstream (rock) | http://uk1.internet-radio.com/proxy/bloodstream?mp=/stream\r\n"
                    "Nightride FM (synthwave) | https://stream.nightride.fm/nightride.mp3\r\n"
                    "Chillsynth FM (synthwave) | https://stream.nightride.fm/chillsynth.mp3\r\n"
                    "SomaFM Deep Space One (ambient) | https://ice1.somafm.com/deepspaceone-128-mp3\r\n"
                    "Ambient Sleeping Pill (ambient) | https://radio.stereoscenic.com/asp-h\r\n"
                    "SomaFM Beat Blender (deep house) | https://ice1.somafm.com/beatblender-128-mp3\r\n"
                    "laut.fm Deep House (deep house) | http://stream.laut.fm/deephouse\r\n"
                    "SomaFM Groove Salad | https://ice1.somafm.com/groovesalad-128-mp3\r\n"
                    "SomaFM Indie Pop Rocks | https://ice1.somafm.com/indiepop-128-mp3\r\n"
                    "SomaFM Boot Liquor | https://ice1.somafm.com/bootliquor-128-mp3\r\n"
                    "SomaFM Secret Agent | https://ice1.somafm.com/secretagent-128-mp3\r\n"
                    "SomaFM Drone Zone | https://ice1.somafm.com/dronezone-128-mp3\r\n";
                fwrite(def, 1, strlen(def), f);
                fclose(f);
                logf("music: created %s with example stations", u8(stationsPath).c_str());
            }
            f = _wfopen(stationsPath.c_str(), L"rb");
        }
        if (f) {
            std::string all;
            char b[4096];
            size_t n;
            while ((n = fread(b, 1, sizeof b, f)) > 0) all.append(b, n);
            fclose(f);
            if (all.size() >= 3 && (unsigned char)all[0] == 0xEF && (unsigned char)all[1] == 0xBB && (unsigned char)all[2] == 0xBF) all.erase(0, 3);
            size_t i = 0;
            while (i < all.size()) {
                size_t e = all.find_first_of("\r\n", i);
                if (e == std::string::npos) e = all.size();
                std::wstring line = trimW(fromBytes(all.substr(i, e - i)));
                i = e + 1;
                if (line.empty() || line[0] == L'#') continue;
                Station s;
                const size_t bar = line.find(L'|');
                if (bar != std::wstring::npos) { s.name = trimW(line.substr(0, bar)); s.url = trimW(line.substr(bar + 1)); }
                else s.url = line;
                const std::wstring lu = lowerW(s.url);
                if (lu.rfind(L"http://", 0) != 0 && lu.rfind(L"https://", 0) != 0) continue;
                if (s.name.empty()) { Url u; s.name = crack(s.url, u) ? u.host : s.url; }
                stations.push_back(s);
            }
        }
        if (station >= (int)stations.size()) station = 0;
        logf("music: %zu radio stations in %s", stations.size(), u8(stationsPath).c_str());
    }

    // --- output
    bool engine() {
        if (xa && !ecb.lost) return true;
        if (xa) { logf("music: audio device lost, starting again"); dropVoice(); if (mv) mv->DestroyVoice(); mv = nullptr; xa->Release(); xa = nullptr; ecb.lost = false; }
        if (FAILED(XAudio2Create(&xa, 0, XAUDIO2_DEFAULT_PROCESSOR)) || !xa) { xa = nullptr; return false; }
        xa->RegisterForCallbacks(&ecb);
        if (FAILED(xa->CreateMasteringVoice(&mv))) { xa->Release(); xa = nullptr; return false; }
        return true;
    }
    void dropVoice() {
        if (sv) { sv->Stop(); sv->FlushSourceBuffers(); sv->DestroyVoice(); sv = nullptr; }
    }
    void applyVolume() { if (sv) { const float v = volume / 100.0f; sv->SetVolume(v * v); } }
    UINT32 queued() {
        if (!sv) return 0;
        XAUDIO2_VOICE_STATE s;
        sv->GetState(&s, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        return s.BuffersQueued;
    }
    UINT64 played() {
        if (!sv) return 0;
        XAUDIO2_VOICE_STATE s;
        sv->GetState(&s, 0);
        return s.SamplesPlayed;
    }
    void flushOut() {
        if (!sv) return;
        sv->Stop();
        sv->FlushSourceBuffers();
        for (int i = 0; i < 50 && queued() > 0; i++) Sleep(2);
        baseSamples = played();
    }
    bool voiceFor(const WAVEFORMATEX *f) {
        if (sv && wfx && wfx->nSamplesPerSec == f->nSamplesPerSec && wfx->nChannels == f->nChannels && wfx->wFormatTag == f->wFormatTag &&
            wfx->wBitsPerSample == f->wBitsPerSample)
            return true;
        dropVoice();
        if (!engine()) return false;
        if (FAILED(xa->CreateSourceVoice(&sv, f, 0, 4.0f, &vcb))) { sv = nullptr; return false; }
        applyVolume();
        baseSamples = 0;
        return true;
    }

    // --- input
    void closeInput() {
        if (rd) { rd->Release(); rd = nullptr; }
        if (src) { src->Shutdown(); src->Release(); src = nullptr; }
        if (mft) { mft->Release(); mft = nullptr; }
        acc.clear();
        if (rs) {
            { std::lock_guard<std::mutex> l(g_mx); if (g_curRadio == rs) g_curRadio = nullptr; }
            rs->abort();
            rs->Release();
            rs = nullptr;
        }
        if (wfx) { CoTaskMemFree(wfx); wfx = nullptr; }
        eos = false;
    }
    bool setupReader(std::wstring &err) {
        rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        if (FAILED(rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE))) { err = i18n::trWS("mus.err_no_audio", L"no audio in it"); return false; }
        IMFMediaType *t = nullptr;
        MFCreateMediaType(&t);
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        t->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        HRESULT hr = rd->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, t);
        t->Release();
        if (FAILED(hr)) { err = i18n::trWS("mus.err_no_decoder", L"Windows has no decoder for this format"); return false; }
        IMFMediaType *cur = nullptr;
        if (FAILED(rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur))) { err = i18n::trWS("mus.err_no_format", L"no audio format"); return false; }
        if (wfx) { CoTaskMemFree(wfx); wfx = nullptr; }
        hr = MFCreateWaveFormatExFromMFMediaType(cur, &wfx, &wfxSize);
        cur->Release();
        if (FAILED(hr) || !wfx) { err = i18n::trWS("mus.err_no_format", L"no audio format"); return false; }
        if (!voiceFor(wfx)) { err = i18n::trWS("mus.err_no_output", L"cannot open the audio output"); return false; }
        flushOut();
        return true;
    }
    void tags(const std::wstring &path, std::wstring &title, std::wstring &artist, std::wstring &album) {
        IPropertyStore *ps = nullptr;
        if (SUCCEEDED(SHGetPropertyStoreFromParsingName(path.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&ps))) && ps) {
            auto get = [&](REFPROPERTYKEY k) -> std::wstring {
                PROPVARIANT v;
                PropVariantInit(&v);
                std::wstring out;
                if (SUCCEEDED(ps->GetValue(k, &v))) {
                    PWSTR s = nullptr;
                    if (v.vt != VT_EMPTY && SUCCEEDED(PropVariantToStringAlloc(v, &s)) && s) { out = s; CoTaskMemFree(s); }
                }
                PropVariantClear(&v);
                return trimW(out);
            };
            title = get(PKEY_Title);
            artist = get(PKEY_Music_Artist);
            if (artist.empty()) artist = get(PKEY_Music_AlbumArtist);
            album = get(PKEY_Music_AlbumTitle);
            ps->Release();
        }
        if (title.empty()) {
            size_t s = path.find_last_of(L"\\/");
            title = s == std::wstring::npos ? path : path.substr(s + 1);
            const size_t dot = title.find_last_of(L'.');
            if (dot != std::wstring::npos) title = title.substr(0, dot);
        }
    }
    bool openLocal() {
        if (files.empty()) {
            setInfo([&](Info &i) { i.source = SRC_LOCAL; i.index = -1; i.count = 0; i.title.clear(); i.artist.clear(); i.album.clear(); i.dur = 0; i.pos = 0; }, true);
            setState(ST_ERROR, i18n::trFmtW("mus.err_no_files", L"No music files in {0}", {folder}));
            wantPlay = false;
            return false;
        }
        for (int tries = 0; tries < (int)files.size() && tries < 50; tries++) {
            if (orderPos < 0 || orderPos >= (int)order.size()) orderPos = 0;
            const std::wstring &path = files[order[orderPos]];
            std::wstring err;
            if (SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &rd)) && rd && setupReader(err)) {
                std::wstring t, a, al;
                tags(path, t, a, al);
                double dur = 0;
                PROPVARIANT v;
                PropVariantInit(&v);
                if (SUCCEEDED(rd->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &v)) && v.vt == VT_UI8) dur = (double)v.uhVal.QuadPart / 1e7;
                PropVariantClear(&v);
                const int idx = orderPos, cnt = (int)files.size(), fileIdx = order[orderPos];
                setInfo([&](Info &i) { i.source = SRC_LOCAL; i.title = t; i.artist = a; i.album = al; i.station.clear(); i.dur = dur; i.pos = 0; i.index = idx; i.count = cnt; i.state = ST_PLAYING; i.error.clear(); }, true);
                logf("music: playing %d/%d %s (%.0f s, %u Hz, %u ch)", idx + 1, cnt, u8(path).c_str(), dur, wfx->nSamplesPerSec, wfx->nChannels);
                lastFile = fileIdx;
                return true;
            }
            logf("music: cannot play %s: %s", u8(path).c_str(), u8(err.empty() ? std::wstring(L"Windows cannot open it") : err).c_str());
            if (rd) { rd->Release(); rd = nullptr; }
            orderPos = (orderPos + 1) % (int)order.size();
        }
        setState(ST_ERROR, i18n::trWS("mus.err_none_playable", L"None of the music files could be played"));
        wantPlay = false;
        return false;
    }
    int lastFile = -1;
    bool openRadio() {
        if (stations.empty()) {
            setInfo([&](Info &i) { i.source = SRC_RADIO; i.index = -1; i.count = 0; i.station.clear(); i.title.clear(); }, true);
            setState(ST_ERROR, i18n::trFmtW("mus.err_no_stations", L"No stations in {0}", {stationsPath}));
            wantPlay = false;
            return false;
        }
        if (station < 0 || station >= (int)stations.size()) station = 0;
        const Station st = stations[station];
        const int idx = station, cnt = (int)stations.size();
        setInfo([&](Info &i) { i.source = SRC_RADIO; i.station = st.name; i.title.clear(); i.artist.clear(); i.album.clear(); i.dur = 0; i.pos = 0; i.index = idx; i.count = cnt; i.state = ST_CONNECTING; i.error.clear(); }, true);
        logf("music: radio %d/%d %s (%s)", idx + 1, cnt, u8(st.name).c_str(), u8(st.url).c_str());
        const std::wstring url = resolvePlaylist(st.url);
        rs = new RadioStream();
        { std::lock_guard<std::mutex> l(g_mx); g_curRadio = rs; }
        rs->AddRef();  // the download thread's reference
        std::thread(radioThread, rs, url).detach();
        std::wstring err;
        if (!rs->waitHeaders(20000)) { err = fromBytes(rs->error.empty() ? std::string(i18n::tr("mus.err_no_answer", "no answer from the station")) : rs->error); }
        else {
            const std::string ct = rs->contentType;
            radioAac = ct.find("aac") != std::string::npos || ct.find("mp4") != std::string::npos;
            if (ct.find("ogg") != std::string::npos || ct.find("opus") != std::string::npos || ct.find("flac") != std::string::npos) err = i18n::trWS("mus.err_unsupported_stream", L"Ogg / Opus / FLAC radio streams are not supported, use an MP3 or AAC stream of the station");
            else if (!radioAac && ct.find("mpeg") == std::string::npos && ct.find("mp3") == std::string::npos && !ct.empty())
                logf("music: unusual content type '%s', trying it as MP3", ct.c_str());
            if (err.empty()) {
                FrameInfo f;
                int at = -1;
                for (int tries = 0; tries < 40 && at < 0; tries++) {  // read until two frames in a row are found
                    uint8_t b[8192];
                    ULONG got = 0;
                    if (FAILED(rs->Read(b, sizeof b, &got)) || got == 0) break;
                    acc.insert(acc.end(), b, b + got);
                    at = findFrame(acc, 0, radioAac, f);
                    if (at >= 0 && (size_t)at + f.len + 7 > acc.size()) at = -1;  // wait until the second header is here too
                }
                if (at < 0) err = i18n::trFmtW("mus.err_no_stream_audio", L"no {0} audio found in the stream", {radioAac ? L"AAC" : L"MP3"});
                else {
                    acc.erase(acc.begin(), acc.begin() + at);
                    if (!makeDecoder(f, err)) {}
                    else {
                        const std::wstring nm = st.name.empty() ? fromBytes(rs->icyName) : st.name;
                        setInfo([&](Info &i) { i.station = nm; i.state = ST_PLAYING; }, true);
                        logf("music: radio playing (%s %d Hz %d ch -> %u Hz, %u ch)", radioAac ? "AAC" : "MP3", f.rate, f.ch, wfx->nSamplesPerSec, wfx->nChannels);
                        titleGen = 0;
                        return true;
                    }
                }
            }
        }
        logf("music: radio %s: %s", u8(st.name).c_str(), u8(err).c_str());
        closeInput();
        setState(ST_ERROR, err);
        return false;
    }
    bool pickOutput(std::wstring &err) {  // float, else 16-bit PCM; then the voice for it
        for (DWORD pass = 0; pass < 2; pass++)
            for (DWORD i = 0;; i++) {
                IMFMediaType *ot = nullptr;
                if (FAILED(mft->GetOutputAvailableType(0, i, &ot))) break;
                GUID sub{};
                ot->GetGUID(MF_MT_SUBTYPE, &sub);
                if ((pass == 0 && sub == MFAudioFormat_Float) || (pass == 1 && sub == MFAudioFormat_PCM)) {
                    if (SUCCEEDED(mft->SetOutputType(0, ot, 0))) {
                        if (wfx) { CoTaskMemFree(wfx); wfx = nullptr; }
                        const HRESULT hr = MFCreateWaveFormatExFromMFMediaType(ot, &wfx, &wfxSize);
                        ot->Release();
                        if (FAILED(hr) || !wfx) { err = L"no audio format"; return false; }
                        if (!voiceFor(wfx)) { err = L"cannot open the audio output"; return false; }
                        return true;
                    }
                }
                ot->Release();
            }
        err = L"the decoder offers no usable output";
        return false;
    }
    bool makeDecoder(const FrameInfo &f, std::wstring &err) {
        MFT_REGISTER_TYPE_INFO in{MFMediaType_Audio, radioAac ? MFAudioFormat_AAC : MFAudioFormat_MP3};
        IMFActivate **acts = nullptr;
        UINT32 n = 0;
        MFTEnumEx(MFT_CATEGORY_AUDIO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER, &in, nullptr, &acts, &n);
        for (UINT32 i = 0; i < n; i++) { if (!mft) acts[i]->ActivateObject(IID_PPV_ARGS(&mft)); acts[i]->Release(); }
        CoTaskMemFree(acts);
        if (!mft) { err = std::wstring(L"Windows has no ") + (radioAac ? L"AAC" : L"MP3") + L" decoder"; return false; }
        IMFMediaType *t = nullptr;
        MFCreateMediaType(&t);
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        t->SetGUID(MF_MT_SUBTYPE, radioAac ? MFAudioFormat_AAC : MFAudioFormat_MP3);
        t->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)f.rate);
        t->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, (UINT32)f.ch);
        if (radioAac) {
            t->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 1);  // ADTS
            t->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            const uint8_t ud[12] = {1, 0, 0xFE, 0, 0, 0, 0, 0, 0, 0, 0, 0};  // HEAACWAVEINFO after the WAVEFORMATEX: payload ADTS
            t->SetBlob(MF_MT_USER_DATA, ud, sizeof ud);
        }
        const HRESULT hr = mft->SetInputType(0, t, 0);
        t->Release();
        if (FAILED(hr)) { char b[64]; snprintf(b, sizeof b, "the decoder refused the stream (0x%08lx)", (unsigned long)hr); err = fromBytes(b); return false; }
        if (!pickOutput(err)) return false;
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        flushOut();
        return true;
    }
    // Decoded audio from the decoder's output into out.
    HRESULT drainDecoder(std::vector<uint8_t> &out) {
        for (;;) {
            MFT_OUTPUT_STREAM_INFO si{};
            mft->GetOutputStreamInfo(0, &si);
            IMFSample *smp = nullptr;
            const bool own = !(si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES));
            if (own) {
                IMFMediaBuffer *mb = nullptr;
                MFCreateMemoryBuffer((std::max)(si.cbSize, (DWORD)65536), &mb);
                MFCreateSample(&smp);
                smp->AddBuffer(mb);
                mb->Release();
            }
            MFT_OUTPUT_DATA_BUFFER db{};
            db.pSample = smp;
            DWORD status = 0;
            HRESULT hr = mft->ProcessOutput(0, 1, &db, &status);
            if (db.pEvents) db.pEvents->Release();
            IMFSample *got = db.pSample;
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {  // e.g. HE-AAC: the real sample rate is known after the first frames
                if (got) got->Release();
                for (int i = 0; i < 200 && queued() > 0; i++) Sleep(5);
                std::wstring err;
                if (!pickOutput(err)) return E_FAIL;
                logf("music: radio format now %u Hz, %u ch", wfx->nSamplesPerSec, wfx->nChannels);
                continue;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) { if (got) got->Release(); return S_OK; }
            if (FAILED(hr)) { if (got) got->Release(); return hr; }
            if (got) {
                IMFMediaBuffer *mb = nullptr;
                if (SUCCEEDED(got->ConvertToContiguousBuffer(&mb)) && mb) {
                    BYTE *d = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(mb->Lock(&d, nullptr, &len))) { out.insert(out.end(), d, d + len); mb->Unlock(); }
                    mb->Release();
                }
                got->Release();
            }
        }
    }
    // Radio: at least ~50 ms of decoded audio into out (blocks on the network).
    HRESULT radioChunk(std::vector<uint8_t> &out) {
        out.clear();
        const size_t want = wfx ? (size_t)wfx->nAvgBytesPerSec / 20 : 8192;
        for (int guard = 0; guard < 200 && out.size() < want; guard++) {
            FrameInfo f;
            int at = findFrame(acc, 0, radioAac, f);
            if (at < 0 || (size_t)at + f.len > acc.size()) {  // need more bytes
                if (at > 0) acc.erase(acc.begin(), acc.begin() + at);
                else if (at < 0 && acc.size() > 8) acc.erase(acc.begin(), acc.end() - 7);
                uint8_t b[8192];
                ULONG got = 0;
                const HRESULT hr = rs->Read(b, sizeof b, &got);
                if (FAILED(hr)) return hr;
                if (got == 0) return MF_E_END_OF_STREAM;
                acc.insert(acc.end(), b, b + got);
                continue;
            }
            // up to 8 whole frames into one input sample
            size_t end = (size_t)at + f.len;
            for (int k = 1; k < 8; k++) {
                FrameInfo g;
                if (end + 7 > acc.size() || !(radioAac ? adtsHeader(&acc[end], g) : mp3Header(&acc[end], g)) || end + g.len > acc.size()) break;
                end += g.len;
            }
            IMFMediaBuffer *mb = nullptr;
            IMFSample *smp = nullptr;
            MFCreateMemoryBuffer((DWORD)(end - at), &mb);
            BYTE *d = nullptr;
            mb->Lock(&d, nullptr, nullptr);
            memcpy(d, &acc[at], end - at);
            mb->Unlock();
            mb->SetCurrentLength((DWORD)(end - at));
            MFCreateSample(&smp);
            smp->AddBuffer(mb);
            mb->Release();
            HRESULT hr = mft->ProcessInput(0, smp, 0);
            if (hr == MF_E_NOTACCEPTING) { drainDecoder(out); hr = mft->ProcessInput(0, smp, 0); }
            smp->Release();
            acc.erase(acc.begin(), acc.begin() + end);
            if (FAILED(hr)) { logf("music: radio decoder input error 0x%08lx, skipping", (unsigned long)hr); continue; }
            hr = drainDecoder(out);
            if (FAILED(hr)) return hr;
        }
        return S_OK;
    }
    bool open() {
        closeInput();
        eos = false;
        return source == SRC_LOCAL ? openLocal() : openRadio();
    }

    // --- commands
    void step(int dir) {  // next / previous track or station
        if (source == SRC_LOCAL) {
            if (order.empty()) return;
            if (dir < 0 && rd && curPos() > 3.0) { /* restart the track */ }
            else orderPos = (orderPos + (dir > 0 ? 1 : (int)order.size() - 1)) % (int)order.size();
        } else {
            if (stations.empty()) return;
            station = (station + (dir > 0 ? 1 : (int)stations.size() - 1)) % (int)stations.size();
        }
        failStreak = 0;
        if (wantPlay) open();
        else { closeInput(); flushOut(); publishIdle(); }
    }
    void publishIdle() {  // show what would play next while stopped
        if (source == SRC_LOCAL) {
            if (order.empty()) return;
            std::wstring t, a, al;
            tags(files[order[orderPos]], t, a, al);
            const int idx = orderPos, cnt = (int)files.size();
            setInfo([&](Info &i) { i.source = SRC_LOCAL; i.title = t; i.artist = a; i.album = al; i.station.clear(); i.index = idx; i.count = cnt; i.pos = 0; i.dur = 0; i.state = ST_STOPPED; }, true);
        } else if (!stations.empty()) {
            const std::wstring nm = stations[station].name;
            const int idx = station, cnt = (int)stations.size();
            setInfo([&](Info &i) { i.source = SRC_RADIO; i.station = nm; i.title.clear(); i.artist.clear(); i.album.clear(); i.index = idx; i.count = cnt; i.pos = 0; i.dur = 0; i.state = ST_STOPPED; }, true);
        }
    }
    double curPos() { return wfx && wfx->nSamplesPerSec ? (double)(played() - baseSamples) / wfx->nSamplesPerSec : 0.0; }
    void doPause() {
        wantPlay = false;
        if (source == SRC_RADIO) { closeInput(); flushOut(); setState(ST_PAUSED); }  // a paused radio stream is dropped, it reconnects on play
        else { if (sv) sv->Stop(); setState(rd ? ST_PAUSED : ST_STOPPED); }
    }
    void doPlay() {
        wantPlay = true;
        failStreak = 0;
        retryAt = 0;
        if (rd && sv && source == SRC_LOCAL) { sv->Start(); setState(ST_PLAYING); return; }
        open();
    }
    void handle(const Cmd &c) {
        switch (c.t) {
            case C_TOGGLE: if (wantPlay) doPause(); else doPlay(); break;
            case C_PLAY: if (!wantPlay) doPlay(); break;
            case C_PAUSE: if (wantPlay) doPause(); break;
            case C_NEXT: step(+1); break;
            case C_PREV: step(-1); break;
            case C_SOURCE:
                if (c.v != source) {
                    closeInput();
                    flushOut();
                    source = c.v;
                    setInfo([&](Info &i) { i.source = source; }, true);
                    wantPlay = true;
                    failStreak = 0;
                    open();
                }
                break;
            case C_VOLUME: volume = c.v; applyVolume(); setInfo([&](Info &i) { i.volume = volume; }, false); break;
            case C_SHUFFLE:
                if (c.v != (int)shuffle) {
                    shuffle = c.v != 0;
                    makeOrder(order.empty() ? -1 : order[orderPos]);
                    const int idx = orderPos;
                    setInfo([&](Info &i) { i.shuffle = shuffle; i.index = idx; }, true);
                }
                break;
            case C_RESCAN: {
                if (!c.s.empty()) folder = c.s;
                const std::wstring keep = (!order.empty() && orderPos < (int)order.size()) ? files[order[orderPos]] : std::wstring();
                loadLibrary(-1);
                for (size_t i = 0; i < order.size(); i++) if (files[order[i]] == keep) { orderPos = (int)i; break; }
                const int cnt = (int)files.size(), idx = orderPos;
                setInfo([&](Info &i) { if (i.source == SRC_LOCAL) { i.count = cnt; i.index = cnt ? idx : -1; } }, true);
                if (source == SRC_LOCAL && !rd) publishIdle();
                break;
            }
            case C_RELOAD: {
                loadStations();
                const int cnt = (int)stations.size(), idx = station;
                setInfo([&](Info &i) { if (i.source == SRC_RADIO) { i.count = cnt; i.index = cnt ? idx : -1; } }, true);
                if (source == SRC_RADIO && !rd) publishIdle();
                break;
            }
            default: break;
        }
    }

    // --- the loop
    void run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION, MFSTARTUP_FULL);
        engine();
        if (wantPlay) open(); else publishIdle();
        for (;;) {
            std::deque<Cmd> cmds;
            {
                std::lock_guard<std::mutex> l(g_mx);
                cmds.swap(g_cmds);
            }
            bool quit = false;
            for (const Cmd &c : cmds) { if (c.t == C_QUIT) quit = true; else handle(c); }
            if (quit) break;
            if (ecb.lost && engine() && wantPlay) open();
            const bool haveInput = rd || mft;
            if (wantPlay && !haveInput) {  // waiting to retry (radio errors)
                if (source == SRC_RADIO && GetTickCount64() >= retryAt && retryAt != 0) { retryAt = 0; if (!open()) retryAt = GetTickCount64() + (failStreak++ < 3 ? 5000 : 30000); }
                else if (retryAt == 0 && source == SRC_RADIO) retryAt = GetTickCount64() + 5000;
                WaitForSingleObject(g_cmdEv, 100);
                continue;
            }
            if (!wantPlay || !haveInput || !sv) { WaitForSingleObject(g_cmdEv, 100); continue; }
            sv->Start();
            // radio: the title from the stream
            if (rs) {
                std::wstring t;
                unsigned gen = 0;
                rs->getTitle(t, gen);
                if (gen != titleGen) {
                    titleGen = gen;
                    setInfo([&](Info &i) { i.title = t; }, true);
                    logf("music: now playing %s", u8(t).c_str());
                }
            }
            const double p = curPos();
            setInfo([&](Info &i) { i.pos = p; }, false);
            if (eos) {
                if (queued() == 0) {
                    if (source == SRC_LOCAL) { orderPos = (orderPos + 1) % (int)(order.empty() ? 1 : order.size()); open(); }
                    else { closeInput(); setState(ST_CONNECTING); retryAt = GetTickCount64() + 2000; }
                } else WaitForSingleObject(vcb.ev, 50);
                continue;
            }
            if (queued() >= 3) {
                HANDLE hs[2] = {g_cmdEv, vcb.ev};
                WaitForMultipleObjects(2, hs, FALSE, 50);
                continue;
            }
            if (mft) {  // radio
                const HRESULT hr = radioChunk(pcmOut);
                if (FAILED(hr) || hr == MF_E_END_OF_STREAM) {
                    if (!wantPlay) continue;
                    logf("music: radio stream ended (0x%08lx), reconnecting", (unsigned long)hr);
                    closeInput();
                    setState(ST_CONNECTING);
                    retryAt = GetTickCount64() + 2000;
                    continue;
                }
                if (!pcmOut.empty() && sv) {
                    std::vector<uint8_t> &b = bufs[nextBuf];
                    b.swap(pcmOut);
                    XAUDIO2_BUFFER xb{};
                    xb.AudioBytes = (UINT32)b.size();
                    xb.pAudioData = b.data();
                    if (SUCCEEDED(sv->SubmitSourceBuffer(&xb))) nextBuf = (nextBuf + 1) % 4;
                }
                continue;
            }
            DWORD si = 0, flags = 0;
            LONGLONG ts = 0;
            IMFSample *s = nullptr;
            const HRESULT hr = rd->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &si, &flags, &ts, &s);
            if (FAILED(hr)) {
                if (s) s->Release();
                if (!wantPlay) continue;
                logf("music: read error 0x%08lx", (unsigned long)hr);
                if (source == SRC_LOCAL) { orderPos = (orderPos + 1) % (int)(order.empty() ? 1 : order.size()); open(); }
                else { closeInput(); setState(ST_CONNECTING); retryAt = GetTickCount64() + 3000; }
                continue;
            }
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {  // e.g. a radio stream changed its sample rate
                for (int i = 0; i < 200 && queued() > 0; i++) Sleep(5);
                IMFMediaType *cur = nullptr;
                if (SUCCEEDED(rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur))) {
                    WAVEFORMATEX *nf = nullptr;
                    UINT32 ns = 0;
                    if (SUCCEEDED(MFCreateWaveFormatExFromMFMediaType(cur, &nf, &ns)) && nf) { voiceFor(nf); if (wfx) CoTaskMemFree(wfx); wfx = nf; wfxSize = ns; }
                    cur->Release();
                }
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) eos = true;
            if (s) {
                IMFMediaBuffer *mb = nullptr;
                if (SUCCEEDED(s->ConvertToContiguousBuffer(&mb)) && mb) {
                    BYTE *d = nullptr;
                    DWORD len = 0;
                    if (SUCCEEDED(mb->Lock(&d, nullptr, &len)) && len > 0) {
                        std::vector<uint8_t> &b = bufs[nextBuf];
                        b.assign(d, d + len);
                        mb->Unlock();
                        XAUDIO2_BUFFER xb{};
                        xb.AudioBytes = len;
                        xb.pAudioData = b.data();
                        if (SUCCEEDED(sv->SubmitSourceBuffer(&xb))) nextBuf = (nextBuf + 1) % 4;
                    }
                    mb->Release();
                }
                s->Release();
            }
        }
        closeInput();
        dropVoice();
        if (mv) mv->DestroyVoice();
        if (xa) xa->Release();
        MFShutdown();
        CoUninitialize();
    }
};
static Player *g_player = nullptr;

// ------------------------------------------------------------------------------------------------ API
static void push(CmdType t, int v = 0, const std::wstring &s = std::wstring()) {
    if (!g_running) return;
    {
        std::lock_guard<std::mutex> l(g_mx);
        // these must not wait for a radio read that is blocked on the network
        if (g_curRadio && (t == C_NEXT || t == C_PREV || t == C_SOURCE || t == C_PAUSE || t == C_QUIT || (t == C_TOGGLE && g_info.state != ST_PAUSED && g_info.state != ST_STOPPED)))
            g_curRadio->abort();
        g_cmds.push_back(Cmd{t, v, s});
    }
    SetEvent(g_cmdEv);
}
void start(const std::wstring &folder, const std::wstring &stations, int source, int volume, bool shuffle, int lastLocal, int lastStation, bool autoplay) {
    if (g_running) return;
    if (!LoadLibraryW(L"mfplat.dll") || !LoadLibraryW(L"mfreadwrite.dll") || !LoadLibraryW(L"xaudio2_9.dll")) {  // delay-loaded: check before the first call
        logf("music: Media Foundation / XAudio2 not found (Windows N edition without the Media Feature Pack?), the player is off");
        std::lock_guard<std::mutex> l(g_mx);
        g_info.started = true;
        g_info.state = ST_ERROR;
        g_info.error = i18n::trWS("mus.err_no_mfp", L"Windows Media Feature Pack is not installed");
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
        std::lock_guard<std::mutex> l(g_mx);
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
void playPause() { push(C_TOGGLE); }
void play() { push(C_PLAY); }
void pause() { push(C_PAUSE); }
void next() { push(C_NEXT); }
void prev() { push(C_PREV); }
void setSource(int src) { push(C_SOURCE, src == SRC_RADIO ? SRC_RADIO : SRC_LOCAL); }
void setVolume(int pct) {
    pct = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
    { std::lock_guard<std::mutex> l(g_mx); g_info.volume = pct; }
    push(C_VOLUME, pct);
}
void setShuffle(bool on) { { std::lock_guard<std::mutex> l(g_mx); g_info.shuffle = on; } push(C_SHUFFLE, on ? 1 : 0); }
void rescan(const std::wstring &folder) { push(C_RESCAN, 0, folder); }
void reloadStations() { push(C_RELOAD); }
Info info() { std::lock_guard<std::mutex> l(g_mx); return g_info; }
int lastFileIndex() { return g_player ? g_player->lastFile : -1; }
void shutdown() {
    if (!g_running) return;
    push(C_QUIT);
    WaitForSingleObject(g_doneEv, 2000);
    g_running = false;
}

}  // namespace music
