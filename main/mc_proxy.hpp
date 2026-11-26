#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "mc_protocol.hpp"
#include "sdkconfig.h"

namespace mc_proxy {

#if CONFIG_MC_PROXY_ENABLE
enum class Stage { Login, Configuration, Play };
enum class ReplyKind { Pong, Teleport };

struct PendingReply {
    ReplyKind kind;
    std::int32_t id;
};

struct Position {
    double x, y, z;
    float yaw, pitch;
};

struct ObservedFrame {
    bool proxy_reply = false;
    int packet_id = -1;
    bool has_chunk_coords = false;
    std::int32_t chunk_x = 0;
    std::int32_t chunk_z = 0;
};

inline constexpr int kMapDiameter = 2 * mc::kViewDistance + 1;

struct ChunkMap {
    std::int32_t x, z;
    std::uint32_t world;
    // Rows run from north to south, columns from west to east.
    std::array<bool, kMapDiameter * kMapDiameter> cached;
};

enum class MapChunkResult { Ok, Missing, NoMemory, Invalid };

void Start(const std::string& device_ip);
bool Available();
std::size_t DefaultAccount();
void SetDefaultAccount(std::size_t account);
bool ForAccount(std::size_t account);
bool GetChunkMap(std::size_t account, ChunkMap& map);
MapChunkResult ReadMapChunk(std::size_t account, std::uint32_t world,
                            std::int32_t x, std::int32_t z, int& y0,
                            std::span<std::uint16_t> states);
void UpstreamStarted(std::size_t account);
void UpstreamEnded();
ObservedFrame ObserveFrame(Stage stage, std::int32_t compression, const mc::Bytes& frame, std::int64_t arrived_us);
void TrackPosition(double x, double z);
void FrameDropped();
bool ClientControls();
bool ClientActive();
float DesiredChunksPerTick();
bool ReplayRequested();
void BeginPlay(const Position& position);
bool NextClientPacket(mc::Bytes& packet);
bool AcceptClientReply(ReplyKind kind, std::int32_t id);
bool ClientTeleportPending();
bool NextOrphanedReply(PendingReply& reply);
#else
inline bool ForAccount(std::size_t) { return false; }
#endif

} // namespace mc_proxy
