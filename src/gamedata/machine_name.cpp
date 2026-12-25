// machine_name.cpp - the hook on the game's "is the player driving?" function: it only looks, the game's answer is unchanged.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <MinHook.h>
#include <atomic>
#include <cinttypes>
#include <cstring>
#include <mutex>
#include "gamedata_internal.h"
#include "machine_name.h"

namespace gamedata {
namespace {

using Driving = bool (*)(unsigned char *);
constexpr std::size_t kMostMachines = 512;  // the game's own limit for a save
constexpr std::size_t kNameChars = 64;

struct Raw {  // what is compared on every call
    const void *world = nullptr;
    std::int32_t mode = 0, seat = -1;
    std::uint64_t count = 0;
    bool operator==(const Raw &o) const { return world == o.world && mode == o.mode && seat == o.seat && count == o.count; }
};

struct MachineHook {
    MachineCode code;
    Driving original = nullptr;
    std::mutex lock;
    Raw last;
    SeatInfo info;
    std::atomic<unsigned> change{0};
};
MachineHook &hook() {
    static MachineHook instance;
    return instance;
}

// No C++ objects in here: reads that fail end in "false".
bool readRaw(const unsigned char *world, const MachineCode &code, Raw &out) {
    __try {
        out.world = world;
        out.mode = *reinterpret_cast<const std::int32_t *>(world + code.mode);
        out.seat = *reinterpret_cast<const std::int32_t *>(world + code.seat);
        out.count = *reinterpret_cast<const std::uint64_t *>(world + code.count);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool readName(const unsigned char *world, const MachineCode &code, std::size_t number, char (&out)[kNameChars]) {
    out[0] = 0;
    __try {
        const auto *const *table = *reinterpret_cast<const unsigned char *const *const *>(world + code.table);
        const unsigned char *machine = table != nullptr ? table[number] : nullptr;
        const char *name = machine != nullptr ? *reinterpret_cast<const char *const *>(machine + kMachineName) : nullptr;
        if (name == nullptr) {
            return false;
        }
        std::size_t n = 0;
        for (; n + 1 < kNameChars && name[n] != 0; n++) {
            if (name[n] < 0x20 || name[n] > 0x7E) {
                out[0] = 0;
                return false;
            }
            out[n] = name[n];
        }
        out[n] = 0;
        return n > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
        return false;
    }
}

void look(const unsigned char *world) {
    MachineHook &h = hook();
    Raw now;
    if (world == nullptr || !readRaw(world, h.code, now)) {
        return;
    }
    const std::unique_lock<std::mutex> held(h.lock, std::try_to_lock);  // another thread is at it: next time
    if (!held.owns_lock() || now == h.last) {
        return;
    }
    h.last = now;
    SeatInfo info;
    info.mode = now.mode;
    info.seat = now.seat;
    char name[kNameChars];
    for (std::size_t i = 0; i < now.count && i < kMostMachines; i++) {
        readName(world, h.code, i, name);
        info.all.emplace_back(name);
    }
    if (now.seat >= 0 && static_cast<std::size_t>(now.seat) < info.all.size()) {
        info.name = info.all[static_cast<std::size_t>(now.seat)];
    }
    info.change = h.change + 1;
    h.info = std::move(info);
    h.change = h.info.change;
}

bool driving(unsigned char *world) {
    look(world);
    return hook().original(world);
}

}  // namespace

bool seatChanged(unsigned known) {
    return hook().change != known;
}

SeatInfo seatInfo() {
    const std::lock_guard<std::mutex> held(hook().lock);
    return hook().info;
}

bool hookMachines() {
    auto *image = reinterpret_cast<unsigned char *>(GetModuleHandleW(nullptr));
    MachineHook &h = hook();
    if (image == nullptr || h.original != nullptr) {
        return h.original != nullptr;
    }
    std::optional<MachineCode> code;
    for (const Section &section : imageSections(image)) {
        if (section.code && !code) {
            code = findMachineCode(image + section.begin, section.size, section.begin);
        }
    }
    if (!code) {
        logLine("game data: the player's machine not found (a game update?); vehicles are recognised by their looks only");
        return false;
    }
    h.code = *code;
    const MH_STATUS initialised = MH_Initialize();
    MH_STATUS status = initialised == MH_ERROR_ALREADY_INITIALIZED ? MH_OK : initialised;
    void *original = nullptr;
    if (status == MH_OK) {
        status = MH_CreateHook(image + code->function, reinterpret_cast<void *>(&driving), &original);
    }
    if (status == MH_OK) {
        h.original = reinterpret_cast<Driving>(original);
        status = MH_EnableHook(image + code->function);
    }
    if (status != MH_OK) {
        h.original = nullptr;
        logLine("game data: the player's machine not hooked: %s", MH_StatusToString(status));
        return false;
    }
    logLine("game data: the player's machine at game+0x%" PRIx32 " hooked (seat +0x%" PRIx32 ", machines +0x%" PRIx32 ")", code->function,
            code->seat, code->table);
    return true;
}

}  // namespace gamedata
