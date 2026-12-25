// machine_name.h - which machine the player sits in, by the game's own name for it. The game keeps a table of its machines and the
// number of the one the player drives; a small function of its own ("is the player driving?") reads both all the time.
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace gamedata {

// What the function's code says about the game's world structure (byte offsets).
struct MachineCode {
    std::uint32_t function = 0;             // RVA of its first instruction
    std::uint32_t mode = 0, seat = 0;       // int: 2 = driving; int: the machine's number, negative = none
    std::uint32_t table = 0, count = 0;     // pointers to the machines; how many
};
constexpr std::int32_t kModeDriving = 2;
constexpr std::size_t kMachineName = 8;     // in a machine: const char *

// Finds the function by its code; nothing unless every match (there are twins) reads the same places (pure logic).
std::optional<MachineCode> findMachineCode(const unsigned char *code, std::size_t size, std::uint32_t codeRva);

struct SeatInfo {
    unsigned change = 0;                    // goes up with every change of the rest
    std::int32_t mode = 0, seat = -1;
    std::string name;                       // empty: none, or not readable
    std::vector<std::string> all;           // every machine's name, by number
};

bool hookMachines();                        // Logs what it found (setLogger); false = not hooked
bool seatChanged(unsigned known);           // cheap, any thread
SeatInfo seatInfo();                        // any thread

}  // namespace gamedata
