#pragma once
// mc_protocol.hpp ── Minecraft Java 1.21.11 协议层（ESP32-S3 移植版）
//
// 移植说明：
//   - 平台无关的协议逻辑与 PC 版完全一致（VarInt、压缩帧、状态机）
//   - socket 层改为 lwIP BSD 兼容 API（无 _WIN32 分支）
//   - 日志改为 ESP_LOGI / ESP_LOGE
//   - g_running 作为 const volatile bool& 参数传入，由调用方控制生命周期
//   - 帧大小上限由 Kconfig CONFIG_MC_MAX_FRAME_LENGTH 决定

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

namespace mc {

// 字节缓冲区类型别名
using Bytes = std::vector<std::uint8_t>;

// 协议版本（Minecraft Java 1.21.11）
inline constexpr std::int32_t kProtocolVersion = 774;
inline constexpr std::int32_t kViewDistance = 4;

// ── 编码工具函数 ──────────────────────────────────────────────────────────────

void AppendVarInt(Bytes& output, std::int32_t value);
void AppendString(Bytes& output, const std::string& value);
void AppendInt16(Bytes& output, std::uint16_t value);
void AppendInt32(Bytes& output, std::int32_t value);
void AppendFloat(Bytes& output, float value);
void AppendDouble(Bytes& output, double value);

// ── 解码工具函数 ──────────────────────────────────────────────────────────────

std::int32_t ReadVarInt(std::span<const std::uint8_t> input, std::size_t& offset);
std::int16_t ReadInt16(const Bytes& input, std::size_t offset);
std::int32_t ReadInt32(const Bytes& input, std::size_t offset);
std::int64_t ReadInt64(const Bytes& input, std::size_t offset);
float        ReadFloat(const Bytes& input, std::size_t offset);
double       ReadDouble(const Bytes& input, std::size_t offset);
Bytes CopyPayload(const Bytes& packet, std::size_t offset, std::size_t length);

/// Decode complete 16×16 layers of a Level Chunk With Light payload.
/// y0 is clamped to the chunk's vertical bounds.
bool DecodeChunkSlab(std::span<const std::uint8_t> payload, int& y0,
                     std::span<std::uint16_t> states);

// ── TCP socket 抽象（lwIP POSIX 兼容层）──────────────────────────────────────

class TcpSocket {
public:
    TcpSocket()  = default;
    ~TcpSocket();
    TcpSocket(const TcpSocket&)            = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    /// 阻塞连接到 host:port
    void Connect(const std::string& host, std::uint16_t port);

    /// 发送全部字节（循环直到完成）
    void SendAll(const Bytes& bytes);
    bool WaitReadable(int timeout_us = 25000);
#if CONFIG_MC_PROXY_ENABLE
    void TrackProxyTransport();
    std::uint32_t NextSendSequence() const { return next_send_sequence_; }
#endif

    /// 接收 1 字节；running=false 时提前返回 false
    bool ReceiveByte(std::uint8_t& byte, const volatile bool& running);

    /// 精确接收 length 字节；running=false 时抛出 runtime_error
    void ReceiveExact(Bytes& output, std::size_t length, const volatile bool& running,
                      void (*on_idle)(void*) = nullptr, void* ctx = nullptr);

    /// 精确读取并丢弃 length 字节（堆装不下的超大帧，保连接不崩）
    void DiscardExact(std::size_t length, const volatile bool& running);

    /// 双向掐断连接（线程安全，可从其他任务调用）：
    /// 阻塞中的 recv 会立刻返回 0，走「server closed」异常路径进入重连
    void Shutdown();

private:
    static bool IsTimeout();
    void Close();

    static constexpr std::size_t kRxBufferSize = 8192;

    int socket_ = -1; // lwIP 文件描述符，-1 = 无效
    Bytes rx_buf_;
    std::size_t rx_pos_ = 0;
    std::size_t rx_len_ = 0;
#if CONFIG_MC_PROXY_ENABLE
    std::uint32_t next_send_sequence_ = 0;
    bool transport_tracked_ = false;
#endif
};

// ── Minecraft 连接状态机 ──────────────────────────────────────────────────────

class MinecraftConnection {
public:
    explicit MinecraftConnection(bool proxy_enabled = false, std::size_t account = 0);
    ~MinecraftConnection();

    /// 握手 + Login Start，完成后可调用 Run()
    void Connect(const std::string& host, std::uint16_t port,
                 const std::string& username, const std::string& auth_password = {});

    /// 主循环，阻塞直到 running=false 或服务器断开
    void Run(const volatile bool& running, const std::function<void()>& on_join = {});

    // ── 控制/观测接口（供 bot_control 从其他任务调用）────────────────────────
    // SendChat* 内部经 SendPacket 的发送互斥锁串行化，可与 Run() 所在任务并发；
    // 但调用方必须保证对象存活（见 bot_control 注册表）

    void SendChatCommand(const std::string& command);
    void SendChatMessage(const std::string& message);

    /// 发送一个完整的 1.21.11 客户端 tick：
    ///   Player Input（仅在按键变化时）→ 可选 Move Player → Client Tick End。
    /// input_flags 位定义：0 前、1 后、2 左、3 右、4 跳、5 潜行、6 冲刺。
    /// send_position=false 时只处理输入并发送 Tick End。
    void SendMovementTick(std::uint8_t input_flags, bool send_position,
                          double dx, double dy, double dz, bool on_ground,
                          const float* yaw_deg);

    /// 相对位移一步并回报服务器。通常应通过 SendMovementTick 调用，确保 tick
    /// 边界和 Player Input 完整；保留此接口供协议内部复用。
    void StepMove(double dx, double dy, double dz, bool on_ground, const float* yaw_deg);

    /// 右键使用手持物品（吃喝/掷物等，含挥手动画）
    void SendUseItem();

    /// 对指定方块右键（按钮/拉杆/门等）。face：0下 1上 2北 3南 4西 5东。
    /// 服务器会校验触及距离（约 4.5 格），过远会被忽略
    void SendUseItemOn(std::int32_t bx, std::int32_t by, std::int32_t bz, std::int32_t face);

    /// 左键攻击 3 格内最近的活体实体（含挥手动画）。
    /// 只攻击有「朝向证据」的实体（收到过头部/带转向移动包）——物品、经验球、
    /// 箭矢永远不发这类包，而原版服务器对攻击它们的处理是直接踢出
    struct AttackOutcome {
        bool          found;
        std::int32_t  entity_id;
        double        distance;
    };
    AttackOutcome AttackNearest();

    /// 当前追踪的实体数量（视距 2 范围内服务器同步的实体）
    std::size_t EntityCount() const;

    // ── 背包 ─────────────────────────────────────────────────────────────────
    // 窗口 0 布局：0 合成输出 | 1-4 合成格 | 5-8 盔甲 | 9-35 背包 |
    // 36-44 快捷栏 | 45 副手

    static constexpr std::size_t kInventorySize = 46;

    struct InvSlot {
        std::int16_t item_id;   // 0 = air/空
        std::uint8_t count;
        bool         known;     // false = 该槽尚未从服务器解析到
    };
    struct InventoryView {
        bool         synced;    // 收到过整包背包内容
        std::uint8_t held;      // 快捷栏选中位 0-8
        InvSlot      slots[kInventorySize];
    };

    void GetInventory(InventoryView* out) const;

    /// 切换主手快捷栏槽位（0-8），乐观更新本地 held
    void SendHoldSlot(std::uint8_t slot);

    // ── 区块缓存 ─────────────────────────────────────────────────────────────
    // 只缓存 bot 所在的那一个区块：收到区块包时与当前坐标比对，命中才
    // 完整解压并拷走 sections 原始缓冲（方块按需从调色板解码）。
    // 走出缓存区块后数据即失效（无重发协议），重连可重新获取。

    struct ChunkStatus {
        bool         cached;
        std::int32_t cx, cz;        // 缓存的区块坐标
        std::int32_t sections;      // section 数（24 = 主世界，base_y=-64）
        std::int32_t base_y;
        std::size_t  data_bytes;    // sections 原始缓冲大小
        bool         current;       // 缓存是否就是 bot 当前所在区块
    };
    ChunkStatus GetChunkStatus() const;

    /// 提取 bot 当前 (x,z) 所在整根方块柱的状态 ID（从 base_y 向上）。
    /// 返回写入数量（sections×16，最多 max）；0 = 无缓存/已走出缓存区块
    int GetColumnStates(std::uint16_t* out, int max, std::int32_t* base_y) const;

    /// 提取缓存区块某一世界 Y 层的 16×16 方块状态 ID（out[lz*16+lx]，256 项）。
    /// 供 /blocks 三维视图逐层流式输出。false = 无缓存/越界/已走出缓存区块
    bool GetSlabLayer(std::int32_t world_y, std::uint16_t* out) const;

    /// 掐断 socket，令 Run() 走异常路径退出（由外层重连循环接管）
    void RequestDisconnect() { socket_.Shutdown(); }

    /// 仅在 Play 状态下允许注入聊天/指令（其他状态发出会被服务器判为协议错误）
    bool ReadyForChat() const;
    bool UnderPlayerControl() const;

    /// 首个 Synchronize Player Position 解析成功后为 true（移动的前提）
    bool HasPosition() const { return has_position_; }

    /// 当前跟踪坐标；未同步时返回 false 且不写出参
    bool GetPosition(double* x, double* y, double* z) const;

    const char*   StateName() const;
    std::uint64_t ReceivedWireBytes() const { return received_wire_bytes_; }
    std::uint64_t KeepAliveCount()    const { return keepalive_count_; }
    std::uint64_t PingCount()         const { return ping_count_; }
    std::string   GetRankText() const;

private:
    std::int32_t ReceiveSocketVarInt(const volatile bool& running);
    Bytes         ReceivePacket(const volatile bool& running);
    void          SendPacket(std::int32_t packet_id, const Bytes& payload = {});
    void          SendConfigurationIdentity();
    void          CheckBotControl() const;
#if CONFIG_MC_PROXY_ENABLE
    void          ServiceProxy();
    void          PumpClientPackets();
    static void   PumpClientPacketsThunk(void* ctx);
    void          SendProxyFallbackReplies();
    void          ForwardClientPacket(const Bytes& packet);
    bool          proxy_reply_ = false;
#endif

    bool          ShouldInflatePacket(std::int32_t pid, bool has_chunk_coords,
                                      std::int32_t cx, std::int32_t cz) const;
    bool          PeekCompressedHeader(const Bytes& frame, std::size_t off,
                                       std::int32_t* pid, bool* has_chunk_coords,
                                       std::int32_t* cx, std::int32_t* cz);

    void HandleLogin        (std::int32_t pid, const Bytes& pkt, std::size_t off);
    void HandleConfiguration(std::int32_t pid, const Bytes& pkt, std::size_t off);
    void HandlePlay         (std::int32_t pid, const Bytes& pkt, std::size_t off);
    bool HandleEntityPacket (std::int32_t pid, const Bytes& pkt, std::size_t off);
    bool HandleInventoryPacket(std::int32_t pid, const Bytes& pkt, std::size_t off);
    void StoreInvSlot(std::int32_t slot, std::int32_t item_id, std::int32_t count);
    void ParseChunkPacket(const Bytes& pkt, std::size_t off);
    bool CurrentChunk(std::int32_t* cx, std::int32_t* cz) const;

    enum class State { Login, Configuration, Play };

    TcpSocket     socket_;
    const bool    proxy_enabled_;
    // volatile：Run() 所在任务写、控制任务读（ReadyForChat / HasPosition 门禁）
    volatile State state_                = State::Login;
    volatile bool has_position_          = false;
    std::int32_t  compression_threshold_ = -1;
    std::string   auth_password_;
    std::uint64_t received_wire_bytes_   = 0;
    std::uint64_t ping_count_            = 0;
    std::uint64_t keepalive_count_       = 0;
    // 与参考 Mineflayer 的 rank 一致：记录最近 title/subtitle，读取时副标题优先。
    std::string   latest_title_;
    std::string   latest_subtitle_;
    // 自身跟踪状态（读写均在 send_mutex_ 内：mc_afk 任务传送纠偏 vs 移动任务步进）
    double        x_ = 0.0, y_ = 0.0, z_ = 0.0;
    float         yaw_ = 0.0F, pitch_ = 0.0F;
    bool          on_ground_ = true;
    std::uint8_t  last_player_input_flags_ = 0;
    std::int32_t  sequence_ = 0;   // 方块交互包的 sequence 计数器
    // 实体追踪（send_mutex_ 内读写）。living = 出现过朝向证据 = 可攻击
    struct TrackedEntity {
        double x, y, z;
        bool   living;
    };
    std::unordered_map<std::int32_t, TrackedEntity> entities_;

    // 背包状态（send_mutex_ 内读写）
    InvSlot      inventory_[kInventorySize] = {};
    std::uint8_t held_index_    = 0;
    bool         inventory_synced_ = false;

    // 区块缓存（send_mutex_ 内读写）
    struct ChunkCache {
        bool         known = false;
        std::int32_t cx = 0, cz = 0;
        std::int32_t sections = 0;
        Bytes        data;          // sections 原始缓冲（调色板按需解码）
    };
    ChunkCache chunk_;
    void*      peek_stream_            = nullptr;
    // 递归锁：串行化各任务的 socket 写入与位置状态读写
    //（StepMove 等在锁内更新位置后调用 SendPacket 再次进锁）
    SemaphoreHandle_t send_mutex_        = nullptr;
};

} // namespace mc
