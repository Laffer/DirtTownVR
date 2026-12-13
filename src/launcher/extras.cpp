// extras.cpp - music folder, radio stations and the SimHub definition.
// Part of the launcher; state and helpers shared between its files are declared in launcher_internal.h.
#include "launcher_internal.h"

static int CALLBACK simdefBrowseCb(HWND wnd, UINT msg, LPARAM, LPARAM data) {
    if (msg == BFFM_INITIALIZED && (data != 0)) {
        SendMessageW(wnd, BFFM_SETSELECTIONW, TRUE, data);
    }
    return 0;
}

// Copies "Dirt Town.simdef" and icon.jpg (from the simhub folder of the package, or of the game folder) to a folder the
// user picks. v0.9.99 music player: the folder with your music, and the radio station list (radio.txt next to
// vrprobe.ini)
static int CALLBACK musBrowseCb(HWND h, UINT m, LPARAM, LPARAM data) {
    if (m == BFFM_INITIALIZED && (data != 0)) {
        SendMessageW(h, BFFM_SETSELECTIONW, TRUE, data);
    }
    return 0;
}

void doMusicFolder() {
    wchar_t name[MAX_PATH] = L"";
    BROWSEINFOW bi{};
    bi.hwndOwner = g_hwnd;
    bi.pszDisplayName = name;
    bi.lpszTitle = L"Folder with your music (subfolders are included). Cancel keeps the current one.";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    bi.lpfn = musBrowseCb;
    bi.lParam = g_musFolder.empty() ? 0 : (LPARAM)g_musFolder.c_str();
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) {
        return;
    }
    wchar_t path[MAX_PATH];
    if (SHGetPathFromIDListW(pidl, path) != 0) {
        g_musFolder = path;
        WritePrivateProfileStringW(L"vr", L"music_folder", g_musFolder.c_str(), modIni().c_str());
        setStatus(L"Music folder: " + g_musFolder +
                  L" (applies next time the game starts, or VR menu > Music > Music folder to rescan).");
    }
    CoTaskMemFree(pidl);
}

void doRadio() {
    const std::wstring f = workDir() + L"radio.txt";
    if (!fileExists(f)) {  // same example list the mod writes
        FILE *o = _wfopen(f.c_str(), L"wb");
        if (o) {
            const char *def =
                "# Dirt Town VR internet radio stations. One station per line: Name | stream address\r\n"
                "# MP3 or AAC streams (http or https); links to .pls / .m3u playlists work too. Lines starting with # are skipped.\r\n"
                "# After editing, choose \"Reload stations\" in the VR menu (Music tab) or restart the game.\r\n"
                "TruckersFM | https://radio.truckers.fm/\r\n"
                "Simulator Radio | http://radio.simulatorradio.com:8002/stream.mp3\r\n"
                "TruckSimFM | http://radio.trucksim.fm:8000/stream\r\n"
                "BigRig FM (country) | https://radio.bigrig.fm/\r\n"
                "TruckStopRadio | https://oreo.truckstopradio.co.uk/radio/8000/radio.mp3\r\n"
                "181.FM Highway 181 (country) | http://relay.181.fm:8018\r\n"
                "Smooth Radio London | http://media-ice.musicradio.com/SmoothLondonMP3\r\n"
                "Smooth Chill | http://media-sov.musicradio.com/ChillMP3\r\n"
                "Island FM (dance) | https://sp3.streams.ovh/8014/stream\r\n"
                "Radio Bloodstream (rock) | http://uk1.internet-radio.com/proxy/bloodstream?mp=/stream\r\n"
                "Nightride FM (synthwave) | https://stream.nightride.fm/nightride.mp3\r\n"
                "Chillsynth FM (synthwave) | https://stream.nightride.fm/chillsynth.mp3\r\n"
                "SomaFM Deep Space One (ambient) | https://ice1.somafm.com/deepspaceone-128-mp3\r\n"
                "Ambient Sleeping Pill (ambient) | https://radio.stereoscenic.com/asp-h\r\n"
                "SomaFM Beat Blender (deep house) | https://ice1.somafm.com/beatblender-128-mp3\r\n"
                "laut.fm Deep House (deep house) | http://stream.laut.fm/deephouse\r\n"
                "SomaFM Groove Salad | https://ice1.somafm.com/groovesalad-128-mp3\r\n"
                "SomaFM Indie Pop Rocks | https://ice1.somafm.com/indiepop-128-mp3\r\n"
                "SomaFM Boot Liquor | https://ice1.somafm.com/bootliquor-128-mp3\r\n"
                "SomaFM Secret Agent | https://ice1.somafm.com/secretagent-128-mp3\r\n"
                "SomaFM Drone Zone | https://ice1.somafm.com/dronezone-128-mp3\r\n";
            fwrite(def, 1, strlen(def), o);
            fclose(o);
        }
    }
    ShellExecuteW(g_hwnd, L"open", L"notepad.exe", (L"\"" + f + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
    setStatus(
        L"Editing " + f +
        L": one station per line, Name | stream address. Save, then VR menu > Music > Radio stations reloads it.");
}

void doSimDef() {
    std::wstring src;
    if (dirExists(g_pkgDir + L"simhub")) {
        src = g_pkgDir + L"simhub\\";
    } else if (!g_gameDir.empty() && dirExists(g_gameDir + L"simhub")) {
        src = g_gameDir + L"simhub\\";
    }
    if (src.empty() || !fileExists(src + L"Dirt Town.simdef")) {
        setStatus(L"The simhub folder (Dirt Town.simdef) was not found next to the launcher.", true);
        return;
    }
    std::wstring start;
    wchar_t la[MAX_PATH];
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH) != 0u) {
        start = slash(la) + L"SimHub\\ExternalSims";
        if (!dirExists(start)) {
            start = slash(la) + L"SimHub";
        }
        if (!dirExists(start)) {
            start.clear();
        }
    }
    wchar_t name[MAX_PATH] = L"";
    BROWSEINFOW bi{};
    bi.hwndOwner = g_hwnd;
    bi.pszDisplayName = name;
    bi.lpszTitle = L"Where should the SimHub definition (Dirt Town.simdef and icon.jpg) be copied to?";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    bi.lpfn = simdefBrowseCb;
    bi.lParam = start.empty() ? 0 : (LPARAM)start.c_str();
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) {
        return;
    }
    wchar_t path[MAX_PATH];
    if (SHGetPathFromIDListW(pidl, path) != 0) {
        const std::wstring d = slash(path);
        const bool ok = copyFile(src + L"Dirt Town.simdef", d + L"Dirt Town.simdef");
        if (fileExists(src + L"icon.jpg")) {
            copyFile(src + L"icon.jpg", d + L"icon.jpg");
        }
        setStatus(ok ? L"SimHub definition copied to " + d : L"Could not copy the definition to " + d, !ok);
    }
    CoTaskMemFree(pidl);
}
