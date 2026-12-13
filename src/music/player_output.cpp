// player_output.cpp - audio output through XAudio2.
// Part of the music module (see music.h); state shared between its files is declared in music_internal.h.
#include "player.h"
#include "radio_stream.h"

namespace music {

bool Player::engine() {
    if (xa && !ecb.lost) {
        return true;
    }
    if (xa) {
        logf("music: audio device lost, starting again");
        dropVoice();
        if (mv) {
            mv->DestroyVoice();
        }
        mv = nullptr;
        xa->Release();
        xa = nullptr;
        ecb.lost = false;
    }
    if (FAILED(XAudio2Create(&xa, 0, XAUDIO2_DEFAULT_PROCESSOR)) || !xa) {
        xa = nullptr;
        return false;
    }
    xa->RegisterForCallbacks(&ecb);
    if (FAILED(xa->CreateMasteringVoice(&mv))) {
        xa->Release();
        xa = nullptr;
        return false;
    }
    return true;
}

void Player::dropVoice() {
    if (sv) {
        sv->Stop();
        sv->FlushSourceBuffers();
        sv->DestroyVoice();
        sv = nullptr;
    }
}

void Player::applyVolume() {
    if (sv) {
        const float v = static_cast<float>(volume) / 100.0f;
        sv->SetVolume(v * v);
    }
}

UINT32 Player::queued() {
    if (!sv) {
        return 0;
    }
    XAUDIO2_VOICE_STATE s;
    sv->GetState(&s, XAUDIO2_VOICE_NOSAMPLESPLAYED);
    return s.BuffersQueued;
}

UINT64 Player::played() {
    if (!sv) {
        return 0;
    }
    XAUDIO2_VOICE_STATE s;
    sv->GetState(&s, 0);
    return s.SamplesPlayed;
}

void Player::flushOut() {
    if (!sv) {
        return;
    }
    sv->Stop();
    sv->FlushSourceBuffers();
    for (int i = 0; i < 50 && queued() > 0; i++) {
        Sleep(2);
    }
    baseSamples = played();
}

bool Player::voiceFor(const WAVEFORMATEX *f) {
    if (sv && wfx && wfx->nSamplesPerSec == f->nSamplesPerSec && wfx->nChannels == f->nChannels &&
        wfx->wFormatTag == f->wFormatTag && wfx->wBitsPerSample == f->wBitsPerSample) {
        return true;
    }
    dropVoice();
    if (!engine()) {
        return false;
    }
    if (FAILED(xa->CreateSourceVoice(&sv, f, 0, 4.0f, &vcb))) {
        sv = nullptr;
        return false;
    }
    applyVolume();
    baseSamples = 0;
    return true;
}

bool Player::pickOutput(std::wstring &err) {  // float, else 16-bit PCM; then the voice for it
    for (DWORD pass = 0; pass < 2; pass++) {
        for (DWORD i = 0;; i++) {
            IMFMediaType *ot = nullptr;
            if (FAILED(mft->GetOutputAvailableType(0, i, &ot))) {
                break;
            }
            GUID sub{};
            ot->GetGUID(MF_MT_SUBTYPE, &sub);
            if ((pass == 0 && sub == MFAudioFormat_Float) || (pass == 1 && sub == MFAudioFormat_PCM)) {
                if (SUCCEEDED(mft->SetOutputType(0, ot, 0))) {
                    if (wfx) {
                        CoTaskMemFree(wfx);
                        wfx = nullptr;
                    }
                    const HRESULT hr = MFCreateWaveFormatExFromMFMediaType(ot, &wfx, &wfxSize);
                    ot->Release();
                    if (FAILED(hr) || !wfx) {
                        err = L"no audio format";
                        return false;
                    }
                    if (!voiceFor(wfx)) {
                        err = L"cannot open the audio output";
                        return false;
                    }
                    return true;
                }
            }
            ot->Release();
        }
    }
    err = L"the decoder offers no usable output";
    return false;
}

}  // namespace music
