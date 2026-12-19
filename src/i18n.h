// i18n.h - external UTF-8 translation loader (lang/<code>.ini), shared by the launchers and vrprobe.dll.
// Note: Localization system and initial translation files were generated with AI assistance.
//
// Translation files live in <folder>/lang/<code>.ini (UTF-8, key = value lines, [section] headers and # / ; comments ignored).
// Escape sequences \n and \t are supported in values. Missing keys fall back to the English text compiled into the code,
// so partial or older translation files never break the UI. Any new <code>.ini dropped into lang/ is picked up automatically.
#pragma once
#include <windows.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cwctype>

namespace i18n {

struct LangEntry {
    std::string code;    // e.g. "en", "fr", "it"
    std::wstring name;   // e.g. L"English", L"Français", from lang_name=... (or uppercase code)
    std::wstring path;   // full path to <code>.ini (empty for built-in fallback "en" if en.ini is absent)
};

inline std::unordered_map<std::string, std::string> &mapA() {
    static std::unordered_map<std::string, std::string> m;
    return m;
}
inline std::unordered_map<std::string, std::wstring> &mapW() {
    static std::unordered_map<std::string, std::wstring> m;
    return m;
}
inline std::string &curCode() {
    static std::string c = "en";
    return c;
}
inline std::wstring &curName() {
    static std::wstring n = L"English";
    return n;
}

inline std::wstring u8toW(const std::string &s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD fl = MB_ERR_INVALID_CHARS;
    if (n <= 0) { cp = 1252; fl = 0; n = MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), nullptr, 0); }
    std::wstring w((size_t)(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(cp, fl, s.data(), (int)s.size(), &w[0], n);
    return w;
}

inline std::string wToU8(const std::wstring &w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

// Capitals for accented letters too (towupper in the C locale leaves them small).
inline std::wstring upperW(std::wstring w) {
    if (!w.empty()) CharUpperBuffW(&w[0], (DWORD)w.size());
    return w;
}

inline std::string trimA(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') a++;
    while (b > a && (unsigned char)s[b - 1] <= ' ') b--;
    return s.substr(a, b - a);
}

inline std::string unescape(const std::string &s) {
    std::string v = s;
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
    std::string o;
    o.reserve(v.size());
    for (size_t i = 0; i < v.size(); i++) {
        if (v[i] == '\\' && i + 1 < v.size()) {
            const char c = v[++i];
            if (c == 'n') o.push_back('\n');
            else if (c == 'r') o.push_back('\r');
            else if (c == 't') o.push_back('\t');
            else if (c == '\\') o.push_back('\\');
            else if (c == '"') o.push_back('"');
            else { o.push_back('\\'); o.push_back(c); }
        } else {
            o.push_back(v[i]);
        }
    }
    return o;
}

inline bool parseFile(const std::wstring &path, std::unordered_map<std::string, std::string> *outA,
                      std::unordered_map<std::string, std::wstring> *outW, std::wstring *langNameOnly = nullptr) {
    FILE *f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    std::string data;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.append(buf, n);
    fclose(f);
    if (data.size() >= 3 && (unsigned char)data[0] == 0xEF && (unsigned char)data[1] == 0xBB && (unsigned char)data[2] == 0xBF)
        data.erase(0, 3);
    size_t pos = 0;
    while (pos <= data.size()) {
        size_t e = data.find('\n', pos);
        if (e == std::string::npos) e = data.size();
        std::string ln = data.substr(pos, e - pos);
        pos = e + 1;
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        std::string t = trimA(ln);
        if (t.empty() || t[0] == '#' || t[0] == ';' || t[0] == '[') continue;
        const size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trimA(t.substr(0, eq));
        if (key.empty()) continue;
        std::string val = unescape(trimA(t.substr(eq + 1)));
        if (!val.empty() && ln.back() == ' ') val += ' ';  // "WHEEL: ": a prefix keeps one space before what follows it
        if (langNameOnly) {
            if (key == "lang_name") { *langNameOnly = u8toW(val); return true; }
            continue;
        }
        if (outA) (*outA)[key] = val;
        if (outW) (*outW)[key] = u8toW(val);
    }
    return true;
}

// Lists all available languages in <langDirs>/lang/*.ini (first directory that contains lang\*.ini wins per code; "en" is always first).
inline std::vector<LangEntry> listLanguages(const std::vector<std::wstring> &baseDirs) {
    std::vector<LangEntry> out;
    auto hasCode = [&](const std::string &c) {
        for (const auto &e : out) if (e.code == c) return true;
        return false;
    };
    for (std::wstring d : baseDirs) {
        if (d.empty()) continue;
        if (d.back() != L'\\' && d.back() != L'/') d += L'\\';
        const std::wstring ldir = d + L"lang\\";
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((ldir + L"*.ini").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring fn = fd.cFileName;
            const size_t dot = fn.rfind(L'.');
            if (dot == std::wstring::npos || dot == 0) continue;
            std::wstring wc = fn.substr(0, dot);
            for (auto &ch : wc) ch = (wchar_t)towlower(ch);
            const std::string code = wToU8(wc);
            if (hasCode(code)) continue;
            std::wstring nm;
            const std::wstring full = ldir + fn;
            parseFile(full, nullptr, nullptr, &nm);
            if (nm.empty()) { nm = wc; for (auto &ch : nm) ch = (wchar_t)towupper(ch); }
            out.push_back({code, nm, full});
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (!hasCode("en")) out.push_back({"en", L"English", L""});
    std::sort(out.begin(), out.end(), [](const LangEntry &a, const LangEntry &b) {
        if (a.code == "en" || b.code == "en") return a.code == "en";
        return a.code < b.code;
    });
    return out;
}

// Loads language `code` (e.g. "fr") searching baseDirs in order for lang/<code>.ini.
inline bool load(const std::string &codeIn, const std::vector<std::wstring> &baseDirs) {
    std::string code = trimA(codeIn);
    for (char &c : code) c = (char)tolower((unsigned char)c);
    if (code.empty()) code = "en";
    mapA().clear();
    mapW().clear();
    curCode() = code;
    curName() = code == "en" ? L"English" : u8toW(code);
    const std::wstring wcode = u8toW(code);
    for (std::wstring d : baseDirs) {
        if (d.empty()) continue;
        if (d.back() != L'\\' && d.back() != L'/') d += L'\\';
        const std::wstring p = d + L"lang\\" + wcode + L".ini";
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
            if (parseFile(p, &mapA(), &mapW(), nullptr)) {
                auto it = mapW().find("lang_name");
                if (it != mapW().end() && !it->second.empty()) curName() = it->second;
                return true;
            }
        }
    }
    return code == "en";
}

// UTF-8 lookup (for vrprobe.cpp / music.cpp). Returns a stable pointer (valid until the next i18n::load call).
inline const char *tr(const char *key, const char *def) {
    auto it = mapA().find(key);
    return (it != mapA().end() && !it->second.empty()) ? it->second.c_str() : def;
}

// The printf conversions of a format ("%+.1f" -> 'f', "%%" skipped), in order. Width / precision may differ, '*' is never accepted.
inline std::string fmtSig(const char *s) {
    std::string o;
    for (; *s; s++) {
        if (*s != '%') continue;
        if (*++s == '%') continue;
        while (*s && strchr("-+ #0123456789.", *s)) s++;
        while (*s && strchr("hlzjtL", *s)) o.push_back(*s++);
        if (!*s) { o.push_back('?'); break; }  // a lone % at the end
        o.push_back(*s);
    }
    return o;
}
// Lookup for text used as a printf format: language files are edited by hand, and a wrong or missing %s / %d would crash the game.
// A translation whose conversions differ from the built-in English text is not used.
inline const char *trFmt(const char *key, const char *def) {
    const char *t = tr(key, def);
    return t == def || fmtSig(t) == fmtSig(def) ? t : def;
}

inline const std::string &trS(const char *key, const std::string &def) {
    auto it = mapA().find(key);
    return (it != mapA().end() && !it->second.empty()) ? it->second : def;
}

// Wide lookup (for launcher.cpp and GDI+ wide strings).
inline const wchar_t *trW(const char *key, const wchar_t *def) {
    auto it = mapW().find(key);
    return (it != mapW().end() && !it->second.empty()) ? it->second.c_str() : def;
}

inline std::wstring trWS(const char *key, const wchar_t *def) {
    return std::wstring(trW(key, def));
}

// Simple positional placeholder replacement: {0}, {1}, {2}...
inline std::wstring fmtW(const wchar_t * pattern, const std::initializer_list<std::wstring> &args) {
    std::wstring out = pattern ? pattern : L"";
    int idx = 0;
    for (const auto &a : args) {
        const std::wstring tok = L"{" + std::to_wstring(idx++) + L"}";
        size_t p = 0;
        while ((p = out.find(tok, p)) != std::wstring::npos) {
            out.replace(p, tok.size(), a);
            p += a.size();
        }
    }
    return out;
}

inline std::wstring trFmtW(const char *key, const wchar_t *def, const std::initializer_list<std::wstring> &args) {
    return fmtW(trW(key, def), args);
}

}  // namespace i18n
