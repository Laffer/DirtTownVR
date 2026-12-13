// radio.cpp - internet radio: HTTP helpers, playlist resolving, and the download thread that feeds a RadioStream.
// Part of the music module (see music.h); state shared between its files is declared in music_internal.h.
#include "music_internal.h"
#include "../common/parse.h"
#include "radio_stream.h"

namespace music {

// ------------------------------------------------------------------------------------------------ HTTP helpers

bool crack(const std::wstring &url, Url &u) {
    URL_COMPONENTS c{};
    c.dwStructSize = sizeof c;
    wchar_t host[256] = L"";
    wchar_t path[2048] = L"";
    wchar_t extra[2048] = L"";
    c.lpszHostName = host;
    c.dwHostNameLength = 256;
    c.lpszUrlPath = path;
    c.dwUrlPathLength = 2048;
    c.lpszExtraInfo = extra;
    c.dwExtraInfoLength = 2048;
    if (WinHttpCrackUrl(url.c_str(), 0, 0, &c) == 0) {
        return false;
    }
    u.https = c.nScheme == INTERNET_SCHEME_HTTPS;
    u.host = host;
    u.path = std::wstring(path) + extra;
    if (u.path.empty()) {
        u.path = L"/";
    }
    u.port = c.nPort;
    return !u.host.empty();
}

static HINTERNET g_session = nullptr;

static HINTERNET session() {
    if (!g_session) {
        g_session = WinHttpOpen(L"DirtTownVR-music/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
        if (!g_session) {
            g_session = WinHttpOpen(L"DirtTownVR-music/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
        }
        if (g_session) {
            WinHttpSetTimeouts(g_session, 10000, 10000, 10000, 20000);
        }
    }
    return g_session;
}

// Small GET (playlists): the body, up to 64 KB.
static bool httpGetSmall(const std::wstring &url, std::string &body) {
    Url u;
    if (!crack(url, u) || !session()) {
        return false;
    }
    HINTERNET c = WinHttpConnect(session(), u.host.c_str(), u.port, 0);
    if (!c) {
        return false;
    }
    HINTERNET r = WinHttpOpenRequest(c, L"GET", u.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, u.https ? WINHTTP_FLAG_SECURE : 0);
    bool ok = false;
    if (r && (WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) != 0) &&
        (WinHttpReceiveResponse(r, nullptr) != 0)) {
        char b[4096];
        DWORD n = 0;
        while (body.size() < 65536 && (WinHttpReadData(r, b, sizeof b, &n) != 0) && n > 0) {
            body.append(b, n);
        }
        ok = !body.empty();
    }
    if (r) {
        WinHttpCloseHandle(r);
    }
    WinHttpCloseHandle(c);
    return ok;
}

// .pls / .m3u station links: the first stream URL in them.
std::wstring resolvePlaylist(const std::wstring &url) {
    std::wstring p = lowerW(url);
    const size_t q = p.find_first_of(L"?#");
    if (q != std::wstring::npos) {
        p = p.substr(0, q);
    }
    const bool pls = p.size() > 4 && p.compare(p.size() - 4, 4, L".pls") == 0;
    const bool m3u = p.size() > 4 && p.compare(p.size() - 4, 4, L".m3u") == 0;
    if (!pls && !m3u) {
        return url;
    }
    std::string body;
    if (!httpGetSmall(url, body)) {
        return url;
    }
    size_t i = 0;
    while (i < body.size()) {
        size_t e = body.find_first_of("\r\n", i);
        if (e == std::string::npos) {
            e = body.size();
        }
        std::string line = body.substr(i, e - i);
        i = e + 1;
        if (pls) {
            const std::string l = lowerA(line);
            if (l.rfind("file", 0) == 0) {
                const size_t eq = line.find('=');
                if (eq != std::string::npos) {
                    line = line.substr(eq + 1);
                } else {
                    continue;
                }
            } else {
                continue;
            }
        }
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        const std::string l = lowerA(line);
        if (l.rfind("http://", 0) == 0 || l.rfind("https://", 0) == 0) {
            logf("music: playlist %s -> %s", u8(url).c_str(), line.c_str());
            return fromBytes(line);
        }
    }
    return url;
}

// The download: headers (content type, icy-metaint, station name), then the audio with the ICY title blocks taken out.
void radioThread(RadioStream *rs, const std::wstring &url) {
    Url u;
    HINTERNET c = nullptr;
    HINTERNET r = nullptr;
    std::string err;
    for (;;) {
        if (!crack(url, u) || !session()) {
            err = "bad station address";
            break;
        }
        c = WinHttpConnect(session(), u.host.c_str(), u.port, 0);
        if (!c) {
            err = "cannot connect";
            break;
        }
        r = WinHttpOpenRequest(c, L"GET", u.path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                               u.https ? WINHTTP_FLAG_SECURE : 0);
        if (!r) {
            err = "cannot open the request";
            break;
        }
        rs->setReq(r);
        WinHttpAddRequestHeaders(r, L"Icy-MetaData: 1\r\n", static_cast<DWORD>(-1L), WINHTTP_ADDREQ_FLAG_ADD);
        if (rs->isAborted()) {
            break;
        }
        if ((WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) == 0) ||
            (WinHttpReceiveResponse(r, nullptr) == 0)) {
            err = "no answer from the station (error " + std::to_string(GetLastError()) + ")";
            break;
        }
        DWORD code = 0;
        DWORD sz = sizeof code;
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &code, &sz, WINHTTP_NO_HEADER_INDEX);
        if (code != 200) {
            err = "the station answered HTTP " + std::to_string(code);
            break;
        }
        sz = 0;
        WinHttpQueryHeaders(r, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &sz,
                            WINHTTP_NO_HEADER_INDEX);
        std::wstring raw(sz / sizeof(wchar_t) + 1, L'\0');
        if (sz != 0u) {
            WinHttpQueryHeaders(r, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, &raw[0], &sz,
                                WINHTTP_NO_HEADER_INDEX);
        }
        std::string ct;
        std::string name;
        int metaint = 0;
        int br = 0;
        {
            const std::string h =
                u8(raw.c_str());  // NOLINT(readability-redundant-string-cstr): stops at the buffer's NUL padding
            size_t i = 0;
            while (i < h.size()) {
                size_t e = h.find("\r\n", i);
                if (e == std::string::npos) {
                    e = h.size();
                }
                const std::string line = h.substr(i, e - i);
                i = e + 2;
                const size_t col = line.find(':');
                if (col == std::string::npos) {
                    continue;
                }
                const std::string k = lowerA(line.substr(0, col));
                std::string v = line.substr(col + 1);
                while (!v.empty() && v[0] == ' ') {
                    v.erase(0, 1);
                }
                if (k == "content-type") {
                    ct = lowerA(v);
                } else if (k == "icy-metaint") {
                    metaint = static_cast<int>(dtvr::parseLong(v.c_str(), 0));
                } else if (k == "icy-name") {
                    name = v;
                } else if (k == "icy-br") {
                    dtvr::parseList(v.c_str(), ',', &br, 1);  // "128" or "128,128"
                }
            }
        }
        logf("music: radio connected, content type '%s', bitrate %d, title interval %d, station name '%s'", ct.c_str(),
             br, metaint, name.c_str());
        rs->setHeaders(ct, name, br);
        std::vector<uint8_t> buf(16384);
        std::vector<uint8_t> audio;
        audio.reserve(16384);
        int toMeta = metaint;  // audio bytes until the next title block
        int metaLen = -1;      // -1: next byte is the length byte (when toMeta == 0)
        std::string meta;
        for (;;) {
            DWORD n = 0;
            if (WinHttpReadData(r, buf.data(), static_cast<DWORD>(buf.size()), &n) == 0) {
                if (!rs->isAborted()) {
                    err = "connection lost";
                }
                break;
            }
            if (n == 0) {
                err = "the station closed the stream";
                break;
            }
            audio.clear();
            for (DWORD i = 0; i < n;) {
                if (metaint <= 0) {
                    audio.insert(audio.end(), buf.begin() + i, buf.begin() + n);
                    break;
                }
                if (toMeta > 0) {
                    const DWORD k = (std::min)(static_cast<DWORD>(toMeta), n - i);
                    audio.insert(audio.end(), buf.begin() + i, buf.begin() + i + k);
                    i += k;
                    toMeta -= static_cast<int>(k);
                    continue;
                }
                if (metaLen < 0) {
                    metaLen = buf[i++] * 16;
                    meta.clear();
                    if (metaLen == 0) {
                        toMeta = metaint;
                        metaLen = -1;
                    }
                    continue;
                }
                const DWORD k = (std::min)(static_cast<DWORD>(metaLen - static_cast<int>(meta.size())), n - i);
                meta.append(reinterpret_cast<const char *>(&buf[i]), k);
                i += k;
                if (static_cast<int>(meta.size()) >= metaLen) {
                    const size_t p = meta.find("StreamTitle='");
                    if (p != std::string::npos) {
                        const size_t s0 = p + 13;
                        size_t e = meta.find("';", s0);
                        if (e == std::string::npos) {
                            e = meta.find('\'', s0);
                        }
                        if (e != std::string::npos) {
                            rs->setTitle(trimW(fromBytes(meta.substr(s0, e - s0))));
                        }
                    }
                    toMeta = metaint;
                    metaLen = -1;
                }
            }
            if (!audio.empty()) {
                rs->push(audio.data(), audio.size());
            }
            if (rs->isAborted()) {
                break;
            }
        }
        break;
    }
    if (rs->isAborted()) {
        err.clear();
    } else if (!err.empty()) {
        logf("music: radio: %s", err.c_str());
    }
    rs->finish(err.empty() ? "stopped" : err);
    if (HINTERNET rr = rs->takeReq()) {
        WinHttpCloseHandle(rr);
    }
    if (c) {
        WinHttpCloseHandle(c);
    }
    rs->Release();
}

// ------------------------------------------------------------------------------------------------ radio frames
// Live streams are cut into MP3 / ADTS-AAC frames here and fed straight into the Windows decoder (an MFT): the file
// sources of Media Foundation want a seekable file with an end, which a live stream is not.

}  // namespace music
