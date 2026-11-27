#pragma once
// upstream_bridge.hpp ── 协议连接层与局域网代理之间的依赖反转接口
//
// mc_connection 仅依赖此纯抽象接口，不再直接引用 mc_proxy / mc_proxy_latency /
// mc_proxy_transport 或散落 #if CONFIG_MC_PROXY_ENABLE 宏分支。

#include <cstddef>
#include <cstdint>

#include "protocol/mc_wire.hpp"

namespace mc {

enum class UpstreamStage { Login, Configuration, Play };
enum class UpstreamReplyKind { Pong, Teleport };

struct UpstreamPendingReply {
    UpstreamReplyKind kind;
    std::int32_t      id;
};

struct UpstreamPosition {
    double x, y, z;
    float  yaw, pitch;
};

struct UpstreamObservedFrame {
    bool         proxy_reply = false;
    int          packet_id = -1;
    bool         has_chunk_coords = false;
    std::int32_t chunk_x = 0;
    std::int32_t chunk_z = 0;
};

class IUpstreamBridge {
public:
    virtual ~IUpstreamBridge() = default;

    virtual void OnSessionStart(std::size_t account) = 0;
    virtual void OnSessionEnd() = 0;

    /// 绑定底层 socket 以追踪 TCP 发送序号与乱序缺口；若成功启用，可写出关闭前回调
    virtual bool TrackSocket(int fd, std::uint32_t& initial_send_seq,
                             void (**on_before_close)()) = 0;

    virtual UpstreamObservedFrame ObserveFrame(UpstreamStage stage,
                                               std::int32_t compression,
                                               const Bytes& frame,
                                               std::int64_t arrived_us) = 0;
    virtual void OnFrameDropped() = 0;
    virtual void TrackPosition(double x, double z) = 0;

    virtual bool  PlayerControls() const = 0;
    virtual bool  ClientActive() const = 0;
    virtual float DesiredChunksPerTick() const = 0;
    virtual bool  ReplayRequested() const = 0;
    virtual void  BeginPlay(const UpstreamPosition& position) = 0;

    virtual bool NextClientPacket(Bytes& packet) = 0;
    virtual bool AcceptClientReply(UpstreamReplyKind kind, std::int32_t id) = 0;
    virtual bool ClientTeleportPending() const = 0;
    virtual bool NextOrphanedReply(UpstreamPendingReply& reply) = 0;

    virtual void OnPingSent(std::int64_t token, std::uint32_t end_sequence,
                            std::int64_t sent_us) = 0;
};

} // namespace mc
