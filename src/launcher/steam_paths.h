// steam_paths.h - reading Steam's library list (steamapps\libraryfolders.vdf).
#pragma once
#include <string>
#include <vector>

namespace dtvr {

// The "path" values of a libraryfolders.vdf text, in file order, with the doubled backslashes of the file format
// undone.
inline std::vector<std::string> vdfLibraryPaths(const std::string &txt) {
    std::vector<std::string> out;
    size_t pos = 0;
    while ((pos = txt.find("\"path\"", pos)) != std::string::npos) {
        pos += 6;
        const size_t a = txt.find('"', pos);
        if (a == std::string::npos) {
            break;
        }
        const size_t b = txt.find('"', a + 1);
        if (b == std::string::npos) {
            break;
        }
        std::string p = txt.substr(a + 1, b - a - 1);
        std::string q;
        for (size_t i = 0; i < p.size(); i++) {
            q += p[i];
            if (p[i] == '\\' && i + 1 < p.size() && p[i + 1] == '\\') {
                i++;
            }
        }
        out.push_back(q);
        pos = b + 1;
    }
    return out;
}

}  // namespace dtvr
