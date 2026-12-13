// news.cpp - the update log window (CHANGELOG.md).
// Part of the launcher; state and helpers shared between its files are declared in launcher_internal.h.
#include "launcher_internal.h"

// ---------------------------------------------------------------- update log window
// Separate scrollable window listing what changed in every version, newest first, read from CHANGELOG.md next to the
// launcher (only the "## v..." sections; the development notes before them are skipped).
struct NewsItem {
    int kind;
    std::wstring t;
    float h;
};  // kind: 0 title, 1 version heading, 2 sub heading, 3 text, 4 bullet, 5 sub bullet

static std::vector<NewsItem> g_news;
static HWND g_newsWnd = nullptr;
static int g_newsPos = 0, g_newsTotal = 0;
static float g_newsLayoutW = 0.0f;
static bool g_newsLoaded = false;

std::wstring utf8w(const std::string &s) {
    if (s.empty()) {
        return L"";
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) {
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    }
    return w;
}

static std::wstring stripMd(const std::wstring &s) {
    std::wstring o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == L'`') {
            continue;
        }
        if (s[i] == L'*' && i + 1 < s.size() && s[i + 1] == L'*') {
            i++;
            continue;
        }
        o.push_back(s[i]);
    }
    return o;
}

static void loadNews() {
    g_newsLoaded = true;
    g_news.clear();
    std::string data;
    const std::wstring cand[2] = {g_exeDir + L"CHANGELOG.md", workDir() + L"CHANGELOG.md"};
    for (int i = 0; i < 2 && data.empty(); i++) {
        FILE *f = _wfopen(cand[i].c_str(), L"rb");
        if (!f) {
            continue;
        }
        char buf[8192];
        size_t n = 0;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
            data.append(buf, n);
        }
        fclose(f);
    }
    g_news.push_back({0, L"UPDATE LOG", 0.0f});
    if (data.empty()) {
        g_news.push_back(
            {3,
             L"CHANGELOG.md was not found next to the launcher. Keep it in the same folder as the launcher to see what changed in each version.",
             0.0f});
        return;
    }
    // sections in file order (oldest first), then shown newest first
    std::vector<std::vector<NewsItem>> secs;
    bool inVer = false;
    size_t pos = 0;
    while (pos <= data.size()) {
        size_t e = data.find('\n', pos);
        if (e == std::string::npos) {
            e = data.size();
        }
        std::string ln = data.substr(pos, e - pos);
        pos = e + 1;
        while (!ln.empty() && (ln.back() == '\r' || ln.back() == ' ')) {
            ln.pop_back();
        }
        if (ln.empty()) {
            continue;
        }
        if (ln.compare(0, 3, "## ") == 0) {
            inVer = ln.size() > 4 && ln[3] == 'v' && ln[4] >= '0' && ln[4] <= '9';
            if (inVer) {
                secs.push_back({{1, stripMd(utf8w(ln.substr(3))), 0.0f}});
            }
            continue;
        }
        if (!inVer || secs.empty()) {
            continue;
        }
        if (ln.compare(0, 4, "### ") == 0) {
            secs.back().push_back({2, stripMd(utf8w(ln.substr(4))), 0.0f});
        } else if (ln.compare(0, 2, "- ") == 0) {
            secs.back().push_back({4, stripMd(utf8w(ln.substr(2))), 0.0f});
        } else if (ln.compare(0, 4, "  - ") == 0 || ln.compare(0, 4, "    ") == 0) {
            size_t const k = ln.find_first_not_of(' ');
            std::string r = ln.substr(k);
            if (r.compare(0, 2, "- ") == 0) {
                r = r.substr(2);
            }
            secs.back().push_back({5, stripMd(utf8w(r)), 0.0f});
        } else {
            secs.back().push_back({3, stripMd(utf8w(ln)), 0.0f});
        }
    }
    for (size_t i = secs.size(); i-- > 0;) {
        for (auto const &it : secs[i]) {
            g_news.push_back(it);
        }
    }
    if (secs.empty()) {
        g_news.push_back({3, L"No version sections found in CHANGELOG.md.", 0.0f});
    }
}

static Font newsFont(int kind) {
    const float s = g_scale;
    switch (kind) {
        case 0:
            return Font(g_fam, 34.0f * s, FontStyleBold, UnitPixel);
        case 1:
            return Font(g_fam, 22.0f * s, FontStyleBold, UnitPixel);
        case 2:
            return Font(g_fam, 15.0f * s, FontStyleBold, UnitPixel);
        default:
            return Font(g_fam, 14.0f * s, FontStyleRegular, UnitPixel);
    }
}

static float newsIndent(int kind) {
    return (kind == 4 ? 18.0f : (kind == 5 ? 40.0f : 0.0f)) * g_scale;
}

static void newsLayout(Graphics const &g, float width) {
    const float s = g_scale;
    const float margin = 28.0f * s;
    float y = 18.0f * s;
    for (size_t i = 0; i < g_news.size(); i++) {
        NewsItem &it = g_news[i];
        Font const f = newsFont(it.kind);
        StringFormat const sf;
        const float tw = width - 2.0f * margin - newsIndent(it.kind);
        RectF box;
        g.MeasureString(it.t.c_str(), -1, &f, RectF(0, 0, tw > 40.0f ? tw : 40.0f, 100000.0f), &sf, &box);
        float pre = 0.0f;
        float post = 0.0f;
        if (it.kind == 0) {
            post = 10.0f * s;
        } else if (it.kind == 1) {
            pre = (i > 1 ? 26.0f : 6.0f) * s;
            post = 12.0f * s;
        } else if (it.kind == 2) {
            pre = 8.0f * s;
            post = 4.0f * s;
        } else {
            post = 5.0f * s;
        }
        it.h = pre + box.Height + post;
        y += it.h;
    }
    g_newsTotal = static_cast<int>(y + 24.0f * s);
    g_newsLayoutW = width;
}

static void newsScrollInfo(HWND h) {
    RECT rc;
    GetClientRect(h, &rc);
    const int page = rc.bottom - rc.top;
    const int maxPos = g_newsTotal > page ? g_newsTotal - page : 0;
    if (g_newsPos > maxPos) {
        g_newsPos = maxPos;
    }
    if (g_newsPos < 0) {
        g_newsPos = 0;
    }
    SCROLLINFO si{};
    si.cbSize = sizeof si;
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = g_newsTotal > 0 ? g_newsTotal - 1 : 0;
    si.nPage = static_cast<UINT>(page);
    si.nPos = g_newsPos;
    SetScrollInfo(h, SB_VERT, &si, TRUE);
}

static void newsPaint(HWND h, HDC dc) {
    RECT rc;
    GetClientRect(h, &rc);
    const int pw = rc.right - rc.left;
    const int ph = rc.bottom - rc.top;
    if (pw < 4 || ph < 4) {
        return;
    }
    Bitmap bmp(pw, ph, PixelFormat32bppARGB);
    Graphics g(&bmp);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    if (g_newsLayoutW != static_cast<float>(pw)) {
        newsLayout(g, static_cast<float>(pw));
        newsScrollInfo(h);
    }
    SolidBrush paper(cPaper);
    SolidBrush ink(cInk);
    SolidBrush red(cRed);
    SolidBrush grey(cGrey);
    g.FillRectangle(&paper, 0, 0, pw, ph);
    const float s = g_scale;
    const float margin = 28.0f * s;
    float y = 18.0f * s - static_cast<float>(g_newsPos);
    Pen const rule(cInk, 1.5f);
    for (size_t i = 0; i < g_news.size(); i++) {
        const NewsItem &it = g_news[i];
        const float top = y;
        y += it.h;
        if (y < -4.0f || top > static_cast<float>(ph)) {
            continue;
        }
        Font const f = newsFont(it.kind);
        StringFormat const sf;
        float pre = 0.0f;
        if (it.kind == 1) {
            pre = (i > 1 ? 26.0f : 6.0f) * s;
        } else if (it.kind == 2) {
            pre = 8.0f * s;
        }
        const float ind = newsIndent(it.kind);
        const float tw = static_cast<float>(pw) - 2.0f * margin - ind;
        const SolidBrush *br = it.kind == 1 ? &red : (it.kind == 2 ? &grey : &ink);
        g.DrawString(it.t.c_str(), -1, &f, RectF(margin + ind, top + pre, tw > 40.0f ? tw : 40.0f, 100000.0f), &sf, br);
        if (it.kind == 1) {
            g.DrawLine(&rule, margin, y - 7.0f * s, static_cast<float>(pw) - margin, y - 7.0f * s);
        }
        if (it.kind == 4 || it.kind == 5) {
            const float cy = top + 9.0f * s;
            g.FillEllipse(&ink, margin + ind - 12.0f * s, cy, 4.5f * s, 4.5f * s);
        }
    }
    Graphics wg(dc);
    wg.DrawImage(&bmp, 0, 0, pw, ph);
}

static LRESULT CALLBACK newsProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto const scrollTo = [&](int p) {
        g_newsPos = p;
        newsScrollInfo(h);
        InvalidateRect(h, nullptr, FALSE);
    };
    RECT rc;
    GetClientRect(h, &rc);
    const int page = rc.bottom - rc.top;
    const int line = static_cast<int>(40.0f * g_scale);
    switch (m) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            newsPaint(h, dc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            g_newsLayoutW = 0.0f;
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_MOUSEWHEEL:
            scrollTo(g_newsPos - static_cast<int>(static_cast<short> HIWORD(w)) * line / WHEEL_DELTA);
            return 0;
        case WM_VSCROLL: {
            SCROLLINFO si{};
            si.cbSize = sizeof si;
            si.fMask = SIF_ALL;
            GetScrollInfo(h, SB_VERT, &si);
            int p = g_newsPos;
            switch (LOWORD(w)) {
                case SB_LINEUP:
                    p -= line;
                    break;
                case SB_LINEDOWN:
                    p += line;
                    break;
                case SB_PAGEUP:
                    p -= page - line;
                    break;
                case SB_PAGEDOWN:
                    p += page - line;
                    break;
                case SB_TOP:
                    p = 0;
                    break;
                case SB_BOTTOM:
                    p = g_newsTotal;
                    break;
                case SB_THUMBTRACK:
                case SB_THUMBPOSITION:
                    p = si.nTrackPos;
                    break;
                default:
                    break;
            }
            scrollTo(p);
            return 0;
        }
        case WM_KEYDOWN:
            switch (w) {
                case VK_UP:
                    scrollTo(g_newsPos - line);
                    return 0;
                case VK_DOWN:
                    scrollTo(g_newsPos + line);
                    return 0;
                case VK_PRIOR:
                    scrollTo(g_newsPos - (page - line));
                    return 0;
                case VK_NEXT:
                    scrollTo(g_newsPos + (page - line));
                    return 0;
                case VK_HOME:
                    scrollTo(0);
                    return 0;
                case VK_END:
                    scrollTo(g_newsTotal);
                    return 0;
                case VK_ESCAPE:
                    DestroyWindow(h);
                    return 0;
                default:
                    break;
            }
            break;
        case WM_DESTROY:
            g_newsWnd = nullptr;
            return 0;  // the launcher keeps running
        default:
            break;
    }
    return DefWindowProcW(h, m, w, l);
}

void showNews() {
    if (g_newsWnd) {
        ShowWindow(g_newsWnd, SW_RESTORE);
        SetForegroundWindow(g_newsWnd);
        return;
    }
    if (!g_newsLoaded) {
        loadNews();
    }
    static bool reg = false;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = newsProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"DirtTownVRUpdateLog";
        RegisterClassW(&wc);
        reg = true;
    }
    RECT mr;
    GetWindowRect(g_hwnd, &mr);
    const int ww = static_cast<int>(640.0f * g_scale);
    const int wh = static_cast<int>(780.0f * g_scale);
    g_newsPos = 0;
    g_newsLayoutW = 0.0f;
    g_newsWnd = CreateWindowW(L"DirtTownVRUpdateLog", L"Dirt Town VR - update log",
                              WS_OVERLAPPEDWINDOW | WS_VSCROLL | WS_VISIBLE, mr.left + 40, mr.top + 30, ww, wh, g_hwnd,
                              nullptr, inst, nullptr);
    if (g_newsWnd) {
        SetFocus(g_newsWnd);
    }
}
