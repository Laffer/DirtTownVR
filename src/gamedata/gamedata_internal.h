// gamedata_internal.h - shared inside src/gamedata.
#pragma once
#include <vector>
#include "settings_reader.h"

namespace gamedata {

void logLine(const char *format, ...);                              // to the sink of setLogger
std::vector<Section> imageSections(const unsigned char *image);     // the sections of the game's executable as loaded

}  // namespace gamedata
