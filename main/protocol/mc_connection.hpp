#pragma once
// mc_connection.hpp ── Minecraft Java 1.21.11 会话状态机（Login / Configuration / Play）

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "protocol/chunk_palette.hpp"
#include "protocol/entity_tracker.hpp"
#include "protocol/mc_wire.hpp"
#include "protocol/protocol_ids.hpp"
#include "protocol/tcp_socket.hpp"
#include "protocol/upstream_bridge.hpp"

namespace mc {

class MinecraftConnection {
public:
    using AttackOutcome = AttackTarget;
    using ChunkStatus   = mc::ChunkStatus;

    static constexpr std::size_t kInventorySize = 46;

    struct InvSlot {
        std::int16_t item_id; // 0 = air / 空
        std::uint8_t count;
        bool         known;   // false = 该槽尚未从服务器解析到
    };

    struct InventoryView {
        bool         synced;  // 收到过整包背包内容
        std::uint8_t held;    // 快捷栏选中位 0-8
        InvSlot      slots[kInventorySize];
    };

    explicit MinecraftConnection(IUpstreamBridge* bridge = nullptr,
                                 std::size_t account = 0);
    ~MinecraftConnection();

    MinecraftConnection(const MinecraftConnection&) = delete;
    MinecraftConnection& operator=(const MinecraftConnection&) = delete;

    /// 握手 + Login Start，完成后可调用 Run()
    void Connect(const std::string& host, std::uint16_t port,
                 const std::string& username, const std::string& auth_password = {});

    /// 主循环，阻塞直到 running=false 或服务器断开
    void Run(const volatile bool& running, const std::function<void()>& on_join = {});

    // ── 运行时控制/观测接口（线程安全，内部由递归锁保护）──────────────────────

    void SendChatCommand(const std::string& command);
    void SendChatMessage(const std::string& message);

    /// 发送一个完整的 1.21.11 客户端 tick：
    ///   Player Input（仅在按键变化时）→ 可选 Move Player → Client Tick End
    void SendMovementTick(std::uint8_t input_flags, bool send_position,
                          double dx, double dy, double dz, bool on_ground,
                          const float* yaw_deg);

    void StepMove(double dx, double dy, double dz, bool on_ground,
                  const float* yaw_deg);

    void SendUseItem();
    void SendUseItemOn(std::int32_t bx, std::int32_t by, std::int32_t bz,
                       std::int32_t face);

    AttackOutcome AttackNearest();
    std::size_t   EntityCount() const;

    void GetInventory(InventoryView* out) const;
    void SendHoldSlot(std::uint8_t slot);

    ChunkStatus GetChunkStatus() const;
    int  GetColumnStates(std::uint16_t* out, int max, std::int32_t* base_y) const;
    bool GetSlabLayer(std::int32_t world_y, std::uint16_t* out256) const;

    void RequestDisconnect() { socket_.Shutdown(); }

    bool ReadyForChat() const;
    bool UnderPlayerControl() const;
    bool HasPosition() const { return has_position_; }
    bool GetPosition(double* x, double* y, double* z) const;

    const char*   StateName() const;
    std::uint64_t ReceivedWireBytes() const { return received_wire_bytes_; }
    std::uint64_t KeepAliveCount()    const { return keepalive_count_; }
    std::uint64_t PingCount()         const { return ping_count_; }
    std::string   GetRankText() const;

private:
    enum class State { Login, Configuration, Play };

    std::int32_t ReceiveSocketVarInt(const volatile bool& running);
    Bytes        ReceivePacket(const volatile bool& running);
    void         SendPacket(std::int32_t packet_id, const Bytes& payload = {});
    void         SendConfigurationIdentity();
    void         CheckBotControl() const;

    void         ServiceBridge();
    void         PumpClientPackets();
    static void  PumpClientPacketsThunk(void* ctx);
    void         SendBridgeFallbackReplies();
    void         ForwardClientPacket(const Bytes& packet);

    bool         ShouldInflatePacket(std::int32_t pid, bool has_chunk_coords,
                                     std::int32_t cx, std::int32_t cz) const;
    bool         PeekCompressedHeader(const Bytes& frame, std::size_t off,
                                      std::int32_t* pid, bool* has_chunk_coords,
                                      std::int32_t* cx, std::int32_t* cz);

    void         HandleLogin(std::int32_t pid, const Bytes& pkt, std::size_t off);
    void         HandleConfiguration(std::int32_t pid, const Bytes& pkt, std::size_t off);
    void         HandlePlay(std::int32_t pid, const Bytes& pkt, std::size_t off);
    bool         HandleInventoryPacket(std::int32_t pid, const Bytes& pkt, std::size_t off);
    void         StoreInvSlot(std::int32_t slot, std::int32_t item_id, std::int32_t count);
    void         ParseChunkPacket(const Bytes& pkt, std::size_t off);
    bool         CurrentChunk(std::int32_t* cx, std::int32_t* cz) const;

    TcpSocket         socket_;
    IUpstreamBridge*  bridge_ = nullptr;
    bool              proxy_reply_ = false;

    volatile State    state_ = State::Login;
    volatile bool     has_position_ = false;
    std::int32_t      compression_threshold_ = -1;
    std::string       auth_password_;
    std::uint64_t     received_wire_bytes_ = 0;
    std::uint64_t     ping_count_ = 0;
    std::uint64_t     keepalive_count_ = 0;
    std::string       latest_title_;
    std::string       latest_subtitle_;

    double            x_ = 0.0, y_ = 0.0, z_ = 0.0;
    float             yaw_ = 0.0F, pitch_ = 0.0F;
    bool              on_ground_ = true;
    std::uint8_t      last_player_input_flags_ = 0;
    std::int32_t      sequence_ = 0;

    EntityTracker     entities_;
    InvSlot           inventory_[kInventorySize] = {};
    std::uint8_t      held_index_ = 0;
    bool              inventory_synced_ = false;
    SingleChunkCache  chunk_;

    void*             peek_stream_ = nullptr;
    SemaphoreHandle_t send_mutex_ = nullptr;
};

} // namespace mc
