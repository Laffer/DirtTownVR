// machine_code.cpp - finding the "is the player driving?" function by its code (pure logic, unit tested).
#include "machine_name.h"
#include <cstring>

namespace gamedata {
namespace {

constexpr int X = -1;
// sub rsp,38h; mov r10,rcx; cmp dword [rcx+mode],2; je +10h; xor eax,eax; add rsp,38h; ret; (padding)
// mov eax,[rcx+seat]; test eax,eax; js; mov r11,[rcx+count]; cmp rax,r11; jae; mov r8,[rcx+table]; mov rdx,[r8+rax*8]; test rdx,rdx
constexpr int kDriving[] = {0x48, 0x83, 0xEC, 0x38, 0x49, 0x89, 0xCA, 0x83, 0xB9, X, X, X, X, 0x02, 0x74, 0x10, 0x31, 0xC0,
                            0x48, 0x83, 0xC4, 0x38, 0xC3, X, X, X, X, X, X, X, X, X, 0x8B, 0x81, X, X, X, X, 0x85, 0xC0, 0x78, X,
                            0x4C, 0x8B, 0x99, X, X, X, X, 0x4C, 0x39, 0xD8, 0x73, X, 0x4C, 0x8B, 0x81, X, X, X, X,
                            0x49, 0x8B, 0x14, 0xC0, 0x48, 0x85, 0xD2};
constexpr std::size_t kLength = sizeof kDriving / sizeof kDriving[0];
constexpr std::size_t kModeAt = 9, kSeatAt = 34, kCountAt = 45, kTableAt = 57;
constexpr std::uint32_t kMostOffset = 0x100000;

std::uint32_t u32(const unsigned char *at) {
    std::uint32_t value = 0;
    std::memcpy(&value, at, sizeof value);
    return value;
}

bool matches(const unsigned char *at) {
    for (std::size_t i = 0; i < kLength; i++) {
        if (kDriving[i] != X && at[i] != kDriving[i]) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::optional<MachineCode> findMachineCode(const unsigned char *code, std::size_t size, std::uint32_t codeRva) {
    std::optional<MachineCode> found;
    for (std::size_t i = 0; i + kLength <= size; i++) {
        if (code[i] != kDriving[0] || !matches(code + i)) {
            continue;
        }
        const unsigned char *at = code + i;
        const MachineCode m{codeRva + static_cast<std::uint32_t>(i), u32(at + kModeAt), u32(at + kSeatAt), u32(at + kTableAt), u32(at + kCountAt)};
        if (m.count != m.table + 8 || m.table > kMostOffset || m.mode > kMostOffset || m.seat > kMostOffset) {
            return std::nullopt;
        }
        if (!found) {
            found = m;
        } else if (found->mode != m.mode || found->seat != m.seat || found->table != m.table) {
            return std::nullopt;
        }
    }
    return found;
}

}  // namespace gamedata
