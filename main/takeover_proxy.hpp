#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mc {
class MinecraftConnection;
enum class ProtocolPhase : std::uint8_t;
}

namespace takeover_proxy {

struct Status {
    bool enabled;
    bool listening;
    bool upstream_ready;
    bool session_connected;
    bool client_connected;
    bool control_active;
    char username[17];
    char peer[48];
    char stage[24];
    char last_error_stage[24];
    char last_error[160];
    bool has_view_center;
    std::int32_t view_center_x;
    std::int32_t view_center_z;
    std::int32_t view_distance;
    std::size_t cache_bytes;
    std::size_t config_frames;
    std::size_t bootstrap_frames;
    std::size_t chunks;
    std::size_t player_list_frames;
    std::size_t player_entities;
};

void Init();
void Start();

/// 账号 0 的上游连接在 Run() 前注册，析构前注销。
void AttachUpstream(std::size_t account, mc::MinecraftConnection* connection);
void DetachUpstream(std::size_t account, mc::MinecraftConnection* connection);

class UpstreamRegistration {
public:
    UpstreamRegistration(std::size_t account,
                         mc::MinecraftConnection* connection)
        : account_(account), connection_(connection)
    {
        AttachUpstream(account_, connection_);
    }
    ~UpstreamRegistration()
    {
        DetachUpstream(account_, connection_);
    }
    UpstreamRegistration(const UpstreamRegistration&) = delete;
    UpstreamRegistration& operator=(const UpstreamRegistration&) = delete;
private:
    std::size_t account_;
    mc::MinecraftConnection* connection_;
};

/// MinecraftConnection 每收到一个完整“内层帧”时调用。
/// frame 不含最外层 frame_length，但保留压缩头，因而可原样重放。
void OnUpstreamFrame(mc::MinecraftConnection* connection,
                     mc::ProtocolPhase phase,
                     const std::vector<std::uint8_t>& frame,
                     std::int32_t compression_threshold) noexcept;

/// 接管客户端确认本地初始化传送后，Play KeepAlive/Ping 必须沿同一条
/// 下游连接往返，保持 Grim 事务屏障与移动/传送确认的原始顺序。
/// 返回 true 表示该包已交给下游，固件不得再代答。
bool ForwardAutomaticClientbound(
    mc::MinecraftConnection* connection, std::int32_t packet_id,
    const std::vector<std::uint8_t>& payload) noexcept;

/// 无锁热路径：本地初始化传送确认完成后，真实服务端传送由真人负责确认。
bool ClientConfirmsTeleport(const mc::MinecraftConnection* connection);

Status GetStatus();
bool DisconnectClient();

} // namespace takeover_proxy
