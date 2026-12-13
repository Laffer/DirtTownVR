// ui/music_card.inl - the music player card.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------------------------------------------------------
// Music player popup (v0.9.99): a card under the view with the track / station, progress and volume. Drawn on its own
// thread like the performance overlay; shown for a few seconds when something changes, or until hidden with the
// show-player key.
// ---------------------------------------------------------------------------------------------------------------------------
static const int MUS_W = 640, MUS_H = 196;
static std::atomic<bool> g_musVisible{false};
static bool g_musThreadOn = false;
static std::mutex g_musMx;
static std::vector<unsigned char> g_musPix, g_musNext;
static bool g_musNew = false;

static std::wstring musTime(double s) {
    wchar_t b[32];
    const long t = static_cast<long>(s < 0 ? 0 : s);
    if (t >= 3600) {
        swprintf(b, 32, L"%ld:%02ld:%02ld", t / 3600, (t / 60) % 60, t % 60);
    } else {
        swprintf(b, 32, L"%ld:%02ld", t / 60, t % 60);
    }
    return b;
}

static void drawMusic(const music::Info &mi, std::vector<unsigned char> &out) {
    using namespace Gdiplus;
    Bitmap bmp(MUS_W, MUS_H, PixelFormat32bppARGB);
    {
        Graphics g(&bmp);
        g.Clear(Color(0, 0, 0, 0));
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        FontFamily fh(L"Bahnschrift");
        FontFamily fs(L"Segoe UI");
        FontFamily const *ff = (fh.IsAvailable() != 0) ? &fh : &fs;
        Font const fTitle(ff, 34.0f, FontStyleBold, UnitPixel);
        Font const fSub(ff, 22.0f, FontStyleRegular, UnitPixel);
        Font const fSm(ff, 16.0f, FontStyleBold, UnitPixel);
        const Color cTxt(255, 240, 234, 216);
        const Color cDim(255, 160, 154, 138);
        const Color cGood(255, 96, 200, 104);
        const Color cBad(255, 232, 76, 60);
        const Color cWarn(255, 232, 180, 64);
        const Color cAcc(255, 214, 64, 46);
        auto const text = [&](const std::wstring &t, const Font &f, const Color &c, float x, float y, float w,
                              StringAlignment al) {
            StringFormat sf(StringFormatFlagsNoWrap);
            sf.SetAlignment(al);
            sf.SetTrimming(StringTrimmingEllipsisCharacter);
            SolidBrush br(c);
            g.DrawString(t.c_str(), -1, &f, RectF(x, y, w, f.GetHeight(&g) + 6.0f), &sf, &br);
        };
        {  // card with a red edge on the left
            GraphicsPath gp;
            const float r = 16.0f;
            const float w = static_cast<float>(MUS_W) - 2;
            const float h = static_cast<float>(MUS_H) - 2;
            gp.AddArc(1.0f, 1.0f, 2 * r, 2 * r, 180, 90);
            gp.AddArc(1.0f + w - 2 * r, 1.0f, 2 * r, 2 * r, 270, 90);
            gp.AddArc(1.0f + w - 2 * r, 1.0f + h - 2 * r, 2 * r, 2 * r, 0, 90);
            gp.AddArc(1.0f, 1.0f + h - 2 * r, 2 * r, 2 * r, 90, 90);
            gp.CloseFigure();
            SolidBrush bg(Color(255, 14, 16, 14));  // v0.10.6: solid; "Player opacity" makes it see-through
            g.FillPath(&bg, &gp);
            g.SetClip(&gp);
            SolidBrush edge(cAcc);
            g.FillRectangle(&edge, 0.0f, 0.0f, 8.0f, static_cast<float>(MUS_H));
            g.ResetClip();
        }
        const bool radio = mi.source == music::SRC_RADIO;
        wchar_t s[160];
        // line 1: source, position in the list / station, state
        if (radio) {
            swprintf(s, 160, L"INTERNET RADIO  \x00B7  %d / %d", mi.index + 1, mi.count);
        } else if (mi.count > 0) {
            swprintf(s, 160, L"LOCAL MUSIC  \x00B7  %d / %d%ls", mi.index + 1, mi.count,
                     mi.shuffle ? L"  \x00B7  SHUFFLE" : L"");
        } else {
            swprintf(s, 160, L"LOCAL MUSIC");
        }
        text(s, fSm, cDim, 26, 14, 420, StringAlignmentNear);
        static const wchar_t *stName[] = {L"STOPPED", L"\x25B6  PLAYING", L"\x275A\x275A  PAUSED", L"CONNECTING...",
                                          L"ERROR"};
        const int st = mi.state < 0 || mi.state > 4 ? 0 : mi.state;
        const Color stCol[] = {cDim, cGood, cWarn, cWarn, cBad};
        if (const int ps = g_musPlaceSec.load()) {  // v0.10.0: placing in the cab
            swprintf(s, 160, L"PLACING IN THE CAB  %d", ps);
            text(s, fSm, cWarn, MUS_W - 330.0f, 14, 306, StringAlignmentFar);
        } else {
            text(stName[st], fSm, stCol[st], MUS_W - 230.0f, 14, 206, StringAlignmentFar);
        }
        // lines 2-3: title and artist / album, or for radio the song ("Artist - Title" in the stream) and the station
        std::wstring title = mi.title;
        std::wstring sub;
        if (radio) {
            const size_t dash = title.find(L" - ");
            std::wstring artist;
            if (dash != std::wstring::npos) {
                artist = title.substr(0, dash);
                title = title.substr(dash + 3);
            }
            if (title.empty()) {
                title = mi.station;
            }
            sub = artist.empty() ? mi.station : artist + L"  \x00B7  " + mi.station;
            if (title == mi.station && artist.empty()) {
                sub.clear();
            }
        } else {
            sub = mi.artist;
            if (!mi.album.empty()) {
                sub += (sub.empty() ? L"" : L"  \x00B7  ") + mi.album;
            }
        }
        if (title.empty()) {
            title = radio ? L"No station" : L"No track";
        }
        text(title, fTitle, cTxt, 24, 38, MUS_W - 48.0f, StringAlignmentNear);
        if (st == music::ST_ERROR && !mi.error.empty()) {
            text(mi.error, fSub, cBad, 26, 86, MUS_W - 52.0f, StringAlignmentNear);
        } else {
            text(sub, fSub, cDim, 26, 86, MUS_W - 52.0f, StringAlignmentNear);
        }
        // line 4: progress (local) or LIVE and the listening time (radio)
        const float bx = 26.0f;
        const float by = 134.0f;
        const float bw = 440.0f;
        SolidBrush back(Color(255, 58, 58, 52));
        SolidBrush fill(cAcc);
        if (radio && st != music::ST_ERROR) {
            GraphicsPath lp;
            const float lx = bx;
            const float lw = 58.0f;
            lp.AddRectangle(RectF(lx, by - 9.0f, lw, 24.0f));
            SolidBrush live(st == music::ST_PLAYING ? cAcc : Color(255, 90, 88, 80));
            g.FillPath(&live, &lp);
            text(L"LIVE", fSm, cTxt, lx, by - 7.0f, lw, StringAlignmentCenter);
            if (st == music::ST_PLAYING) {
                text(musTime(mi.pos), fSm, cDim, lx + lw + 12.0f, by - 7.0f, 200, StringAlignmentNear);
            }
        } else if (!radio) {
            g.FillRectangle(&back, bx, by, bw, 8.0f);
            const float f = mi.dur > 0.0 ? static_cast<float>(std::fmin(1.0, mi.pos / mi.dur)) : 0.0f;
            g.FillRectangle(&fill, bx, by, bw * f, 8.0f);
            const std::wstring tt = musTime(mi.pos) + (mi.dur > 0.0 ? L" / " + musTime(mi.dur) : L"");
            text(tt, fSm, cDim, bx + bw + 8.0f, by - 7.0f, MUS_W - (bx + bw + 8.0f) - 24.0f, StringAlignmentFar);
        }
        // line 5: volume
        text(L"VOLUME", fSm, cDim, 26, 160, 90, StringAlignmentNear);
        g.FillRectangle(&back, 108.0f, 167.0f, 180.0f, 6.0f);
        SolidBrush vf(cTxt);
        g.FillRectangle(&vf, 108.0f, 167.0f, 1.8f * static_cast<float>(mi.volume), 6.0f);
        swprintf(s, 160, L"%d %%", mi.volume);
        text(s, fSm, cDim, 296, 160, 80, StringAlignmentNear);
    }
    out.resize(static_cast<size_t>(MUS_W) * MUS_H * 4);
    BitmapData bd{};
    Rect const rc(0, 0, MUS_W, MUS_H);
    if (bmp.LockBits(&rc, ImageLockModeRead, PixelFormat32bppARGB, &bd) == Ok) {
        for (int y = 0; y < MUS_H; y++) {
            const unsigned char *src =
                static_cast<const unsigned char *>(bd.Scan0) + static_cast<size_t>(y) * bd.Stride;
            unsigned char *dst = out.data() + static_cast<size_t>(y) * MUS_W * 4;
            for (int x = 0; x < MUS_W; x++) {
                dst[4 * x + 0] = src[4 * x + 2];
                dst[4 * x + 1] = src[4 * x + 1];
                dst[4 * x + 2] = src[4 * x + 0];
                dst[4 * x + 3] = src[4 * x + 3];
            }
        }
        bmp.UnlockBits(&bd);
    }
}

static DWORD WINAPI musThread(void *) {
    std::vector<unsigned char> img;
    for (;;) {
        if (!g_musVisible) {
            Sleep(50);
            continue;
        }
        drawMusic(music::info(), img);
        if (g_musAlpha < 100) {  // straight (unpremultiplied) alpha: scale the alpha byte only
            const unsigned a = static_cast<unsigned>(g_musAlpha * 256 / 100);
            for (size_t i = 3; i < img.size(); i += 4) {
                img[i] = static_cast<unsigned char>((img[i] * a) >> 8);
            }
        }
        {
            std::lock_guard<std::mutex> const lk(g_musMx);
            g_musNext.swap(img);
            g_musNew = true;
        }
        Sleep(150);
    }
}

// Game thread, once per headset frame: whether the popup shows (a change in the player shows it for the popup time).
static bool musicPopupWanted() {
    if (!g_musStarted) {
        return false;
    }
    const music::Info mi = music::info();
    if (mi.source == music::SRC_RADIO && mi.index >= 0) {
        g_musLastStation = mi.index;
    }
    if (mi.change != g_musSeen) {
        g_musSeen = mi.change;
        musicShow();
    }
    return !g_panelOpen && (g_musPinned || GetTickCount64() < g_musShowUntil);
}
