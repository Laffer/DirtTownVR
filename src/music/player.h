// player.h - the player that runs on the music thread: XAudio2 callbacks and the Player class.
// Its methods are defined in player.cpp, player_library.cpp, player_output.cpp and player_input.cpp.
#pragma once
#include "music_internal.h"

namespace music {

// ------------------------------------------------------------------------------------------------ audio output
struct VoiceCb : public IXAudio2VoiceCallback {
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    void STDMETHODCALLTYPE OnBufferEnd(void *) override {
        SetEvent(ev);
    }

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

    void STDMETHODCALLTYPE OnCriticalError(HRESULT) override {
        lost = true;
    }  // e.g. the audio device went away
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
    IMFTransform *mft = nullptr;  // radio: the MP3 / AAC decoder
    bool radioAac = false;
    std::vector<uint8_t> acc;  // radio: received bytes not yet fed to the decoder
    std::vector<uint8_t> pcmOut;
    unsigned titleGen = 0;
    bool eos = false;
    int failStreak = 0;
    ULONGLONG retryAt = 0;
    std::mt19937 rng{(unsigned)GetTickCount64()};

    void setInfo(const std::function<void(Info &)> &f, bool changed);
    void setState(int st, const std::wstring &err = std::wstring());

    // --- library / stations
    void scan(const std::wstring &dir, int depth);
    void makeOrder(int keepFile);
    void loadLibrary(int keepFile);
    void loadStations();

    // --- output
    bool engine();
    void dropVoice();
    void applyVolume();
    UINT32 queued();
    UINT64 played();
    void flushOut();
    bool voiceFor(const WAVEFORMATEX *f);

    // --- input
    void closeInput();
    bool setupReader(std::wstring &err);
    void tags(const std::wstring &path, std::wstring &title, std::wstring &artist, std::wstring &album);
    bool openLocal();
    int lastFile = -1;
    bool openRadio();
    bool pickOutput(std::wstring &err);
    bool makeDecoder(const FrameInfo &f, std::wstring &err);
    HRESULT drainDecoder(std::vector<uint8_t> &out);
    HRESULT radioChunk(std::vector<uint8_t> &out);
    bool open();

    // --- commands
    void step(int dir);
    void publishIdle();
    double curPos();
    void doPause();
    void doPlay();
    void handle(const Cmd &c);

    // --- the loop
    void run();
};

}  // namespace music
