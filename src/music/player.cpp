// player.cpp - the player thread: command handling, play state, and the main loop.
// Part of the music module (see music.h); state shared between its files is declared in music_internal.h.
#include "player.h"
#include "radio_stream.h"

namespace music {

void Player::setInfo(const std::function<void(Info &)> &f, bool changed) {
    std::lock_guard<std::mutex> const l(g_mx);
    f(g_info);
    if (changed) {
        g_info.change++;
    }
}

void Player::setState(int st, const std::wstring &err) {
    setInfo(
        [&](Info &i) {
            i.state = st;
            if (st == ST_ERROR) {
                i.error = err;
            }
        },
        true);
}

void Player::step(int dir) {  // next / previous track or station
    if (source == SRC_LOCAL) {
        if (order.empty()) {
            return;
        }
        if (dir < 0 && rd && curPos() > 3.0) { /* restart the track */
        } else {
            orderPos = (orderPos + (dir > 0 ? 1 : static_cast<int>(order.size()) - 1)) % static_cast<int>(order.size());
        }
    } else {
        if (stations.empty()) {
            return;
        }
        station = (station + (dir > 0 ? 1 : static_cast<int>(stations.size()) - 1)) % static_cast<int>(stations.size());
    }
    failStreak = 0;
    if (wantPlay) {
        open();
    } else {
        closeInput();
        flushOut();
        publishIdle();
    }
}

void Player::publishIdle() {  // show what would play next while stopped
    if (source == SRC_LOCAL) {
        if (order.empty()) {
            return;
        }
        std::wstring t;
        std::wstring a;
        std::wstring al;
        tags(files[order[orderPos]], t, a, al);
        const int idx = orderPos;
        const int cnt = static_cast<int>(files.size());
        setInfo(
            [&](Info &i) {
                i.source = SRC_LOCAL;
                i.title = t;
                i.artist = a;
                i.album = al;
                i.station.clear();
                i.index = idx;
                i.count = cnt;
                i.pos = 0;
                i.dur = 0;
                i.state = ST_STOPPED;
            },
            true);
    } else if (!stations.empty()) {
        const std::wstring nm = stations[station].name;
        const int idx = station;
        const int cnt = static_cast<int>(stations.size());
        setInfo(
            [&](Info &i) {
                i.source = SRC_RADIO;
                i.station = nm;
                i.title.clear();
                i.artist.clear();
                i.album.clear();
                i.index = idx;
                i.count = cnt;
                i.pos = 0;
                i.dur = 0;
                i.state = ST_STOPPED;
            },
            true);
    }
}

double Player::curPos() {
    return wfx && (wfx->nSamplesPerSec != 0u) ? static_cast<double>(played() - baseSamples) / wfx->nSamplesPerSec : 0.0;
}

void Player::doPause() {
    wantPlay = false;
    if (source == SRC_RADIO) {
        closeInput();
        flushOut();
        setState(ST_PAUSED);
    }  // a paused radio stream is dropped, it reconnects on play
    else {
        if (sv) {
            sv->Stop();
        }
        setState(rd ? ST_PAUSED : ST_STOPPED);
    }
}

void Player::doPlay() {
    wantPlay = true;
    failStreak = 0;
    retryAt = 0;
    if (rd && sv && source == SRC_LOCAL) {
        sv->Start();
        setState(ST_PLAYING);
        return;
    }
    open();
}

void Player::handle(const Cmd &c) {
    switch (c.t) {
        case C_TOGGLE:
            if (wantPlay) {
                doPause();
            } else {
                doPlay();
            }
            break;
        case C_PLAY:
            if (!wantPlay) {
                doPlay();
            }
            break;
        case C_PAUSE:
            if (wantPlay) {
                doPause();
            }
            break;
        case C_NEXT:
            step(+1);
            break;
        case C_PREV:
            step(-1);
            break;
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
        case C_VOLUME:
            volume = c.v;
            applyVolume();
            setInfo([&](Info &i) { i.volume = volume; }, false);
            break;
        case C_SHUFFLE:
            if (c.v != static_cast<int>(shuffle)) {
                shuffle = c.v != 0;
                makeOrder(order.empty() ? -1 : order[orderPos]);
                const int idx = orderPos;
                setInfo(
                    [&](Info &i) {
                        i.shuffle = shuffle;
                        i.index = idx;
                    },
                    true);
            }
            break;
        case C_RESCAN: {
            if (!c.s.empty()) {
                folder = c.s;
            }
            const std::wstring keep =
                (!order.empty() && orderPos < static_cast<int>(order.size())) ? files[order[orderPos]] : std::wstring();
            loadLibrary(-1);
            for (size_t i = 0; i < order.size(); i++) {
                if (files[order[i]] == keep) {
                    orderPos = static_cast<int>(i);
                    break;
                }
            }
            const int cnt = static_cast<int>(files.size());
            const int idx = orderPos;
            setInfo(
                [&](Info &i) {
                    if (i.source == SRC_LOCAL) {
                        i.count = cnt;
                        i.index = cnt ? idx : -1;
                    }
                },
                true);
            if (source == SRC_LOCAL && !rd) {
                publishIdle();
            }
            break;
        }
        case C_RELOAD: {
            loadStations();
            const int cnt = static_cast<int>(stations.size());
            const int idx = station;
            setInfo(
                [&](Info &i) {
                    if (i.source == SRC_RADIO) {
                        i.count = cnt;
                        i.index = cnt ? idx : -1;
                    }
                },
                true);
            if (source == SRC_RADIO && !rd) {
                publishIdle();
            }
            break;
        }
        default:
            break;
    }
}

void Player::run() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_FULL);
    engine();
    if (wantPlay) {
        open();
    } else {
        publishIdle();
    }
    for (;;) {
        std::deque<Cmd> cmds;
        {
            std::lock_guard<std::mutex> const l(g_mx);
            cmds.swap(g_cmds);
        }
        bool quit = false;
        for (const Cmd &c : cmds) {
            if (c.t == C_QUIT) {
                quit = true;
            } else {
                handle(c);
            }
        }
        if (quit) {
            break;
        }
        if (ecb.lost && engine() && wantPlay) {
            open();
        }
        const bool haveInput = (rd != nullptr) || (mft != nullptr);
        if (wantPlay && !haveInput) {  // waiting to retry (radio errors)
            if (source == SRC_RADIO && GetTickCount64() >= retryAt && retryAt != 0) {
                retryAt = 0;
                if (!open()) {
                    retryAt = GetTickCount64() + (failStreak++ < 3 ? 5000 : 30000);
                }
            } else if (retryAt == 0 && source == SRC_RADIO) {
                retryAt = GetTickCount64() + 5000;
            }
            WaitForSingleObject(g_cmdEv, 100);
            continue;
        }
        if (!wantPlay || !haveInput || !sv) {
            WaitForSingleObject(g_cmdEv, 100);
            continue;
        }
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
                if (source == SRC_LOCAL) {
                    orderPos = (orderPos + 1) % static_cast<int>(order.empty() ? 1 : order.size());
                    open();
                } else {
                    closeInput();
                    setState(ST_CONNECTING);
                    retryAt = GetTickCount64() + 2000;
                }
            } else {
                WaitForSingleObject(vcb.ev, 50);
            }
            continue;
        }
        if (queued() >= 3) {
            HANDLE const hs[2] = {g_cmdEv, vcb.ev};
            WaitForMultipleObjects(2, hs, FALSE, 50);
            continue;
        }
        if (mft) {  // radio
            const HRESULT hr = radioChunk(pcmOut);
            if (FAILED(hr) || hr == MF_E_END_OF_STREAM) {
                if (!wantPlay) {
                    continue;
                }
                logf("music: radio stream ended (0x%08lx), reconnecting", static_cast<unsigned long>(hr));
                closeInput();
                setState(ST_CONNECTING);
                retryAt = GetTickCount64() + 2000;
                continue;
            }
            if (!pcmOut.empty() && sv) {
                std::vector<uint8_t> &b = bufs[nextBuf];
                b.swap(pcmOut);
                XAUDIO2_BUFFER xb{};
                xb.AudioBytes = static_cast<UINT32>(b.size());
                xb.pAudioData = b.data();
                if (SUCCEEDED(sv->SubmitSourceBuffer(&xb))) {
                    nextBuf = (nextBuf + 1) % 4;
                }
            }
            continue;
        }
        DWORD si = 0;
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample *s = nullptr;
        const HRESULT hr =
            rd->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, &si, &flags, &ts, &s);
        if (FAILED(hr)) {
            if (s) {
                s->Release();
            }
            if (!wantPlay) {
                continue;
            }
            logf("music: read error 0x%08lx", static_cast<unsigned long>(hr));
            if (source == SRC_LOCAL) {
                orderPos = (orderPos + 1) % static_cast<int>(order.empty() ? 1 : order.size());
                open();
            } else {
                closeInput();
                setState(ST_CONNECTING);
                retryAt = GetTickCount64() + 3000;
            }
            continue;
        }
        if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0u) {  // e.g. a radio stream changed its sample rate
            for (int i = 0; i < 200 && queued() > 0; i++) {
                Sleep(5);
            }
            IMFMediaType *cur = nullptr;
            if (SUCCEEDED(rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur))) {
                WAVEFORMATEX *nf = nullptr;
                UINT32 ns = 0;
                if (SUCCEEDED(MFCreateWaveFormatExFromMFMediaType(cur, &nf, &ns)) && nf) {
                    voiceFor(nf);
                    if (wfx) {
                        CoTaskMemFree(wfx);
                    }
                    wfx = nf;
                    wfxSize = ns;
                }
                cur->Release();
            }
        }
        if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0u) {
            eos = true;
        }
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
                    if (SUCCEEDED(sv->SubmitSourceBuffer(&xb))) {
                        nextBuf = (nextBuf + 1) % 4;
                    }
                }
                mb->Release();
            }
            s->Release();
        }
    }
    closeInput();
    dropVoice();
    if (mv) {
        mv->DestroyVoice();
    }
    if (xa) {
        xa->Release();
    }
    MFShutdown();
    CoUninitialize();
}

}  // namespace music
