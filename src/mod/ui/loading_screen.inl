// ui/loading_screen.inl - GDI+ set-up and text helpers shared by the menu images, and the loading screen image.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// Paper-and-stationery look to match the game's own menus (cream sheets, ink rules, red stamps), drawn with GDI+.
static ULONG_PTR g_gdipTok = 0;
static float g_arFrac = 1.0f;

static std::wstring wide(const char *s) {  // v0.9.99: UTF-8 when the text is valid UTF-8 (song titles), else Latin-1
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, nullptr, 0);
    if (n > 1) {
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, &w[0], n);
        w.resize(static_cast<size_t>(n) - 1);
        return w;
    }
    std::wstring w;
    while ((*s) != 0) {
        w.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*s++)));
    }
    return w;
}

static void ensureGdip() {
    static std::mutex m;
    std::lock_guard<std::mutex> const lk(m);
    if (g_gdipTok != 0u) {
        return;
    }
    Gdiplus::GdiplusStartupInput const gin;
    Gdiplus::GdiplusStartup(&g_gdipTok, &gin, nullptr);
}

static const wchar_t *kLoadTips[] = {
    L"Packing the dirt, one lap at a time...",
    L"Watering the track. Mud is a feature.",
    L"Checking tyre pressure. Mostly guessing.",
    L"Sliding sideways is still a form of forward.",
    L"Tightening the roll cage...",
    L"Warming up the engine and your nerves.",
    L"Brake late, pray early.",
    L"Loading dust. Lots of dust.",
    L"Finding grip. Please hold...",
    L"Polishing the trophy. It'll get dirty anyway.",
    L"The flagger is still looking for the flag.",
    L"Mud on the visor, smile on the face.",
    L"Tearing down the wall... again.",
    L"Digging deeper...",
    L"Moving dirt from here to there. Mostly there.",
    L"The hole is always bigger than you planned.",
    L"Sharpening the bucket teeth.",
    L"Dirt is just earth with an attitude.",
    L"Checking the dig site for buried regrets.",
    L"Dig first, ask questions later.",
    L"Hydraulics warming up. So is the coffee.",
    L"Shovel-ready since forever.",
    L"Dumping the load. Gently. Okay, not gently.",
    L"Digging a hole. Filling a different hole. Nobody asked why.",
    L"Moving the pile from the left pile to the right pile. Productivity!",
    L"If it's not buried, was it ever lost?",
    L"Excavating the answers. Found a boot.",
    L"Gravity does the heavy lifting. We just supervise.",
    L"Dirt under the nails, dirt on the screen, dirt in the soul.",
    L"Building a mountain, one scoop at a time.",
    L"Please do not dig up the cables. Again.",
    L"Local worm files complaint about the construction noise.",
    L"Dirt: now loading at 100% organic.",
};

// Loading screen (drawn on the watchdog thread, 640 x 320): a job ticket with a turning ring, same paper-and-ink style.
static void loadingRender(double t, uint8_t *rgba, uint32_t W, uint32_t H) {
    using namespace Gdiplus;
    ensureGdip();
    static HDC dc = nullptr;
    static void *bits = nullptr;
    if (!dc) {
        HDC sdc = GetDC(nullptr);
        dc = CreateCompatibleDC(sdc);
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = static_cast<LONG>(W);
        bi.bmiHeader.biHeight = -static_cast<LONG>(H);
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        HBITMAP bm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, sdc);
        if (!bm || !bits) {
            dc = nullptr;
            return;
        }
        SelectObject(dc, bm);
    }
    {
        Graphics g(dc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        std::unique_ptr<FontFamily> famP(new FontFamily(L"Bahnschrift"));
        if (famP->IsAvailable() == 0) {
            famP.reset(new FontFamily(L"Segoe UI"));
        }
        std::unique_ptr<FontFamily> monoP(new FontFamily(L"Consolas"));
        if (monoP->IsAvailable() == 0) {
            monoP.reset(new FontFamily(L"Courier New"));
        }
        FontFamily const &fam = *famP;
        FontFamily const &mono = *monoP;
        const Color cInk(255, 38, 34, 30);
        const Color cGrey(255, 118, 110, 98);
        const Color cRed(255, 188, 50, 44);
        const Color cTicket(255, 241, 228, 162);
        g.Clear(Color(255, 24, 26, 24));
        g.TranslateTransform(static_cast<float>(W) / 2, static_cast<float>(H) / 2);
        g.RotateTransform(-1.2f);
        g.TranslateTransform(-static_cast<float>(W) / 2, -static_cast<float>(H) / 2);
        SolidBrush sh(Color(90, 0, 0, 0));
        SolidBrush tk(cTicket);
        SolidBrush ink(cInk);
        g.FillRectangle(&sh, 38.0f, 38.0f, 568.0f, 250.0f);
        g.FillRectangle(&tk, 32.0f, 30.0f, 568.0f, 250.0f);
        Pen const edge(Color(255, 206, 190, 120), 2.0f);
        g.DrawRectangle(&edge, 32.0f, 30.0f, 568.0f, 250.0f);
        SolidBrush bInk(cInk);
        SolidBrush bGrey(cGrey);
        SolidBrush const bRed(cRed);
        StringFormat const nf(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
        Font const fTop(&mono, 20.0f, FontStyleBold, UnitPixel);
        Font const fBig(&fam, 68.0f, FontStyleBold, UnitPixel);
        Font const fSub(&fam, 22.0f, FontStyleBold, UnitPixel);
        g.DrawString(L"DIRT TOWN VR", -1, &fTop, PointF(60.0f, 50.0f), &nf, &bGrey);
        g.FillRectangle(&ink, 60.0f, 80.0f, 512.0f, 3.0f);
        // turning ring: a red arc of 100 degrees chasing round a pale track
        const float cx = 130.0f;
        const float cy = 185.0f;
        const float R = 52.0f;
        Pen const track(Color(255, 214, 198, 134), 13.0f);
        Pen arc(cRed, 13.0f);
        arc.SetStartCap(LineCapRound);
        arc.SetEndCap(LineCapRound);
        g.DrawEllipse(&track, cx - R, cy - R, 2 * R, 2 * R);
        const float a0 = static_cast<float>(std::fmod(t * 240.0, 360.0));
        g.DrawArc(&arc, cx - R, cy - R, 2 * R, 2 * R, a0 - 90.0f, 100.0f);
        if (g_flat) {  // v0.9.97: flat mode panel instead of the loading text
            g.DrawString(L"FLAT MODE", -1, &fBig, PointF(206.0f, 116.0f), &nf, &bInk);
            Font const fTip(&fam, 19.0f, FontStyleBold, UnitPixel);
            StringFormat const wf;
            const std::string k8 = vkDisplay(g_keyFlat);
            const std::wstring msg = L"Playing on the monitor. Press " + std::wstring(k8.begin(), k8.end()) +
                                     L" or the VR menu key to return to VR.";
            g.DrawString(msg.c_str(), -1, &fTip, RectF(206.0f, 208.0f, 372.0f, 64.0f), &wf, &bGrey);
            goto done;
        }
        {
            const int dots = static_cast<int>(t * 2.5) % 4;
            std::wstring lt = L"LOADING";
            for (int i = 0; i < dots; i++) {
                lt += L'.';
            }
            g.DrawString(lt.c_str(), -1, &fBig, PointF(206.0f, 116.0f), &nf, &bInk);
            static double lastT = 1e9;
            static int tipBase = -1;
            const int nTips = static_cast<int>(sizeof kLoadTips / sizeof kLoadTips[0]);
            if (t < lastT || tipBase < 0) {
                tipBase = (tipBase < 0 ? static_cast<int>(GetTickCount64() / 7 % static_cast<unsigned>(nTips))
                                       : tipBase + 1 +
                                             static_cast<int>(t * 1000.0) %
                                                 3);  // a new loading started: begin on a different phrase
            }
            lastT = t;
            const int tip = (tipBase + static_cast<int>(t / 5.0)) % nTips;  // then a new phrase every 5 s
            Font const fTip(&fam, 19.0f, FontStyleBold, UnitPixel);
            StringFormat const wf;
            g.DrawString(kLoadTips[tip], -1, &fTip, RectF(206.0f, 208.0f, 372.0f, 64.0f), &wf, &bGrey);
        }
    done:;
    }
    GdiFlush();
    const uint8_t *src = static_cast<const uint8_t *>(bits);
    for (size_t i = 0; i < static_cast<size_t>(W) * H; i++) {
        rgba[4 * i + 0] = src[4 * i + 2];
        rgba[4 * i + 1] = src[4 * i + 1];
        rgba[4 * i + 2] = src[4 * i + 0];
        rgba[4 * i + 3] = 255;
    }
}
