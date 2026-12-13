// player_input.cpp - audio input: Media Foundation for local files, the MP3 / AAC decoder for radio streams.
// Part of the music module (see music.h); state shared between its files is declared in music_internal.h.
#include "player.h"
#include "radio_stream.h"

namespace music {

void Player::closeInput() {
    if (rd) {
        rd->Release();
        rd = nullptr;
    }
    if (src) {
        src->Shutdown();
        src->Release();
        src = nullptr;
    }
    if (mft) {
        mft->Release();
        mft = nullptr;
    }
    acc.clear();
    if (rs) {
        {
            std::lock_guard<std::mutex> const l(g_mx);
            if (g_curRadio == rs) {
                g_curRadio = nullptr;
            }
        }
        rs->abort();
        rs->Release();
        rs = nullptr;
    }
    if (wfx) {
        CoTaskMemFree(wfx);
        wfx = nullptr;
    }
    eos = false;
}

bool Player::setupReader(std::wstring &err) {
    rd->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (FAILED(rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE))) {
        err = L"no audio in it";
        return false;
    }
    IMFMediaType *t = nullptr;
    MFCreateMediaType(&t);
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    t->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
    HRESULT hr = rd->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, t);
    t->Release();
    if (FAILED(hr)) {
        err = L"Windows has no decoder for this format";
        return false;
    }
    IMFMediaType *cur = nullptr;
    if (FAILED(rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur))) {
        err = L"no audio format";
        return false;
    }
    if (wfx) {
        CoTaskMemFree(wfx);
        wfx = nullptr;
    }
    hr = MFCreateWaveFormatExFromMFMediaType(cur, &wfx, &wfxSize);
    cur->Release();
    if (FAILED(hr) || !wfx) {
        err = L"no audio format";
        return false;
    }
    if (!voiceFor(wfx)) {
        err = L"cannot open the audio output";
        return false;
    }
    flushOut();
    return true;
}

bool Player::openLocal() {
    if (files.empty()) {
        setInfo(
            [&](Info &i) {
                i.source = SRC_LOCAL;
                i.index = -1;
                i.count = 0;
                i.title.clear();
                i.artist.clear();
                i.album.clear();
                i.dur = 0;
                i.pos = 0;
            },
            true);
        setState(ST_ERROR, L"No music files in " + folder);
        wantPlay = false;
        return false;
    }
    for (int tries = 0; tries < static_cast<int>(files.size()) && tries < 50; tries++) {
        if (orderPos < 0 || orderPos >= static_cast<int>(order.size())) {
            orderPos = 0;
        }
        const std::wstring &path = files[order[orderPos]];
        std::wstring err;
        if (SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &rd)) && rd && setupReader(err)) {
            std::wstring t;
            std::wstring a;
            std::wstring al;
            tags(path, t, a, al);
            double dur = 0;
            PROPVARIANT v;
            PropVariantInit(&v);
            if (SUCCEEDED(rd->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &v)) &&
                v.vt == VT_UI8) {
                dur = static_cast<double>(v.uhVal.QuadPart) / 1e7;
            }
            PropVariantClear(&v);
            const int idx = orderPos;
            const int cnt = static_cast<int>(files.size());
            const int fileIdx = order[orderPos];
            setInfo(
                [&](Info &i) {
                    i.source = SRC_LOCAL;
                    i.title = t;
                    i.artist = a;
                    i.album = al;
                    i.station.clear();
                    i.dur = dur;
                    i.pos = 0;
                    i.index = idx;
                    i.count = cnt;
                    i.state = ST_PLAYING;
                    i.error.clear();
                },
                true);
            logf("music: playing %d/%d %s (%.0f s, %u Hz, %u ch)", idx + 1, cnt, u8(path).c_str(), dur,
                 wfx->nSamplesPerSec, wfx->nChannels);
            lastFile = fileIdx;
            return true;
        }
        logf("music: cannot play %s: %s", u8(path).c_str(),
             u8(err.empty() ? std::wstring(L"Windows cannot open it") : err).c_str());
        if (rd) {
            rd->Release();
            rd = nullptr;
        }
        orderPos = (orderPos + 1) % static_cast<int>(order.size());
    }
    setState(ST_ERROR, L"None of the music files could be played");
    wantPlay = false;
    return false;
}

bool Player::openRadio() {
    if (stations.empty()) {
        setInfo(
            [&](Info &i) {
                i.source = SRC_RADIO;
                i.index = -1;
                i.count = 0;
                i.station.clear();
                i.title.clear();
            },
            true);
        setState(ST_ERROR, L"No stations in " + stationsPath);
        wantPlay = false;
        return false;
    }
    if (station < 0 || station >= static_cast<int>(stations.size())) {
        station = 0;
    }
    const Station st = stations[station];
    const int idx = station;
    const int cnt = static_cast<int>(stations.size());
    setInfo(
        [&](Info &i) {
            i.source = SRC_RADIO;
            i.station = st.name;
            i.title.clear();
            i.artist.clear();
            i.album.clear();
            i.dur = 0;
            i.pos = 0;
            i.index = idx;
            i.count = cnt;
            i.state = ST_CONNECTING;
            i.error.clear();
        },
        true);
    logf("music: radio %d/%d %s (%s)", idx + 1, cnt, u8(st.name).c_str(), u8(st.url).c_str());
    const std::wstring url = resolvePlaylist(st.url);
    rs = new RadioStream();
    {
        std::lock_guard<std::mutex> const l(g_mx);
        g_curRadio = rs;
    }
    rs->AddRef();  // the download thread's reference
    std::thread(radioThread, rs, url).detach();
    std::wstring err;
    if (!rs->waitHeaders(20000)) {
        err = fromBytes(rs->error.empty() ? std::string("no answer from the station") : rs->error);
    } else {
        const std::string ct = rs->contentType;
        radioAac = ct.find("aac") != std::string::npos || ct.find("mp4") != std::string::npos;
        if (ct.find("ogg") != std::string::npos || ct.find("opus") != std::string::npos ||
            ct.find("flac") != std::string::npos) {
            err = L"Ogg / Opus / FLAC radio streams are not supported, use an MP3 or AAC stream of the station";
        } else if (!radioAac && ct.find("mpeg") == std::string::npos && ct.find("mp3") == std::string::npos &&
                   !ct.empty()) {
            logf("music: unusual content type '%s', trying it as MP3", ct.c_str());
        }
        if (err.empty()) {
            FrameInfo f;
            int at = -1;
            for (int tries = 0; tries < 40 && at < 0; tries++) {  // read until two frames in a row are found
                uint8_t b[8192];
                ULONG got = 0;
                if (FAILED(rs->Read(b, sizeof b, &got)) || got == 0) {
                    break;
                }
                acc.insert(acc.end(), b, b + got);
                at = findFrame(acc, 0, radioAac, f);
                if (at >= 0 && static_cast<size_t>(at) + f.len + 7 > acc.size()) {
                    at = -1;  // wait until the second header is here too
                }
            }
            if (at < 0) {
                err = L"no " + std::wstring(radioAac ? L"AAC" : L"MP3") + L" audio found in the stream";
            } else {
                acc.erase(acc.begin(), acc.begin() + at);
                if (!makeDecoder(f, err)) {
                } else {
                    const std::wstring nm = st.name.empty() ? fromBytes(rs->icyName) : st.name;
                    setInfo(
                        [&](Info &i) {
                            i.station = nm;
                            i.state = ST_PLAYING;
                        },
                        true);
                    logf("music: radio playing (%s %d Hz %d ch -> %u Hz, %u ch)", radioAac ? "AAC" : "MP3", f.rate,
                         f.ch, wfx->nSamplesPerSec, wfx->nChannels);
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

bool Player::makeDecoder(const FrameInfo &f, std::wstring &err) {
    MFT_REGISTER_TYPE_INFO const in{MFMediaType_Audio, radioAac ? MFAudioFormat_AAC : MFAudioFormat_MP3};
    IMFActivate **acts = nullptr;
    UINT32 n = 0;
    MFTEnumEx(MFT_CATEGORY_AUDIO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
              &in, nullptr, &acts, &n);
    for (UINT32 i = 0; i < n; i++) {
        if (!mft) {
            acts[i]->ActivateObject(IID_PPV_ARGS(&mft));
        }
        acts[i]->Release();
    }
    CoTaskMemFree(static_cast<void *>(acts));
    if (!mft) {
        err = std::wstring(L"Windows has no ") + (radioAac ? L"AAC" : L"MP3") + L" decoder";
        return false;
    }
    IMFMediaType *t = nullptr;
    MFCreateMediaType(&t);
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    t->SetGUID(MF_MT_SUBTYPE, radioAac ? MFAudioFormat_AAC : MFAudioFormat_MP3);
    t->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, static_cast<UINT32>(f.rate));
    t->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, static_cast<UINT32>(f.ch));
    if (radioAac) {
        t->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 1);  // ADTS
        t->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        const uint8_t ud[12] = {1, 0, 0xFE, 0, 0, 0,
                                0, 0, 0,    0, 0, 0};  // HEAACWAVEINFO after the WAVEFORMATEX: payload ADTS
        t->SetBlob(MF_MT_USER_DATA, ud, sizeof ud);
    }
    const HRESULT hr = mft->SetInputType(0, t, 0);
    t->Release();
    if (FAILED(hr)) {
        char b[64];
        snprintf(b, sizeof b, "the decoder refused the stream (0x%08lx)", static_cast<unsigned long>(hr));
        err = fromBytes(b);
        return false;
    }
    if (!pickOutput(err)) {
        return false;
    }
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    flushOut();
    return true;
}

// Decoded audio from the decoder's output into out.
HRESULT Player::drainDecoder(std::vector<uint8_t> &out) {
    for (;;) {
        MFT_OUTPUT_STREAM_INFO si{};
        mft->GetOutputStreamInfo(0, &si);
        IMFSample *smp = nullptr;
        const bool own =
            (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) == 0u;
        if (own) {
            IMFMediaBuffer *mb = nullptr;
            MFCreateMemoryBuffer((std::max)(si.cbSize, static_cast<DWORD>(65536)), &mb);
            MFCreateSample(&smp);
            smp->AddBuffer(mb);
            mb->Release();
        }
        MFT_OUTPUT_DATA_BUFFER db{};
        db.pSample = smp;
        DWORD status = 0;
        HRESULT const hr = mft->ProcessOutput(0, 1, &db, &status);
        if (db.pEvents) {
            db.pEvents->Release();
        }
        IMFSample *got = db.pSample;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {  // e.g. HE-AAC: the real sample rate is known after the first frames
            if (got) {
                got->Release();
            }
            for (int i = 0; i < 200 && queued() > 0; i++) {
                Sleep(5);
            }
            std::wstring err;
            if (!pickOutput(err)) {
                return E_FAIL;
            }
            logf("music: radio format now %u Hz, %u ch", wfx->nSamplesPerSec, wfx->nChannels);
            continue;
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (got) {
                got->Release();
            }
            return S_OK;
        }
        if (FAILED(hr)) {
            if (got) {
                got->Release();
            }
            return hr;
        }
        if (got) {
            IMFMediaBuffer *mb = nullptr;
            if (SUCCEEDED(got->ConvertToContiguousBuffer(&mb)) && mb) {
                BYTE *d = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(mb->Lock(&d, nullptr, &len))) {
                    out.insert(out.end(), d, d + len);
                    mb->Unlock();
                }
                mb->Release();
            }
            got->Release();
        }
    }
}

// Radio: at least ~50 ms of decoded audio into out (blocks on the network).
HRESULT Player::radioChunk(std::vector<uint8_t> &out) {
    out.clear();
    const size_t want = wfx ? static_cast<size_t>(wfx->nAvgBytesPerSec) / 20 : 8192;
    for (int guard = 0; guard < 200 && out.size() < want; guard++) {
        FrameInfo f;
        int const at = findFrame(acc, 0, radioAac, f);
        if (at < 0 || static_cast<size_t>(at) + f.len > acc.size()) {  // need more bytes
            if (at > 0) {
                acc.erase(acc.begin(), acc.begin() + at);
            } else if (at < 0 && acc.size() > 8) {
                acc.erase(acc.begin(), acc.end() - 7);
            }
            uint8_t b[8192];
            ULONG got = 0;
            const HRESULT hr = rs->Read(b, sizeof b, &got);
            if (FAILED(hr)) {
                return hr;
            }
            if (got == 0) {
                return MF_E_END_OF_STREAM;
            }
            acc.insert(acc.end(), b, b + got);
            continue;
        }
        // up to 8 whole frames into one input sample
        size_t end = static_cast<size_t>(at) + f.len;
        for (int k = 1; k < 8; k++) {
            FrameInfo g;
            if (end + 7 > acc.size() || !(radioAac ? adtsHeader(&acc[end], g) : mp3Header(&acc[end], g)) ||
                end + g.len > acc.size()) {
                break;
            }
            end += g.len;
        }
        IMFMediaBuffer *mb = nullptr;
        IMFSample *smp = nullptr;
        MFCreateMemoryBuffer(static_cast<DWORD>(end - at), &mb);
        BYTE *d = nullptr;
        mb->Lock(&d, nullptr, nullptr);
        memcpy(d, &acc[at], end - at);
        mb->Unlock();
        mb->SetCurrentLength(static_cast<DWORD>(end - at));
        MFCreateSample(&smp);
        smp->AddBuffer(mb);
        mb->Release();
        HRESULT hr = mft->ProcessInput(0, smp, 0);
        if (hr == MF_E_NOTACCEPTING) {
            drainDecoder(out);
            hr = mft->ProcessInput(0, smp, 0);
        }
        smp->Release();
        acc.erase(acc.begin(), acc.begin() + static_cast<std::ptrdiff_t>(end));
        if (FAILED(hr)) {
            logf("music: radio decoder input error 0x%08lx, skipping", static_cast<unsigned long>(hr));
            continue;
        }
        hr = drainDecoder(out);
        if (FAILED(hr)) {
            return hr;
        }
    }
    return S_OK;
}

bool Player::open() {
    closeInput();
    eos = false;
    return source == SRC_LOCAL ? openLocal() : openRadio();
}

}  // namespace music
