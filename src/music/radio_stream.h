// radio_stream.h - the IMFByteStream that Media Foundation reads a live radio stream from.
#pragma once
#include "music_internal.h"

namespace music {

// ------------------------------------------------------------------------------------------------ radio stream
// An IMFByteStream fed by an HTTP download thread. Reads block until data arrives. A window of recent data is kept so
// the media source can seek back a little while it probes the format.
class ReadCount final : public IUnknown {
  protected:
    ~ReadCount() = default;  // destroyed by Release() only (COM reference counting)

  private:
    LONG m_ref = 1;

  public:
    ULONG n = 0;

    STDMETHODIMP QueryInterface(REFIID iid, void **pp) override {
        if (iid == __uuidof(IUnknown)) {
            *pp = this;
            AddRef();
            return S_OK;
        }
        *pp = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return InterlockedIncrement(&m_ref);
    }

    STDMETHODIMP_(ULONG) Release() override {
        const LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) {
            delete this;
        }
        return r;
    }
};

class RadioStream final : public IMFByteStream {
  protected:
    ~RadioStream() = default;  // destroyed by Release() only (COM reference counting)

  private:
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
    void setReq(HINTERNET r) {
        std::lock_guard<std::mutex> const l(m);
        req = r;
    }

    bool isAborted() {
        std::lock_guard<std::mutex> const l(m);
        return aborted;
    }

    void setHeaders(const std::string &ct, const std::string &name, int br) {
        std::lock_guard<std::mutex> const l(m);
        contentType = ct;
        icyName = name;
        bitrate = br;
        headers = true;
        cv.notify_all();
    }

    void setTitle(const std::wstring &t) {
        std::lock_guard<std::mutex> const l(m);
        if (t != title) {
            title = t;
            titleGen++;
        }
    }

    void getTitle(std::wstring &t, unsigned &gen) {
        std::lock_guard<std::mutex> const l(m);
        t = title;
        gen = titleGen;
    }

    void finish(const std::string &err) {
        std::lock_guard<std::mutex> const l(m);
        if (!ended) {
            ended = true;
            if (error.empty()) {
                error = err;
            }
        }
        headers = true;
        cv.notify_all();
    }

    void abort() {
        std::lock_guard<std::mutex> const l(m);
        aborted = true;
        if (req) {
            WinHttpCloseHandle(req);
            req = nullptr;
        }  // makes a blocked WinHttpReadData return
        cv.notify_all();
    }

    HINTERNET takeReq() {
        std::lock_guard<std::mutex> const l(m);
        HINTERNET r = req;
        req = nullptr;
        return r;
    }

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
            if (aborted) {
                return;
            }
            const QWORD fl2 = pos > HIST ? pos - HIST : 0;
            size_t const room = static_cast<size_t>(CAP - (written - fl2));
            size_t const k = n < room ? n : room;
            for (size_t i = 0; i < k;) {  // copy, wrapping round the ring
                const size_t at = static_cast<size_t>((written + i) % CAP);
                const size_t run = (std::min)(k - i, CAP - at);
                memcpy(&ring[at], d + i, run);
                i += run;
            }
            written += k;
            d += k;
            n -= k;
            cv.notify_all();
        }
    }

    // --- IUnknown
    STDMETHODIMP QueryInterface(REFIID iid, void **pp) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFByteStream)) {
            *pp = static_cast<IMFByteStream *>(this);
            AddRef();
            return S_OK;
        }
        *pp = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return InterlockedIncrement(&m_ref);
    }

    STDMETHODIMP_(ULONG) Release() override {
        const LONG r = InterlockedDecrement(&m_ref);
        if (r == 0) {
            delete this;
        }
        return r;
    }

    // --- IMFByteStream
    // The MP3 / AAC sources refuse a stream that is not seekable (MF_E_BYTESTREAM_NOT_SEEKABLE). It is: within the data
    // kept.
    STDMETHODIMP GetCapabilities(DWORD *c) override {
        *c = MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE | MFBYTESTREAM_IS_REMOTE | MFBYTESTREAM_HAS_SLOW_SEEK;
        return S_OK;
    }

    STDMETHODIMP GetLength(QWORD *l) override {
        *l = 1ull << 40;
        return S_OK;
    }  // a live stream has no length; a large one keeps the probing sane

    STDMETHODIMP SetLength(QWORD) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP GetCurrentPosition(QWORD *p) override {
        std::lock_guard<std::mutex> const l(m);
        *p = phantom ? phantomPos : pos;
        return S_OK;
    }

    STDMETHODIMP SetCurrentPosition(QWORD p) override {
        std::unique_lock<std::mutex> l(m);
        const QWORD oldest = written > CAP ? written - CAP : 0;
        if (p < oldest) {
            return E_INVALIDARG;
        }
        if (p >
            written + (1u << 20)) {  // the source looks for tags at the "end" of a live stream: there is nothing there
            phantom = true;
            phantomPos = p;
            return S_OK;
        }
        phantom = false;
        if (p > written) {
            cv.wait_for(l, std::chrono::seconds(15), [&] { return written >= p || ended || aborted; });
        }
        if (aborted) {
            return E_ABORT;
        }
        if (p > written) {
            return E_INVALIDARG;
        }
        pos = p;
        cv.notify_all();
        return S_OK;
    }

    STDMETHODIMP IsEndOfStream(BOOL *e) override {
        std::lock_guard<std::mutex> const l(m);
        *e = static_cast<BOOL>(phantom || (ended && pos >= written));
        return S_OK;
    }

    STDMETHODIMP Read(BYTE *pb, ULONG cb, ULONG *pcb) override {
        std::unique_lock<std::mutex> l(m);
        *pcb = 0;
        if (phantom) {
            return S_OK;
        }
        if (!cv.wait_for(l, std::chrono::seconds(20), [&] { return written > pos || ended || aborted; })) {
            return MF_E_NET_READ;
        }
        if (aborted) {
            return E_ABORT;
        }
        const QWORD avail = written - pos;
        const ULONG k = static_cast<ULONG>((std::min)(static_cast<QWORD>(cb), avail));
        for (ULONG i = 0; i < k;) {
            const size_t at = static_cast<size_t>((pos + i) % CAP);
            const size_t run = (std::min)(static_cast<size_t>(k - i), CAP - at);
            memcpy(pb + i, &ring[at], run);
            i += static_cast<ULONG>(run);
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
        if (FAILED(h2)) {
            return h2;
        }
        res->SetStatus(hr);
        h2 = MFInvokeCallback(res);
        res->Release();
        return h2;
    }

    STDMETHODIMP EndRead(IMFAsyncResult *res, ULONG *pcb) override {
        *pcb = 0;
        IUnknown *o = nullptr;
        if (SUCCEEDED(res->GetObject(&o)) && o) {
            *pcb = static_cast<ReadCount *>(o)->n;
            o->Release();
        }
        return res->GetStatus();
    }

    STDMETHODIMP Write(const BYTE *, ULONG, ULONG *) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP BeginWrite(const BYTE *, ULONG, IMFAsyncCallback *, IUnknown *) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP EndWrite(IMFAsyncResult *, ULONG *) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP Seek(MFBYTESTREAM_SEEK_ORIGIN o, LONGLONG off, DWORD, QWORD *cur) override {
        QWORD base = 0;
        if (o == msoCurrent) {
            std::lock_guard<std::mutex> const l(m);
            base = phantom ? phantomPos : pos;
        }
        const HRESULT hr = SetCurrentPosition(static_cast<QWORD>(static_cast<LONGLONG>(base) + off));
        if (cur) {
            std::lock_guard<std::mutex> const l(m);
            *cur = phantom ? phantomPos : pos;
        }
        return hr;
    }

    STDMETHODIMP Flush() override {
        return S_OK;
    }

    STDMETHODIMP Close() override {
        return S_OK;
    }
};

}  // namespace music
