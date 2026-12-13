// draw.cpp - drawing helpers: colours, fonts, text, buttons (the paper-and-ink look of the game's menus).
// Part of the launcher; state and helpers shared between its files are declared in launcher_internal.h.
#include "launcher_internal.h"

// ---------------------------------------------------------------- drawing (the paper-and-ink look of the game's menus)
Color cPaper(255, 238, 231, 208), cInk(255, 38, 34, 30), cGrey(255, 118, 110, 98), cRed(255, 188, 50, 44),
    cDot(255, 160, 152, 136), cBoard(255, 74, 64, 52), cGreen(255, 62, 108, 62), cAmber(255, 170, 110, 20);

FontFamily *g_fam, *g_mono;

void text(Graphics &g, const std::wstring &s, FontFamily const *fam, float px, int style, const Color &c, float x,
          float y, float w, StringAlignment al, bool path) {
    Font const f(fam, px, style, UnitPixel);
    SolidBrush b(c);
    StringFormat sf;
    sf.SetAlignment(al);
    sf.SetTrimming(path ? StringTrimmingEllipsisPath : StringTrimmingEllipsisCharacter);
    sf.SetFormatFlags(StringFormatFlagsNoWrap);
    g.DrawString(s.c_str(), -1, &f, RectF(x, y, w, px * 1.6f), &sf, &b);
}

// Small option hint: wraps onto at most two lines inside its box (clipped there), so a long hint never runs past the
// window.
void hint(Graphics &g, const std::wstring &s, const Color &c, float x, float y, float w, bool bold) {
    Font const f(g_fam, 11.5f, bold ? FontStyleBold : FontStyleRegular, UnitPixel);
    SolidBrush b(c);
    StringFormat sf;
    sf.SetTrimming(StringTrimmingEllipsisWord);
    sf.SetFormatFlags(StringFormatFlagsLineLimit);
    g.DrawString(s.c_str(), -1, &f, RectF(x, y, w, 11.5f * 2.6f), &sf, &b);
}

void roundRect(GraphicsPath &p, float x, float y, float w, float h, float r) {
    p.AddArc(x, y, r * 2, r * 2, 180, 90);
    p.AddArc(x + w - r * 2, y, r * 2, r * 2, 270, 90);
    p.AddArc(x + w - r * 2, y + h - r * 2, r * 2, r * 2, 0, 90);
    p.AddArc(x, y + h - r * 2, r * 2, r * 2, 90, 90);
    p.CloseFigure();
}

void stampButton(Graphics &g, int id, const wchar_t *label, float x, float y, float w, float h, bool filled) {
    g_btns.push_back({id, RectF(x, y, w, h)});
    const bool hot = g_hover == id;
    GraphicsPath p;
    roundRect(p, x, y, w, h, 5);
    const bool solid = filled || hot;
    if (solid) {
        SolidBrush fb(Color(solid && !filled && hot ? 235 : 255, 188, 50, 44));
        g.FillPath(&fb, &p);
    }
    Pen const pen(cRed, filled ? 3.0f : 2.4f);
    g.DrawPath(&pen, &p);
    if (!filled) {
        GraphicsPath p2;
        roundRect(p2, x + 4, y + 4, w - 8, h - 8, 3);
        Pen const p3(cRed, 1.0f);
        g.DrawPath(&p3, &p2);
    }
    text(g, label, g_fam, filled ? 20.0f : 15.0f, FontStyleBold, solid ? cPaper : cRed, x,
         y + (h - (filled ? 20.0f : 15.0f) * 1.25f) / 2, w, StringAlignmentCenter);
}

void label(Graphics &g, const wchar_t *s, float x, float y) {
    text(g, s, g_fam, 13.0f, FontStyleBold, cRed, x, y, 300);
}
