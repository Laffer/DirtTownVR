#include "test.h"
#include "launcher/steam_paths.h"

using dtvr::vdfLibraryPaths;

TEST(steam_library_paths) {
    const std::string vdf =
        "\"libraryfolders\"\n{\n"
        "\t\"0\"\n\t{\n\t\t\"path\"\t\t\"C:\\\\Program Files (x86)\\\\Steam\"\n\t\t\"label\"\t\t\"\"\n"
        "\t\t\"apps\"\n\t\t{\n\t\t\t\"228980\"\t\t\"1234\"\n\t\t}\n\t}\n"
        "\t\"1\"\n\t{\n\t\t\"path\"\t\t\"E:\\\\Games\\\\SteamLibrary\"\n\t}\n}\n";
    const std::vector<std::string> p = vdfLibraryPaths(vdf);
    CHECK(p.size() == 2);
    if (p.size() == 2) {
        CHECK(p[0] == "C:\\Program Files (x86)\\Steam");
        CHECK(p[1] == "E:\\Games\\SteamLibrary");
    }
}

TEST(steam_library_paths_damaged_file) {
    CHECK(vdfLibraryPaths("").empty());
    CHECK(vdfLibraryPaths("\"path\"\t\"D:\\\\Steam").empty());  // cut off inside the value
}
