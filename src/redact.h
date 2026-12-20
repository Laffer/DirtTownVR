// v1.1.6: the log report (launcher, COLLECT LOGS) leaves out what identifies the PC's owner or devices: device serial numbers and
// the Windows user name in folder paths. Hardware models, drivers and settings stay: they are what a report is for.
#pragma once
#include <cctype>
#include <string>
#include <vector>

namespace redact {
inline bool hex(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'); }
inline bool word(char c) { return std::isalnum((unsigned char)c) || c == '-' || c == '_'; }
inline bool eqi(const std::string &t, size_t at, const char *s) {
    for (size_t i = 0; s[i]; i++)
        if (at + i >= t.size() || std::tolower((unsigned char)t[at + i]) != std::tolower((unsigned char)s[i])) return false;
    return true;
}
inline void addOnce(std::vector<std::string> &v, const std::string &s) {
    if (s.size() < 4) return;
    for (auto &x : v) if (x == s) return;
    v.push_back(s);
}

// Serial numbers: what follows "serial number", "serial:", "serial=" or "headset id:", and lighthouse ids such as LHR-1234ABCD.
inline std::vector<std::string> serials(const std::string &t) {
    std::vector<std::string> out;
    for (size_t i = 0; i < t.size(); i++) {
        size_t p = std::string::npos;
        if (eqi(t, i, "serial")) {
            p = i + 6;
            if (eqi(t, p, "number")) p += 6;
            else if (eqi(t, p, "_number")) p += 7;
            else if (eqi(t, p, "no")) p += 2;
        } else if (eqi(t, i, "headset id")) p = i + 10;
        if (p != std::string::npos) {
            while (p < t.size() && (t[p] == ' ' || t[p] == ':' || t[p] == '=' || t[p] == '\'' || t[p] == '"')) p++;
            size_t e = p;
            while (e < t.size() && word(t[e])) e++;
            bool digit = false;
            for (size_t k = p; k < e; k++) digit |= std::isdigit((unsigned char)t[k]) != 0;
            if (digit) addOnce(out, t.substr(p, e - p));
        }
        // three capitals, a dash and eight hex digits, as a word of its own
        if (i + 12 <= t.size() && (i == 0 || !word(t[i - 1])) && std::isupper((unsigned char)t[i]) && std::isupper((unsigned char)t[i + 1]) &&
            std::isupper((unsigned char)t[i + 2]) && t[i + 3] == '-') {
            bool ok = true;
            for (size_t k = i + 4; k < i + 12; k++) ok &= hex(t[k]);
            if (ok && (i + 12 == t.size() || !word(t[i + 12]))) addOnce(out, t.substr(i, 12));
        }
    }
    return out;
}

inline void replaceAll(std::string &t, const std::string &from, const std::string &to) {
    for (size_t p = t.find(from); p != std::string::npos; p = t.find(from, p + to.size())) t.replace(p, from.size(), to);
}

// users: the Windows user names to hide (profile folder name, login name). They are replaced in "Users\<name>" and "Users/<name>".
inline std::string clean(std::string t, const std::vector<std::string> &users) {
    const std::vector<std::string> sn = serials(t);
    for (size_t i = 0; i < sn.size(); i++) replaceAll(t, sn[i], "<serial " + std::to_string(i + 1) + ">");
    for (const std::string &u : users) {
        if (u.empty()) continue;
        for (size_t i = 0; i + 6 + u.size() <= t.size(); i++) {
            if (!eqi(t, i, "users") || (t[i + 5] != '\\' && t[i + 5] != '/') || !eqi(t, i + 6, u.c_str())) continue;
            const size_t e = i + 6 + u.size();
            if (e < t.size() && (word(t[e]) || t[e] == '.')) continue;  // another user whose name starts the same
            t.replace(i + 6, u.size(), "<user>");
        }
    }
    return t;
}
}  // namespace redact
