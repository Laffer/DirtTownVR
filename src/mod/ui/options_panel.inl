// ui/options_panel.inl - drawing the VR menu image (drawPanel).
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
static bool ffbOverlayOn() {
    return g_ffbOn && g_ffbDbgMode != 0;
}

static void drawPanel() {
    using namespace Gdiplus;
    if (!g_pdc) {
        ensureGdip();
        HDC sdc = GetDC(nullptr);
        g_pdc = CreateCompatibleDC(sdc);
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = PANEL_W;
        bi.bmiHeader.biHeight = -PANEL_H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        g_pbmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &g_pbits, nullptr, 0);
        ReleaseDC(nullptr, sdc);
        if (!g_pbmp || !g_pbits) {
            return;
        }
        SelectObject(g_pdc, g_pbmp);
        g_panelPix.assign(static_cast<size_t>(PANEL_W) * PANEL_H * 4, 255);
    }
    if (!g_pbits) {
        return;
    }
    {
        Graphics g(g_pdc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);

        std::unique_ptr<FontFamily> fh(new FontFamily(L"Bahnschrift"));
        if (fh->IsAvailable() == 0) {
            fh.reset(new FontFamily(L"Segoe UI"));
        }
        std::unique_ptr<FontFamily> fm(new FontFamily(L"Consolas"));
        if (fm->IsAvailable() == 0) {
            fm.reset(new FontFamily(L"Courier New"));
        }
        std::vector<std::unique_ptr<Font>> fontPool;
        auto F = [&](bool mono, float px, bool bold) -> Font & {
            fontPool.emplace_back(
                new Font(mono ? fm.get() : fh.get(), px, bold ? FontStyleBold : FontStyleRegular, UnitPixel));
            return *fontPool.back();
        };
        const Color cPaper(255, 238, 231, 208);
        const Color cInk(255, 38, 34, 30);
        const Color cGrey(255, 118, 110, 98);
        const Color cRed(255, 188, 50, 44);
        const Color cDot(255, 160, 152, 136);
        const Color cTable(255, 60, 66, 54);
        const Color cTicket(255, 241, 228, 162);
        auto text = [&](const std::wstring &t, const Font &f, const Color &c, float x, float y, float w,
                        StringAlignment al, float h = 80.0f) {
            StringFormat sf(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
            sf.SetAlignment(al);
            SolidBrush br(c);
            g.DrawString(t.c_str(), -1, &f, RectF(x, y, w, h), &sf, &br);
        };
        auto const textW = [&](const std::wstring &t, const Font &f) {
            StringFormat const sf(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
            RectF bb;
            g.MeasureString(t.c_str(), -1, &f, PointF(0, 0), &sf, &bb);
            return bb.Width;
        };
        auto rrect = [&](GraphicsPath &gp, float x, float y, float w, float h, float r) {
            gp.AddArc(x, y, 2 * r, 2 * r, 180, 90);
            gp.AddArc(x + w - 2 * r, y, 2 * r, 2 * r, 270, 90);
            gp.AddArc(x + w - 2 * r, y + h - 2 * r, 2 * r, 2 * r, 0, 90);
            gp.AddArc(x, y + h - 2 * r, 2 * r, 2 * r, 90, 90);
            gp.CloseFigure();
        };
        auto const stamp = [&](float cx, float cy, float w, float h, float ang, const std::wstring &t, float fpx) {
            g.TranslateTransform(cx, cy);
            g.RotateTransform(ang);
            GraphicsPath o;
            GraphicsPath i;
            rrect(o, -w / 2, -h / 2, w, h, 6);
            rrect(i, -w / 2 + 5, -h / 2 + 5, w - 10, h - 10, 3);
            SolidBrush tint(Color(255, 240, 218, 208));
            g.FillPath(&tint, &o);
            Pen const p1(cRed, 3.0f);
            Pen const p2(cRed, 1.5f);
            g.DrawPath(&p1, &o);
            g.DrawPath(&p2, &i);
            Font const &f = F(false, fpx, true);
            text(t, f, cRed, -w / 2, -h / 2 + (h - fpx * 1.25f) / 2, w, StringAlignmentCenter);
            g.ResetTransform();
        };

        g.Clear(cTable);
        const bool countdown = !g_panelOpen && arActive();
        if (countdown) {  // job ticket with a ring that empties
            g.TranslateTransform(390, 350);
            g.RotateTransform(-1.2f);
            g.TranslateTransform(-390, -350);
            SolidBrush sh(Color(90, 0, 0, 0));
            SolidBrush tk(cTicket);
            g.FillRectangle(&sh, 78.0f, 82.0f, 640.0f, 560.0f);
            g.FillRectangle(&tk, 70.0f, 70.0f, 640.0f, 560.0f);
            Pen const edge(Color(255, 206, 190, 120), 2.0f);
            g.DrawRectangle(&edge, 70.0f, 70.0f, 640.0f, 560.0f);
            SolidBrush ink(cInk);
            g.FillRectangle(&ink, 100.0f, 150.0f, 580.0f, 4.0f);
            Pen const ringBg(Color(255, 214, 198, 134), 16.0f);
            Pen ring(cRed, 16.0f);
            ring.SetStartCap(LineCapRound);
            ring.SetEndCap(LineCapRound);
            g.DrawEllipse(&ringBg, 240.0f, 230.0f, 300.0f, 300.0f);
            const float frac = g_arFrac < 0 ? 0 : (g_arFrac > 1 ? 1 : g_arFrac);
            if (frac > 0.004f) {
                g.DrawArc(&ring, 240.0f, 230.0f, 300.0f, 300.0f, -90.0f, 360.0f * frac);
            }
            char num[16];
            snprintf(num, sizeof num, "%d", g_arShown > 0 ? g_arShown : 1);
            Font const &fBig = F(false, 190, true);
            {  // outline the digits and centre their bounding box on the ring (390, 380)
                FontFamily fam;
                fBig.GetFamily(&fam);
                GraphicsPath np;
                StringFormat const nsf(StringFormatFlagsNoWrap);
                np.AddString(wide(num).c_str(), -1, &fam, FontStyleBold, 190.0f, PointF(0.0f, 0.0f), &nsf);
                RectF bb;
                np.GetBounds(&bb);
                Matrix mv;
                mv.Translate(390.0f - (bb.X + bb.Width / 2.0f), 380.0f - (bb.Y + bb.Height / 2.0f));
                np.Transform(&mv);
                SolidBrush numInk(cInk);
                g.FillPath(&numInk, &np);
            }
            stamp(560, 214, 230, 46, -5.0f, L"RECENTERING", 24);
            Font const &fTxt = F(true, 17, true);
            text(L"SIT IN YOUR DRIVING POSITION, LOOK STRAIGHT AHEAD.", fTxt, cInk, 80, 548, 620,
                 StringAlignmentCenter);
            text(L"PRESS THE RECENTER KEY TO SKIP THE WAIT.", fTxt, cGrey, 80, 578, 620, StringAlignmentCenter);
            g.ResetTransform();
        } else if (!g_panelOpen && ffbOverlayOn()) {  // force feedback debug overlay (v0.9.70): live output per device
            SolidBrush bg(Color(235, 24, 26, 22));
            g.FillRectangle(&bg, 0.0f, 0.0f, static_cast<float>(PANEL_W), static_cast<float>(PANEL_H));
            Font const &fH = F(false, 26, true);
            Font &fL = F(false, 19, false);
            Font &fV = F(true, 17, true);
            Font const &fS = F(true, 15, false);
            const Color cTxt(255, 232, 226, 208);
            const Color cDim(255, 150, 146, 132);
            const Color cBar(255, 214, 160, 60);
            const Color cTool(255, 120, 190, 120);
            const Color cNeg(255, 110, 170, 230);
            text(L"FORCE FEEDBACK  DEBUG", fH, cTxt, 20, 10, 740, StringAlignmentNear);
            int shown[2];
            int ns = 0;
            if ((g_ffbDbgMode & 1) != 0) {
                shown[ns++] = 0;
            }
            if ((g_ffbDbgMode & 2) != 0) {
                shown[ns++] = 1;
            }
            const float colW = static_cast<float>(PANEL_W - 40) / static_cast<float>(ns);
            for (int c = 0; c < ns; c++) {
                const int r = shown[c];
                const FfbDbg d = g_ffbDbg[r];
                const float x0 = 20.0f + static_cast<float>(c) * colW;
                const float bx = x0 + 150.0f;
                const float bw = colW - 175.0f;
                std::wstring const title = (r != 0) ? L"JOYSTICK" : L"WHEEL";
                text(title, fH, (r != 0) ? cTool : cBar, x0, 52, colW - 10, StringAlignmentNear);
                text(d.on ? wide(d.name) : std::wstring(L"(no device)"), fS, cDim, x0, 86, colW - 10,
                     StringAlignmentNear);
                text(d.test ? L"TEST"
                            : (d.tp ? (g_ffbTp ? L"THIRD PERSON (tool effects)" : L"THIRD PERSON (off, light centring)")
                                    : (d.live ? L"DRIVING" : L"IDLE (light centring)")),
                     fS, d.test ? cRed : cDim, x0, 106, colW - 10, StringAlignmentNear);
                float y = 138.0f;
                auto const bar = [&](const wchar_t *lab, float v, bool sgn, const Color &col, const wchar_t *extra) {
                    text(lab, fL, cTxt, x0, y, 150, StringAlignmentNear);
                    SolidBrush back(Color(255, 52, 54, 48));
                    SolidBrush fill(col);
                    SolidBrush neg(cNeg);
                    g.FillRectangle(&back, bx, y + 4.0f, bw, 18.0f);
                    if (sgn) {
                        const float m = bx + bw * 0.5f;
                        const float w = clampf(v, -1.0f, 1.0f) * bw * 0.5f;
                        if (w >= 0) {
                            g.FillRectangle(&fill, m, y + 4.0f, w, 18.0f);
                        } else {
                            g.FillRectangle(&neg, m + w, y + 4.0f, -w, 18.0f);
                        }
                        Pen const mid(cDim, 1.0f);
                        g.DrawLine(&mid, m, y + 2.0f, m, y + 24.0f);
                    } else {
                        g.FillRectangle(&fill, bx, y + 4.0f, clampf(v, 0.0f, 1.0f) * bw, 18.0f);
                    }
                    wchar_t num[48];
                    if (extra) {
                        swprintf(num, 48, L"%+.2f %s", v, extra);
                    } else {
                        swprintf(num, 48, sgn ? L"%+.2f" : L"%.2f", v);
                    }
                    text(num, fV, cTxt, bx + 4.0f, y + 3.0f, bw - 8.0f, StringAlignmentFar);
                    y += 34.0f;
                };
                if (!d.on) {
                    continue;
                }
                bar(L"Centring", d.spring, false, cBar, nullptr);
                bar(L"Damper", d.damper, false, cBar, nullptr);
                bar((r != 0) ? L"Push X" : L"Push", d.x, true, cBar, nullptr);
                if (r != 0) {
                    bar(L"Push Y", d.y, true, cBar, nullptr);
                }
                wchar_t hz[16];
                swprintf(hz, 16, L"%.0f Hz", d.hz);
                bar(L"Rumble", d.rumble, false, cBar, hz);
                bar(L"  slope", d.slope, false, cDim, nullptr);
                bar(L"  load", d.load, false, cDim, nullptr);
                bar(L"  jolt", d.jolt, false, cDim, nullptr);
                if (r != 0) {
                    wchar_t en[24];
                    swprintf(en, 24, L"%.0f ent.", d.entries);
                    bar(L"Tool", d.tool, false, cTool, en);
                    bar(L"  grinding", d.grind, false, cTool, nullptr);
                    bar(L"  thud", d.thud, false, cTool, nullptr);
                    bar(L"  emptying", d.dump, false, cTool, nullptr);
                }
            }
            text(L"VR menu > FFB > Debug overlay to switch off", fS, cDim, 20, static_cast<float>(PANEL_H) - 30.0f, 740,
                 StringAlignmentNear);
        } else {
            SolidBrush sh(Color(90, 0, 0, 0));
            SolidBrush paper(cPaper);
            SolidBrush ink(cInk);
            g.FillRectangle(&sh, 24.0f, 38.0f, 736.0f, 650.0f);
            g.FillRectangle(&paper, 16.0f, 28.0f, 736.0f, 650.0f);
            Pen const edge(Color(255, 205, 197, 172), 2.0f);
            g.DrawRectangle(&edge, 16.0f, 28.0f, 736.0f, 650.0f);
            {  // clipboard clip
                GraphicsPath cp;
                rrect(cp, 318, 6, 132, 46, 8);
                SolidBrush metal(Color(255, 150, 152, 148));
                SolidBrush slot(Color(255, 96, 98, 96));
                g.FillPath(&metal, &cp);
                g.FillRectangle(&slot, 340.0f, 24.0f, 88.0f, 9.0f);
            }
            Font const &fTitle = F(false, 40, true);
            Font const &fSmall = F(false, 16, true);
            Font const &fTab = F(false, NTAB > 10 ? 11 : 12, true);
            text(L"VR OPTIONS", fTitle, cInk, 48, 58, 420, StringAlignmentNear);
            text(L"DIRT TOWN", fSmall, cGrey, 500, 84, 232, StringAlignmentFar);
            text(g_menuDrag ? L"MOVING..." : L"DRAG TITLE: MOVE   RIGHT CLICK: CENTRE", F(false, 11, true),
                 g_menuDrag ? cRed : cGrey, 300, 62, 432, StringAlignmentFar);
            g.FillRectangle(&ink, 48.0f, 116.0f, 684.0f, 4.0f);
            g_panelHits.clear();
            auto mcIn = [&](float x0, float y0, float x1, float y1) {
                return g_mcx >= x0 && g_mcx <= x1 && g_mcy >= y0 && g_mcy <= y1;
            };
            for (int t = 0; t < NTAB; t++) {
                std::string up = TAB_NAMES[t];
                for (char &ch : up) {
                    ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));
                }
                const float w = 684.0f / static_cast<float>(NTAB);
                const float x0 = 48.0f + static_cast<float>(t) * w;
                g_panelHits.push_back({x0, 134.0f, x0 + w, 182.0f, 0, t});
                if (t == g_panelTab) {
                    stamp(x0 + w / 2, 156, w - 4, 40, -2.0f, wide(up.c_str()), NTAB > 10 ? 12 : 13);
                } else {
                    text(wide(up.c_str()), fTab, cGrey, x0, 144, w, StringAlignmentCenter);
                }
            }
            Font const &fLab = F(false, 24, false);
            Font const &fLabSel = F(false, 24, true);
            Font const &fVal = F(true, 22, true);
            Font const &fHint = F(true, 14, true);
            const int n = tabCount(g_panelTab);
            // SimHub tab: tighter rows, the info lines below need the room. Other tabs: 46 px, tighter when more than 8
            // rows (v0.9.89: rows past 8 ran into the footer at y 598). v0.9.98: never below 34 px; a tab with more
            // rows than fit scrolls.
            const float rowH =
                g_panelTab == 6
                    ? 34.0f
                    : (g_panelTab == 8 ? 37.0f
                                       : ((g_panelTab == 4 || g_panelTab == 5)
                                              ? 40.0f
                                              : (n > 8 ? std::fmax(386.0f / static_cast<float>(n), 34.0f) : 46.0f)));
            const int vis = (std::max)(1, static_cast<int>(394.0f / rowH));
            int &scr = g_panelScroll[g_panelTab];
            g_panelVis = vis;
            if (g_panelSel != g_panelSelShown ||
                g_panelTab != g_panelTabShown) {  // the selection moved (keys / gamepad / click): keep it in view
                if (g_panelSel < scr) {
                    scr = g_panelSel;
                }
                if (g_panelSel >= scr + vis) {
                    scr = g_panelSel - vis + 1;
                }
                g_panelSelShown = g_panelSel;
                g_panelTabShown = g_panelTab;
            }
            if (scr > n - vis) {
                scr = n - vis;
            }
            if (scr < 0) {
                scr = 0;
            }
            if (n > vis) {
                wchar_t sr[96];
                swprintf(sr, 96, L"%ls ROWS %d-%d OF %d %ls  \x00B7  MOUSE WHEEL SCROLLS", scr > 0 ? L"\x25B2" : L"",
                         scr + 1, scr + vis, n, scr + vis < n ? L"\x25BC" : L"");
                text(sr, fHint, cRed, 48, 184, 684, StringAlignmentFar);
            }
            for (int row = scr; row < n && row < scr + vis; row++) {
                const int id = TAB_ITEMS[g_panelTab][row];
                char name[96];
                char val[96];
                panelItem(id, name, sizeof name, val, sizeof val);
                char *br = strchr(name, '[');
                if (br) {
                    *br = 0;
                    for (char *q = br - 1; q >= name && *q == ' '; --q) {
                        *q = 0;
                    }
                }
                const float y = 204.0f + static_cast<float>(row - scr) * rowH;
                g_panelHits.push_back({58.0f, y - 7.0f, 742.0f, y + std::fmin(35.0f, rowH - 8.0f), 1, row});
                const bool sel = row == g_panelSel;
                const std::wstring lab = wide(name);
                const Font &fl = sel ? fLabSel : fLab;
                text(lab, fl, sel ? cInk : Color(255, 72, 66, 58), 72, y, 400, StringAlignmentNear);
                const float labEnd = 72 + textW(lab, fl);
                float valStart = 724;
                const std::string v = val;
                const bool isToggle = id != 9 && id != 54 && id != 70 && (v == "On" || v.rfind("Off", 0) == 0);
                if (isToggle) {
                    const bool on = v == "On";
                    Pen const box(cInk, 2.5f);
                    g.DrawRectangle(&box, 702.0f, y + 1.0f, 26.0f, 26.0f);
                    if (on) {
                        Pen x(cRed, 3.6f);
                        x.SetStartCap(LineCapRound);
                        x.SetEndCap(LineCapRound);
                        g.DrawLine(&x, 705.0f, y + 5.0f, 727.0f, y + 25.0f);
                        g.DrawLine(&x, 727.0f, y + 3.0f, 706.0f, y + 26.0f);
                    }
                    g_panelHits.push_back({694.0f, y - 3.0f, 738.0f, y + 31.0f, 5, row});
                    valStart = 694;
                    if (id == 3 && g_fpOn && g_inVeh) {
                        const std::wstring w = L"PAUSED IN VEHICLE";
                        text(w, fHint, cRed, 694 - 240, y + 6, 240, StringAlignmentFar);
                        valStart = 694 - textW(w, fHint) - 6;
                    }
                } else if (v.empty()) {  // plain action: a button
                    GraphicsPath bp;
                    rrect(bp, 620, y - 1, 108, 30, 4);
                    SolidBrush dark(cInk);
                    g.FillPath(&dark, &bp);
                    text(L"PRESS 5", fHint, cPaper, 620, y + 6, 108, StringAlignmentCenter);
                    g_panelHits.push_back({620.0f, y - 1.0f, 728.0f, y + 29.0f, 4, row});
                    valStart = 610;
                } else if (keyRowPtr(id)) {  // key cap
                    const std::wstring kv = wide(val);
                    const float w = textW(kv, fVal) + 26;
                    GraphicsPath bp;
                    rrect(bp, 728 - w, y - 1, w, 30, 4);
                    SolidBrush cap(Color(255, 248, 243, 226));
                    Pen const cp(cInk, 2.5f);
                    g.FillPath(&cap, &bp);
                    g.DrawPath(&cp, &bp);
                    text(kv, fVal, cInk, 728 - w, y + 1, w, StringAlignmentCenter);
                    g_panelHits.push_back({728.0f - w, y - 1.0f, 728.0f, y + 29.0f, 4, row});
                    valStart = 728 - w - 8;
                } else {
                    const std::wstring vv = wide(val);
                    const bool adj = rowAdjustable(id);
                    const float rx1 = adj ? 690.0f : 728.0f;
                    text(vv, fVal, cInk, rx1 - 300, y + 1, 300, StringAlignmentFar);
                    const float tw = textW(vv, fVal);
                    valStart = rx1 - tw - 4;
                    if (adj) {
                        const float lx = valStart - 30.0f;
                        const float rx = 698.0f;
                        g_panelHits.push_back({lx, y - 3.0f, rx + 30.0f, y + 31.0f, 6,
                                               row});  // v0.9.98: the value control (wheel changes it here only)
                        auto const arrowBtn = [&](float x0, bool left, int kind) {
                            const bool hot = mcIn(x0, y - 3.0f, x0 + 30.0f, y + 31.0f);
                            SolidBrush ab(hot ? cRed : cInk);
                            PointF tri[3];
                            if (left) {
                                tri[0] = PointF(x0 + 19.0f, y + 3.0f);
                                tri[1] = PointF(x0 + 6.0f, y + 14.0f);
                                tri[2] = PointF(x0 + 19.0f, y + 25.0f);
                            } else {
                                tri[0] = PointF(x0 + 11.0f, y + 3.0f);
                                tri[1] = PointF(x0 + 24.0f, y + 14.0f);
                                tri[2] = PointF(x0 + 11.0f, y + 25.0f);
                            }
                            g.FillPolygon(&ab, tri, 3);
                            g_panelHits.push_back({x0, y - 3.0f, x0 + 30.0f, y + 31.0f, kind, row});
                        };
                        arrowBtn(lx, true, 2);
                        arrowBtn(rx, false, 3);
                        valStart = lx - 4;
                    }
                    if (id == 40 || btnRowBind(id) >= 0 || id == 121 || id == 127 || id == 128 || id == 132) {
                        g_panelHits.push_back({id == 40 ? rx1 - tw - 6.0f : 380.0f, y - 3.0f,
                                               id == 40 ? rx1 + 2.0f : 736.0f, y + 31.0f, 4, row});
                    }
                }
                Pen dots(cDot, 1.6f);
                dots.SetDashStyle(DashStyleDot);
                if (valStart - 10 > labEnd + 12) {
                    g.DrawLine(&dots, labEnd + 12, y + 27, valStart - 10, y + 27);
                }
                if (sel) {  // hand-drawn red box around the whole row (padding clear of the text) plus a pencil arrow
                            // in the margin
                    const float bx0 = 58.0f;
                    const float bx1 = 742.0f;
                    const float by0 = y - 7.0f;
                    const float by1 = y + 35.0f;
                    auto const wob = [&](float seed, float amp) {
                        std::vector<PointF> pts;
                        auto const add = [&](float px, float py, int k) {
                            pts.push_back(PointF(px + amp * std::sin(seed + static_cast<float>(k) * 1.7f),
                                                 py + amp * std::sin(seed * 1.3f + static_cast<float>(k) * 2.3f)));
                        };
                        int k = 0;
                        const float c = 9.0f;
                        add(bx0 + c, by0, k++);
                        for (int s = 1; bx0 + 140.0f * static_cast<float>(s) < bx1 - 140.0f; s++) {
                            add(bx0 + 140.0f * static_cast<float>(s), by0, k++);
                        }
                        add(bx1 - c, by0, k++);
                        add(bx1, by0 + c, k++);
                        add(bx1, by1 - c, k++);
                        add(bx1 - c, by1, k++);
                        for (int s = 1; bx1 - 140.0f * static_cast<float>(s) > bx0 + 140.0f; s++) {
                            add(bx1 - 140.0f * static_cast<float>(s), by1, k++);
                        }
                        add(bx0 + c, by1, k++);
                        add(bx0, by1 - c, k++);
                        add(bx0, by0 + c, k++);
                        return pts;
                    };
                    Pen red(cRed, 3.2f);
                    red.SetLineJoin(LineJoinRound);
                    std::vector<PointF> p1 = wob(static_cast<float>(row) * 0.9f + 0.3f, 1.6f);
                    g.DrawClosedCurve(&red, p1.data(), static_cast<INT>(p1.size()), 0.18f);
                    Pen const red2(Color(140, 188, 50, 44), 1.7f);
                    std::vector<PointF> p2 = wob(static_cast<float>(row) * 0.9f + 2.1f, 2.0f);
                    for (PointF &q : p2) {
                        q.X += 1.0f;
                        q.Y += 1.2f;
                    }
                    g.DrawClosedCurve(&red2, p2.data(), static_cast<INT>(p2.size()), 0.18f);
                    Pen arrow(cRed, 3.4f);
                    arrow.SetStartCap(LineCapRound);
                    AdjustableArrowCap cap(4.0f, 4.5f, 1);
                    arrow.SetCustomEndCap(&cap);
                    g.DrawLine(&arrow, 22.0f, y + 13.0f, 46.0f, y + 14.5f);
                }
            }
            Pen dots(cDot, 1.6f);
            dots.SetDashStyle(DashStyleDot);
            g.DrawLine(&dots, 48.0f, 590.0f, 732.0f, 590.0f);
            if (g_panelTab == 4) {
                text(g_simStatus == 0
                         ? L"STATUS:  DISABLED"
                         : (g_simStatus == 1 ? L"STATUS:  IDLE, NOT IN A VEHICLE" : L"STATUS:  SENDING MOTION"),
                     fHint, cInk, 48, 524, 684, StringAlignmentNear);
                text(L"EXPERIMENTAL: data may be jumpy. Keep the rig safe to stop.", fHint, cRed, 48, 544, 684,
                     StringAlignmentNear);
                {
                    char lv[120];
                    snprintf(lv, sizeof lv, "LIVE   PITCH %+.1f   ROLL %+.1f   SPEED %.0f KM/H", g_livePitch,
                             g_liveRoll, g_liveSpeed);
                    text(wide(lv), fHint, cInk, 48, 564, 684, StringAlignmentNear);
                }
            }
            char st[200];
            snprintf(st, sizeof st, "%.0f GAME FPS  |  HEADSET WAIT %.1f MS", g_fps, g_waitAvg);
            for (char *q = st; (*q) != 0; ++q) {
                *q = static_cast<char>(toupper(static_cast<unsigned char>(*q)));
            }
            text(wide(st), fHint, Color(255, 70, 110, 70), 48, 598, 690, StringAlignmentNear);
            text(L"NUMPAD  7 / 9  TAB   \x00B7   8 / 2  SELECT   \x00B7   4 / 6  CHANGE   \x00B7   5  ACTION", fHint,
                 cGrey, 48, 626, 690, StringAlignmentNear);
            text(L"DIRT TOWN VR " VR_VERSION_W L"  \x00B7  MOD BY LAFFER", fHint, cGrey, 48, 598, 684,
                 StringAlignmentFar);
            text(L"F4  CLOSE + SAVE   \x00B7   MOUSE: CLICK / ARROWS / WHEEL   \x00B7   NUMLOCK ON", fHint, cGrey, 48,
                 648, 690, StringAlignmentNear);
            {  // mouse cursor
                PointF cp[7] = {PointF(g_mcx, g_mcy),
                                PointF(g_mcx, g_mcy + 24.0f),
                                PointF(g_mcx + 6.0f, g_mcy + 18.5f),
                                PointF(g_mcx + 11.0f, g_mcy + 29.0f),
                                PointF(g_mcx + 15.0f, g_mcy + 27.0f),
                                PointF(g_mcx + 10.5f, g_mcy + 17.0f),
                                PointF(g_mcx + 18.0f, g_mcy + 17.0f)};
                SolidBrush cf(Color(255, 255, 255, 255));
                Pen co(Color(255, 20, 18, 16), 2.2f);
                co.SetLineJoin(LineJoinRound);
                g.FillPolygon(&cf, cp, 7);
                g.DrawPolygon(&co, cp, 7);
            }
        }
    }
    GdiFlush();
    const unsigned char *src = static_cast<const unsigned char *>(g_pbits);
    for (size_t i = 0; i < static_cast<size_t>(PANEL_W) * PANEL_H; i++) {
        g_panelPix[4 * i + 0] = src[4 * i + 2];
        g_panelPix[4 * i + 1] = src[4 * i + 1];
        g_panelPix[4 * i + 2] = src[4 * i + 0];
        g_panelPix[4 * i + 3] = 255;
    }
    g_panelDirty = false;
}
