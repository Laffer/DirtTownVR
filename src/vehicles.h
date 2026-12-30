// vehicles.h - which vehicle the player drives, for everything the mod keeps per vehicle. The game's own name for the machine decides
// (gamedata/machine_name.h, v1.1.8-test16); names the mod does not know (vehicles of the game's mods) get a place of their own here.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace vehicles {

constexpr int kKnown = 11, kModded = 8, kAll = kKnown + kModded;
constexpr int kDirtBike = 6, kSnowmobile = 7;
struct Kind { const char *game, *id, *name, *text; };  // the game's name, ours in the ini and for SimHub, shown, key in lang\*.ini. The order stays: the ini has numbers
constexpr Kind kKinds[kKnown] = {
    {"truck", "truck", "Truck", "veh.truck"}, {"large_loader", "loaders", "Loaders", "veh.loaders"}, {"hauler", "hauler", "Hauler", "veh.hauler"},
    {"dozer", "dozer", "Dozer", "veh.dozer"}, {"excavator", "excavator", "Excavator", "veh.excavator"}, {"hooklift", "hooklift", "Hooklift truck", "veh.hooklift"},
    {"dirtbike", "dirtbike", "Dirt bike", "veh.dirtbike"}, {"snowmobile", "snowmobile", "Snowmobile", "veh.snowmobile"},
    {"compactor", "compactor", "Drum roller", "veh.compactor"}, {"bandvagn", "bandvagn", "Tracked carrier", "veh.bandvagn"}, {"feeder", "feeder", "Track feeder", "veh.feeder"}};

// "large_loader_2" is the second large_loader of the world
inline std::string baseName(const std::string &game) {
    size_t n = game.size();
    while (n > 0 && game[n - 1] >= '0' && game[n - 1] <= '9') n--;
    return n > 1 && n < game.size() && game[n - 1] == '_' ? game.substr(0, n - 1) : game;
}
inline bool onFoot(const std::string &game) { return game.empty() || baseName(game) == "walker"; }
inline bool ridden(int v) { return v == kDirtBike || v == kSnowmobile; }  // the character sits on it, in the open

class List {
public:
    // Its number; a vehicle of a mod gets one when it is first met. -1: on foot, no name, or no place left.
    int find(const std::string &game) {
        if (onFoot(game)) return -1;
        const std::string b = baseName(game);
        for (int i = 0; i < kKnown; i++) if (b == kKinds[i].game) return i;
        for (int i = 0; i < used_; i++) if (b == id_[i]) return kKnown + i;
        if (used_ >= kModded || b.size() >= sizeof id_[0]) return -1;
        for (char c : b) if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return -1;  // what the game allows; it goes into the ini
        snprintf(id_[used_], sizeof id_[0], "%s", b.c_str());
        snprintf(name_[used_], sizeof name_[0], "%s", b.c_str());
        for (char *c = name_[used_]; *c; c++) if (*c == '_') *c = ' ';
        if (name_[used_][0] >= 'a' && name_[used_][0] <= 'z') name_[used_][0] -= 32;
        return kKnown + used_++;  // the texts stay as they are from here on: other threads read them
    }
    int count() const { return kKnown + used_; }
    const char *id(int i) const { return i < 0 || i >= count() ? "" : i < kKnown ? kKinds[i].id : id_[i - kKnown]; }
    const char *name(int i) const { return i < 0 || i >= count() ? "" : i < kKnown ? kKinds[i].name : name_[i - kKnown]; }
    std::string modded() const { std::string s; for (int i = 0; i < used_; i++) s += (i ? "," : "") + std::string(id_[i]); return s; }
    void readModded(const std::string &list) {
        for (size_t a = 0; a < list.size();) { const size_t e = (std::min)(list.find(',', a), list.size()); find(list.substr(a, e - a)); a = e + 1; }
    }
private:
    char id_[kModded][64] = {}, name_[kModded][64] = {};
    std::atomic<int> used_{0};
};

}  // namespace vehicles
