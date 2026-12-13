// keys.h - key names as written in vrprobe.ini, shared by the mod and the launchers.
#pragma once
#include <windows.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "parse.h"

namespace dtvr {

// "F7", "A", "5", "Num4", "none" (0), or a hex virtual-key code such as "0xDC".
inline std::string vkToText(int vk) {
    char b[32];
    if (vk == 0) {
        return "none";
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        snprintf(b, sizeof b, "F%d", vk - VK_F1 + 1);
    } else if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        snprintf(b, sizeof b, "%c", vk);
    } else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        snprintf(b, sizeof b, "Num%d", vk - VK_NUMPAD0);
    } else {
        snprintf(b, sizeof b, "0x%02X", vk);
    }
    return b;
}

// The reverse of vkToText; def when the text is empty or not a key.
inline int textToVk(const char *s, int def) {
    while (*s == ' ') {
        s++;
    }
    if ((*s) == 0) {
        return def;
    }
    if (_strnicmp(s, "none", 4) == 0) {
        return 0;
    }
    if ((s[0] == 'F' || s[0] == 'f') && (isdigit(static_cast<unsigned char>(s[1])) != 0)) {
        const long n = parseLong(s + 1, 0);
        if (n >= 1 && n <= 24) {
            return VK_F1 + static_cast<int>(n) - 1;
        }
    }
    // NOLINTNEXTLINE(clang-analyzer-security.ArrayBound): s[3] is only read once "Num" matched 3 characters
    if ((_strnicmp(s, "Num", 3) == 0) && (isdigit(static_cast<unsigned char>(s[3])) != 0)) {
        return VK_NUMPAD0 + (s[3] - '0');
    }
    if (s[1] == 0 && (isalnum(static_cast<unsigned char>(s[0])) != 0)) {
        return toupper(static_cast<unsigned char>(s[0]));
    }
    char *e = nullptr;
    const long v = strtol(s, &e, 0);
    if (e != s && v > 0 && v < 255) {
        return static_cast<int>(v);
    }
    return def;
}

}  // namespace dtvr
