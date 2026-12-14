// keys.cpp - key names and the key bindings in vrprobe.ini.
// Part of the launcher; state and helpers shared between its files are declared in launcher_internal.h.
#include "launcher_internal.h"

// ---------------------------------------------------------------- key names (same text as vrprobe.ini)
std::wstring keyName(int vk) {
    if (vk == 0) {
        return L"NOT SET";  // "none" in vrprobe.ini
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        wchar_t b[8];
        swprintf(b, 8, L"F%d", vk - VK_F1 + 1);
        return b;
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        wchar_t b[12];
        swprintf(b, 12, L"NUM %d", vk - VK_NUMPAD0);
        return b;
    }
    UINT const sc = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
    LONG lp = static_cast<LONG>(sc) << 16;
    if (vk == VK_INSERT || vk == VK_DELETE || vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT ||
        vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN) {
        lp |= (1 << 24);
    }
    wchar_t b[64] = L"";
    if (GetKeyNameTextW(lp, b, 64) > 0) {
        std::wstring s = b;
        for (auto &c : s) {
            c = static_cast<wchar_t>(towupper(c));
        }
        return s;
    }
    wchar_t h[16];
    swprintf(h, 16, L"KEY 0x%02X", vk);
    return h;
}

void loadKeys() {
    const std::string ini = narrow(modIni());
    for (auto &k : g_keys) {
        char b[64] = "";
        GetPrivateProfileStringA("vr", k.ini, "", b, sizeof b, ini.c_str());
        k.vk = textToVk(b, k.def);
    }
}

void saveKey(const KeyRow &k) {
    WritePrivateProfileStringA("vr", k.ini, vkToText(k.vk).c_str(), narrow(modIni()).c_str());
}
