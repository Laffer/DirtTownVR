// simhub_packet.h - the Dirt Town external-sim packet sent to SimHub over UDP (layout from SimHub's definition editor,
// see simhub/Dirt Town.simdef). The layout must not change without changing the definition.
#pragma once
#include <cstdint>

namespace dtvr {

#pragma pack(push, 1)

struct SimHubPacket {
    uint32_t GameSignature, TelemetrySignature;
    uint16_t LayoutMajorVersion, LayoutMinorVersion;
    uint64_t EmitterInstanceId;
    uint8_t PacketId;
    uint64_t PacketsCounter;
    uint8_t IsSessionRunning, IsSessionPaused;
    uint64_t SessionId;
    uint8_t IsReplay, IsUserInControl, IsAIInControl, IsSpectator;
    double SessionTimeSeconds;
    uint32_t PhysicsDiscontinuityCounter;
    float SpeedKmh, YawDegrees, PitchDegrees, RollDegrees, LocalSurgeMs2, LocalSwayMs2, LocalHeaveMs2;
    char VehicleName[256];  // UTF-8, zero padded
    char VehicleId[128];
};

#pragma pack(pop)
static_assert(sizeof(SimHubPacket) == 467, "SimHub packet layout mismatch");

}  // namespace dtvr
