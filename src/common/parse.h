// parse.h - number parsing with error checks (strtol / strtof), for settings files, HTTP headers and key names.
#pragma once
#include <cerrno>
#include <cstdlib>
#include <type_traits>

namespace dtvr {

// Parses a whole decimal integer (leading spaces allowed, nothing after it but spaces). def when it is not one.
inline long parseLong(const char *s, long def) {
    if (!s) {
        return def;
    }
    char *end = nullptr;
    errno = 0;
    const long v = std::strtol(s, &end, 10);
    if (end == s || errno == ERANGE) {
        return def;
    }
    while (*end == ' ') {
        end++;
    }
    return *end == '\0' ? v : def;
}

// Parses a whole decimal number (leading spaces allowed, nothing after it but spaces). def when it is not one.
inline float parseFloat(const char *s, float def) {
    if (!s) {
        return def;
    }
    char *end = nullptr;
    errno = 0;
    const float v = std::strtof(s, &end);
    if (end == s || errno == ERANGE) {
        return def;
    }
    while (*end == ' ') {
        end++;
    }
    return *end == '\0' ? v : def;
}

// Parses up to max numbers separated by sep (spaces around them allowed) into out. Stops at the first item that is not
// a number, or at ';' or the end of the text. Returns how many were read; *rest (if given) points after the last one.
template <typename T>
inline int parseList(const char *s, char sep, T *out, int max, const char **rest = nullptr) {
    int n = 0;
    const char *p = s;
    while (p && n < max) {
        while (*p == ' ') {
            p++;
        }
        char *end = nullptr;
        errno = 0;
        T v;
        if constexpr (std::is_floating_point_v<T>) {
            v = static_cast<T>(std::strtof(p, &end));
        } else {
            v = static_cast<T>(std::strtol(p, &end, 10));
        }
        if (end == p || errno == ERANGE) {
            break;
        }
        out[n++] = v;
        p = end;
        while (*p == ' ') {
            p++;
        }
        if (*p != sep) {
            break;
        }
        p++;
    }
    if (rest) {
        *rest = p;
    }
    return n;
}

}  // namespace dtvr
