#pragma once
// mc_protocol.hpp ── Minecraft Java 1.21.7/1.21.8 协议层（ESP32-S3 移植版）
//
// 移植说明：
//   - 平台无关的协议逻辑与 PC 版完全一致（VarInt、压缩帧、状态机）
//   - socket 层改为 lwIP BSD 兼容 API（无 _WIN32 分支）
//   - 日志改为 ESP_LOGI / ESP_LOGE
//   - g_running 作为 const volatile bool& 参数传入，由调用方控制生命周期
//   - 帧大小上限由 Kconfig CONFIG_MC_MAX_FRAME_LENGTH 决定

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace mc {

// 字节缓冲区类型别名
using Bytes = std::vector<std::uint8_t>;

// 协议版本（Minecraft Java 1.21.7 / 1.21.8）
inline constexpr std::int32_t kProtocolVersion = 772;

// ── 编码工具函数 ──────────────────────────────────────────────────────────────

void AppendVarInt(Bytes& output, std::int32_t value);
void AppendString(Bytes& output, const std::string& value);
void AppendInt16(Bytes& output, std::uint16_t value);
void AppendInt32(Bytes& output, std::int32_t value);
void AppendFloat(Bytes& output, float value);

// ── 解码工具函数 ──────────────────────────────────────────────────────────────

std::int32_t ReadVarInt(const Bytes& input, std::size_t& offset);
std::int16_t ReadInt16(const Bytes& input, std::size_t offset);
std::int32_t ReadInt32(const Bytes& input, std::size_t offset);
std::int64_t ReadInt64(const Bytes& input, std::size_t offset);
float        ReadFloat(const Bytes& input, std::size_t offset);
double       ReadDouble(const Bytes& input, std::size_t offset);
Bytes CopyPayload(const Bytes& packet, std::size_t offset, std::size_t length);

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

    /// 接收 1 字节；running=false 时提前返回 false
    bool ReceiveByte(std::uint8_t& byte, const volatile bool& running);

    /// 精确接收 length 字节；running=false 时抛出 runtime_error
    void ReceiveExact(Bytes& output, std::size_t length, const volatile bool& running);

    /// 双向掐断连接（线程安全，可从其他任务调用）：
    /// 阻塞中的 recv 会立刻返回 0，走「server closed」异常路径进入重连
    void Shutdown();

private:
    static bool IsTimeout();
    void Close();

    int socket_ = -1; // lwIP 文件描述符，-1 = 无效
};

// ── Minecraft 连接状态机 ──────────────────────────────────────────────────────

class MinecraftConnection {
public:
    MinecraftConnection();
    ~MinecraftConnection();

    /// 握手 + Login Start，完成后可调用 Run()
    void Connect(const std::string& host, std::uint16_t port, const std::string& username);

    /// 主循环，阻塞直到 running=false 或服务器断开
    void Run(const volatile bool& running);

    // ── 控制/观测接口（供 bot_control 从其他任务调用）────────────────────────
    // SendChat* 内部经 SendPacket 的发送互斥锁串行化，可与 Run() 所在任务并发；
    // 但调用方必须保证对象存活（见 bot_control 注册表）

    void SendChatCommand(const std::string& command);
    void SendChatMessage(const std::string& message);

    /// 相对位移一步并回报服务器（航位推算，无碰撞检测，依赖服务器传送纠偏）。
    /// yaw_deg 非空 → 带转向（MovePlayerPosRot），空 → 仅位置（MovePlayerPos）。
    /// 位置未同步时静默忽略。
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

    /// 掐断 socket，令 Run() 走异常路径退出（由外层重连循环接管）
    void RequestDisconnect() { socket_.Shutdown(); }

    /// 仅在 Play 状态下允许注入聊天/指令（其他状态发出会被服务器判为协议错误）
    bool ReadyForChat() const { return state_ == State::Play; }

    /// 首个 Synchronize Player Position 解析成功后为 true（移动的前提）
    bool HasPosition() const { return has_position_; }

    /// 当前跟踪坐标；未同步时返回 false 且不写出参
    bool GetPosition(double* x, double* y, double* z) const;

    const char*   StateName() const;
    std::uint64_t ReceivedWireBytes() const { return received_wire_bytes_; }
    std::uint64_t KeepAliveCount()    const { return keepalive_count_; }
    std::uint64_t PingCount()         const { return ping_count_; }

private:
    enum class State { Login, Configuration, Play };

    std::int32_t ReceiveSocketVarInt(const volatile bool& running);
    Bytes         ReceivePacket(const volatile bool& running);
    void          SendPacket(std::int32_t packet_id, const Bytes& payload = {});
    void          SendConfigurationIdentity();



    void HandleLogin        (std::int32_t pid, const Bytes& pkt, std::size_t off);
    void HandleConfiguration(std::int32_t pid, const Bytes& pkt, std::size_t off);
    void HandlePlay         (std::int32_t pid, const Bytes& pkt, std::size_t off);
    bool HandleEntityPacket (std::int32_t pid, const Bytes& pkt, std::size_t off);

    TcpSocket     socket_;
    // volatile：Run() 所在任务写、控制任务读（ReadyForChat / HasPosition 门禁）
    volatile State state_                = State::Login;
    volatile bool has_position_          = false;
    std::int32_t  compression_threshold_ = -1;
    std::uint64_t received_wire_bytes_   = 0;
    std::uint64_t ping_count_            = 0;
    std::uint64_t keepalive_count_       = 0;
    // 自身跟踪状态（读写均在 send_mutex_ 内：mc_afk 任务传送纠偏 vs 移动任务步进）
    double        x_ = 0.0, y_ = 0.0, z_ = 0.0;
    float         yaw_ = 0.0F, pitch_ = 0.0F;
    std::int32_t  sequence_ = 0;   // 方块交互包的 sequence 计数器

    // 实体追踪（send_mutex_ 内读写）。living = 出现过朝向证据 = 可攻击
    struct TrackedEntity {
        double x, y, z;
        bool   living;
    };
    std::unordered_map<std::int32_t, TrackedEntity> entities_;
    // 递归锁：串行化各任务的 socket 写入与位置状态读写
    //（StepMove 等在锁内更新位置后调用 SendPacket 再次进锁）
    SemaphoreHandle_t send_mutex_        = nullptr;
};

} // namespace mc
