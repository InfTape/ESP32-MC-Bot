#pragma once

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

void Start(const std::string& device_ip);
bool ForAccount(std::size_t account);
void UpstreamStarted();
void UpstreamEnded();
bool ObserveFrame(Stage stage, std::int32_t compression, const mc::Bytes& frame, std::int64_t arrived_us);
void TrackPosition(double x, double z);
void FrameDropped();
bool ClientControls();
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
