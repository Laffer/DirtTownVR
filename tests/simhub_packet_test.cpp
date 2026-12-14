#include "test.h"
#include "mod/simhub_packet.h"
#include <cstddef>

using dtvr::SimHubPacket;

// The offsets SimHub's definition expects: a 55-byte header, the 7 motion floats, then the two strings.
TEST(simhub_packet_layout) {
    CHECK(sizeof(SimHubPacket) == 467);
    CHECK(offsetof(SimHubPacket, PacketId) == 20);
    CHECK(offsetof(SimHubPacket, SessionTimeSeconds) == 43);
    CHECK(offsetof(SimHubPacket, SpeedKmh) == 55);
    CHECK(offsetof(SimHubPacket, LocalHeaveMs2) == 79);
    CHECK(offsetof(SimHubPacket, VehicleName) == 83);
    CHECK(offsetof(SimHubPacket, VehicleId) == 339);
}
