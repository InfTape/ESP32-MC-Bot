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
#include <vector>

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
std::int32_t ReadInt32(const Bytes& input, std::size_t offset);
std::int64_t ReadInt64(const Bytes& input, std::size_t offset);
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

private:
    static bool IsTimeout();
    void Close();

    int socket_ = -1; // lwIP 文件描述符，-1 = 无效
};

// ── Minecraft 连接状态机 ──────────────────────────────────────────────────────

class MinecraftConnection {
public:
    /// 握手 + Login Start，完成后可调用 Run()
    void Connect(const std::string& host, std::uint16_t port, const std::string& username);

    /// 主循环，阻塞直到 running=false 或服务器断开
    void Run(const volatile bool& running);

private:
    enum class State { Login, Configuration, Play };

    std::int32_t ReceiveSocketVarInt(const volatile bool& running);
    Bytes         ReceivePacket(const volatile bool& running);
    void          SendPacket(std::int32_t packet_id, const Bytes& payload = {});
    void          SendConfigurationIdentity();
    void          SendChatCommand(const std::string& command);
    void          SendChatMessage(const std::string& message);



    void HandleLogin        (std::int32_t pid, const Bytes& pkt, std::size_t off);
    void HandleConfiguration(std::int32_t pid, const Bytes& pkt, std::size_t off);
    void HandlePlay         (std::int32_t pid, const Bytes& pkt, std::size_t off);

    TcpSocket     socket_;
    State         state_                 = State::Login;
    std::int32_t  compression_threshold_ = -1;
    std::uint64_t received_wire_bytes_   = 0;
    std::uint64_t ping_count_            = 0;
};

} // namespace mc
