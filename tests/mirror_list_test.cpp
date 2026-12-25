// Finding the game's mirror selection by its code, and the entry the reverse camera adds.
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>
#include "gamedata/machine_name.h"
#include "gamedata/mirror_list.h"
#include "test.h"

// With DTVR_GAME_EXE set to the game's executable: the function must be found in it, once.
TEST(mirror_code_in_the_real_game) {
    const char *path = std::getenv("DTVR_GAME_EXE");
    if (path == nullptr) {
        return;
    }
    std::ifstream file(path, std::ios::binary);
    const std::vector<unsigned char> exe((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK(exe.size() > 0x1000);
    const auto code = gamedata::findMirrorCode(exe.data(), exe.size(), 0);
    CHECK(code.has_value());
    if (code) {
        std::printf("  mirror code: file offset 0x%x, new 0x%x, delete 0x%x, parts 0x%x, owner 0x%x, list 0x%x/0x%x/0x%x, edge 0x%x\n", code->function,
                    code->allocate, code->release, code->parts, code->owner, code->list, code->count, code->capacity, code->edge);
    }
}

TEST(mirror_code_not_found_in_other_code) {
    const std::vector<unsigned char> none(0x4000, 0x90);
    CHECK(!gamedata::findMirrorCode(none.data(), none.size(), 0x1000).has_value());
}

TEST(mirror_entry_layout) {
    gamedata::ExtraMirror extra{};
    for (int i = 0; i < 16; i++) {
        extra.view[i] = 100.0f + i;
        extra.proj[i] = 200.0f + i;
        extra.viewProj[i] = 300.0f + i;
    }
    extra.pos[2] = 7.0f;
    unsigned char entry[gamedata::kMirrorBytes + 4];
    std::memset(entry, 0xCC, sizeof entry);
    gamedata::writeMirrorEntry(entry, extra);
    const auto at = [&](std::size_t offset) { float v = 0; std::memcpy(&v, entry + offset, 4); return v; };
    CHECK(at(0x50) == 100.0f && at(0x90) == 200.0f && at(0xD0) == 300.0f && at(0x10C) == 315.0f && at(0x118) == 7.0f);
    for (std::size_t i = 0x120; i < gamedata::kMirrorBytes; i++) CHECK(entry[i] == 0);  // the game's draw counts start at 0
    CHECK(entry[gamedata::kMirrorBytes] == 0xCC);
}

TEST(machine_code_in_the_real_game) {
    const char *path = std::getenv("DTVR_GAME_EXE");
    if (path == nullptr) {
        return;
    }
    std::ifstream file(path, std::ios::binary);
    const std::vector<unsigned char> exe((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto code = gamedata::findMachineCode(exe.data(), exe.size(), 0);
    CHECK(code.has_value());
    if (code) {
        std::printf("  machine code: file offset 0x%x, mode 0x%x, seat 0x%x, table 0x%x\n", code->function, code->mode, code->seat, code->table);
        CHECK(code->count == code->table + 8 && code->mode == code->seat + 4);
    }
    const std::vector<unsigned char> none(0x4000, 0x90);
    CHECK(!gamedata::findMachineCode(none.data(), none.size(), 0x1000).has_value());
    CHECK(!gamedata::findMachineCode(none.data(), 8, 0).has_value());
}
