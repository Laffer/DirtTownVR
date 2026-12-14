// player_library.cpp - the local music library (folder scan, shuffle order, tags) and the station list.
// Part of the music module (see music.h); state shared between its files is declared in music_internal.h.
#include "player.h"
#include "radio_stream.h"

namespace music {

void Player::scan(const std::wstring &dir, int depth) {
    if (depth > 12 || files.size() >= 50000) {
        return;
    }
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    static const wchar_t *ext[] = {L".mp3", L".flac", L".wav",  L".m4a",  L".aac", L".wma",
                                   L".mp4", L".ogg",  L".opus", L".aiff", L".aif", L".alac"};
    do {
        const std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") {
            continue;
        }
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0u) {
            continue;
        }
        std::wstring path = dir;
        path += L'\\';
        path += n;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
            scan(path, depth + 1);
            continue;
        }
        const size_t dot = n.find_last_of(L'.');
        if (dot == std::wstring::npos) {
            continue;
        }
        const std::wstring e = lowerW(n.substr(dot));
        for (const wchar_t *x : ext) {
            if (e == x) {
                files.push_back(path);
                break;
            }
        }
    } while ((FindNextFileW(h, &fd) != 0) && files.size() < 50000);
    FindClose(h);
}

void Player::makeOrder(int keepFile) {
    order.resize(files.size());
    for (size_t i = 0; i < order.size(); i++) {
        order[i] = static_cast<int>(i);
    }
    if (shuffle && order.size() > 1) {
        std::shuffle(order.begin(), order.end(), rng);
        if (keepFile >= 0) {
            for (size_t i = 0; i < order.size(); i++) {
                if (order[i] == keepFile) {
                    std::swap(order[0], order[i]);
                    break;
                }
            }
        }
        orderPos = 0;
    } else {
        orderPos = (keepFile >= 0 && keepFile < static_cast<int>(files.size())) ? keepFile : 0;
    }
}

void Player::loadLibrary(int keepFile) {
    files.clear();
    std::wstring d = folder;
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) {
        d.pop_back();
    }
    if (!d.empty()) {
        scan(d, 0);
    }
    std::sort(files.begin(), files.end(),
              [](const std::wstring &a, const std::wstring &b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    makeOrder(keepFile);
    logf("music: %zu music files in %s", files.size(), u8(folder).c_str());
}

void Player::loadStations() {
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
        size_t n = 0;
        while ((n = fread(b, 1, sizeof b, f)) > 0) {
            all.append(b, n);
        }
        fclose(f);
        if (all.size() >= 3 && static_cast<unsigned char>(all[0]) == 0xEF &&
            static_cast<unsigned char>(all[1]) == 0xBB && static_cast<unsigned char>(all[2]) == 0xBF) {
            all.erase(0, 3);
        }
        size_t i = 0;
        while (i < all.size()) {
            size_t e = all.find_first_of("\r\n", i);
            if (e == std::string::npos) {
                e = all.size();
            }
            std::wstring line = trimW(fromBytes(all.substr(i, e - i)));
            i = e + 1;
            if (line.empty() || line[0] == L'#') {
                continue;
            }
            Station s;
            const size_t bar = line.find(L'|');
            if (bar != std::wstring::npos) {
                s.name = trimW(line.substr(0, bar));
                s.url = trimW(line.substr(bar + 1));
            } else {
                s.url = line;
            }
            const std::wstring lu = lowerW(s.url);
            if (lu.rfind(L"http://", 0) != 0 && lu.rfind(L"https://", 0) != 0) {
                continue;
            }
            if (s.name.empty()) {
                Url u;
                s.name = crack(s.url, u) ? u.host : s.url;
            }
            stations.push_back(s);
        }
    }
    if (station >= static_cast<int>(stations.size())) {
        station = 0;
    }
    logf("music: %zu radio stations in %s", stations.size(), u8(stationsPath).c_str());
}

void Player::tags(const std::wstring &path, std::wstring &title, std::wstring &artist, std::wstring &album) {
    IPropertyStore *ps = nullptr;
    if (SUCCEEDED(SHGetPropertyStoreFromParsingName(path.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&ps))) && ps) {
        auto const get = [&](REFPROPERTYKEY k) -> std::wstring {
            PROPVARIANT v;
            PropVariantInit(&v);
            std::wstring out;
            if (SUCCEEDED(ps->GetValue(k, &v))) {
                PWSTR s = nullptr;
                if (v.vt != VT_EMPTY && SUCCEEDED(PropVariantToStringAlloc(v, &s)) && s) {
                    out = s;
                    CoTaskMemFree(s);
                }
            }
            PropVariantClear(&v);
            return trimW(out);
        };
        title = get(PKEY_Title);
        artist = get(PKEY_Music_Artist);
        if (artist.empty()) {
            artist = get(PKEY_Music_AlbumArtist);
        }
        album = get(PKEY_Music_AlbumTitle);
        ps->Release();
    }
    if (title.empty()) {
        size_t const s = path.find_last_of(L"\\/");
        title = s == std::wstring::npos ? path : path.substr(s + 1);
        const size_t dot = title.find_last_of(L'.');
        if (dot != std::wstring::npos) {
            title = title.substr(0, dot);
        }
    }
}

}  // namespace music
