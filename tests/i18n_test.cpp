// The language files (lang/*.ini) and the lookup that guards printf formats.
#include "i18n.h"
#include "test.h"

#include <cstdio>
#include <string>
#include <unordered_map>

TEST(i18n_format_signature_ignores_width_and_percent_signs) {
    CHECK(i18n::fmtSig("%+.1f %% of %d") == "fd");
    CHECK(i18n::fmtSig("%.0f") == i18n::fmtSig("%+.2f"));
    CHECK(i18n::fmtSig("%s") != i18n::fmtSig("%d"));
    CHECK(i18n::fmtSig("100 %") == "?");
    CHECK(i18n::fmtSig("%*d") != i18n::fmtSig("%d"));
}

TEST(i18n_wrong_format_falls_back_to_english) {
    const char *def = "cab %d of %d";
    i18n::mapA()["t.good"] = "cabine %d sur %d";
    i18n::mapA()["t.bad"] = "cabine %s sur %d";
    i18n::mapA()["t.more"] = "cabine %d sur %d %s";
    CHECK(i18n::trFmt("t.good", def) != def);
    CHECK(i18n::trFmt("t.bad", def) == def);
    CHECK(i18n::trFmt("t.more", def) == def);
    CHECK(i18n::trFmt("t.missing", def) == def);
    i18n::mapA().clear();
}

TEST(i18n_shipped_languages_are_complete_and_keep_their_formats) {
    const std::wstring dir = LANG_DIR;
    std::unordered_map<std::string, std::string> en;
    CHECK(i18n::parseFile(dir + L"/en.ini", &en, nullptr));
    CHECK(en.size() > 500);
    for (const wchar_t *code : {L"fr", L"de", L"es", L"it"}) {
        std::unordered_map<std::string, std::string> m;
        CHECK(i18n::parseFile(dir + L"/" + code + L".ini", &m, nullptr));
        for (const auto &e : en) {
            const auto it = m.find(e.first);
            const bool found = it != m.end() && !it->second.empty();
            const bool isFmt = e.first.size() > 4 && e.first.compare(e.first.size() - 4, 4, "_fmt") == 0;
            const bool ok = found && (!isFmt || i18n::fmtSig(it->second.c_str()) == i18n::fmtSig(e.second.c_str()));
            if (!ok) std::printf("  %ls: %s\n", code, e.first.c_str());
            CHECK(ok);
        }
    }
}
