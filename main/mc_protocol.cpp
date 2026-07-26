// mc_protocol.cpp ── Minecraft 协议实现（ESP32-S3 / ESP-IDF 移植版）
//
// 移植要点：
//   1. socket 层：纯 POSIX/lwIP-BSD，无 _WIN32 分支
//   2. 日志：ESP_LOGI / ESP_LOGE 代替 std::cout / std::cerr
//   3. 帧上限：CONFIG_MC_MAX_FRAME_LENGTH（Kconfig，由 sdkconfig 注入）
//   4. 协议逻辑（VarInt / 状态机 / 压缩）与 PC 版完全相同

// ── lwIP BSD 兼容头文件 ───────────────────────────────────────────────────────
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <unistd.h>
// errno 通过 <cerrno> 引入（见下方 C++ 头文件区）

// ── zlib（通过 idf_component.yml 引入 espressif/zlib）────────────────────────
#include <zlib.h>

// ── ESP-IDF ──────────────────────────────────────────────────────────────────
#include "esp_log.h"
#include "sdkconfig.h"

// ── 标准 C++ ─────────────────────────────────────────────────────────────────
#include <cerrno>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

#include "mc_protocol.hpp"

static const char* TAG = "mc_proto";

namespace mc {

// ════════════════════════════════════════════════════════════════════════════
// 编码工具
// ════════════════════════════════════════════════════════════════════════════

void AppendVarInt(Bytes& output, const std::int32_t value)
{
    std::uint32_t current = static_cast<std::uint32_t>(value);
    do {
        std::uint8_t byte = static_cast<std::uint8_t>(current & 0x7FU);
        current >>= 7U;
        if (current != 0) byte |= 0x80U;
        output.push_back(byte);
    } while (current != 0);
}

std::int32_t ReadVarInt(const Bytes& input, std::size_t& offset)
{
    std::uint32_t result = 0;
    for (unsigned int i = 0; i < 5; ++i) {
        if (offset >= input.size())
            throw std::runtime_error("truncated VarInt");
        const std::uint8_t byte = input[offset++];
        result |= static_cast<std::uint32_t>(byte & 0x7FU) << (7U * i);
        if ((byte & 0x80U) == 0)
            return static_cast<std::int32_t>(result);
    }
    throw std::runtime_error("VarInt is too large");
}

void AppendString(Bytes& output, const std::string& value)
{
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
        throw std::runtime_error("string is too large");
    AppendVarInt(output, static_cast<std::int32_t>(value.size()));
    output.insert(output.end(), value.begin(), value.end());
}

void AppendInt16(Bytes& output, const std::uint16_t value)
{
    output.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    output.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void AppendInt32(Bytes& output, const std::int32_t value)
{
    const std::uint32_t bits = static_cast<std::uint32_t>(value);
    for (int shift = 24; shift >= 0; shift -= 8)
        output.push_back(static_cast<std::uint8_t>((bits >> shift) & 0xFFU));
}

void AppendInt64(Bytes& output, const std::int64_t value)
{
    const std::uint64_t bits = static_cast<std::uint64_t>(value);
    for (int shift = 56; shift >= 0; shift -= 8)
        output.push_back(static_cast<std::uint8_t>((bits >> shift) & 0xFFU));
}


void AppendFloat(Bytes& output, const float value)
{
    static_assert(sizeof(float) == sizeof(std::uint32_t), "32-bit float required");
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    AppendInt32(output, static_cast<std::int32_t>(bits));
}

std::int16_t ReadInt16(const Bytes& input, const std::size_t offset)
{
    if (offset > input.size() || input.size() - offset < 2)
        throw std::runtime_error("truncated Int16");
    return static_cast<std::int16_t>(
        (static_cast<std::uint16_t>(input[offset]) << 8U) | input[offset + 1]);
}

std::int32_t ReadInt32(const Bytes& input, const std::size_t offset)
{
    if (offset > input.size() || input.size() - offset < 4)
        throw std::runtime_error("truncated Int32");
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i)
        value = (value << 8U) | input[offset + i];
    return static_cast<std::int32_t>(value);
}

std::int64_t ReadInt64(const Bytes& input, const std::size_t offset)
{
    if (offset > input.size() || input.size() - offset < 8)
        throw std::runtime_error("truncated Int64");
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i)
        value = (value << 8U) | input[offset + i];
    return static_cast<std::int64_t>(value);
}

float ReadFloat(const Bytes& input, const std::size_t offset)
{
    const std::uint32_t bits = static_cast<std::uint32_t>(ReadInt32(input, offset));
    float value = 0.0F;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

double ReadDouble(const Bytes& input, const std::size_t offset)
{
    static_assert(sizeof(double) == sizeof(std::uint64_t), "64-bit double required");
    const std::uint64_t bits = static_cast<std::uint64_t>(ReadInt64(input, offset));
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

static void AppendDouble(Bytes& output, const double value)
{
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    AppendInt64(output, static_cast<std::int64_t>(bits));
}

// Minecraft Position 类型：x/z 各 26 位、y 12 位打包进 int64
static std::int64_t EncodeBlockPos(const std::int32_t x, const std::int32_t y,
                                   const std::int32_t z)
{
    return ((static_cast<std::int64_t>(x) & 0x3FFFFFFLL) << 38) |
           ((static_cast<std::int64_t>(z) & 0x3FFFFFFLL) << 12) |
           (static_cast<std::int64_t>(y) & 0xFFFLL);
}

Bytes CopyPayload(const Bytes& packet, const std::size_t offset, const std::size_t length)
{
    if (offset > packet.size() || packet.size() - offset < length)
        throw std::runtime_error("truncated packet payload");
    return Bytes(packet.begin() + static_cast<std::ptrdiff_t>(offset),
                 packet.begin() + static_cast<std::ptrdiff_t>(offset + length));
}

// ════════════════════════════════════════════════════════════════════════════
// 数据包 ID 常量（协议 772 = Java 1.21.7 / 1.21.8）
// ════════════════════════════════════════════════════════════════════════════

namespace PacketId {
namespace LoginClientbound {
    constexpr std::int32_t Disconnect    = 0;
    constexpr std::int32_t LoginFinished = 2;
    constexpr std::int32_t SetCompression= 3;
}
namespace LoginServerbound {
    constexpr std::int32_t LoginStart    = 0;
    constexpr std::int32_t Acknowledged  = 3;
}
namespace ConfigurationClientbound {
    constexpr std::int32_t Disconnect      = 2;
    constexpr std::int32_t Finish          = 3;
    constexpr std::int32_t KeepAlive       = 4;
    constexpr std::int32_t Ping            = 5;
    constexpr std::int32_t SelectKnownPacks= 14;
}
namespace ConfigurationServerbound {
    constexpr std::int32_t ClientInformation = 0;
    constexpr std::int32_t CustomPayload     = 2;
    constexpr std::int32_t Finish            = 3;
    constexpr std::int32_t KeepAlive         = 4;
    constexpr std::int32_t Pong              = 5;
    constexpr std::int32_t SelectKnownPacks  = 7;
}
namespace PlayClientbound {
    constexpr std::int32_t AddEntity         = 1;
    constexpr std::int32_t ChunkBatchFinished= 11;
    constexpr std::int32_t ChunkBatchStart   = 12;
    constexpr std::int32_t Disconnect        = 28;
    constexpr std::int32_t EntityPositionSync= 31;
    constexpr std::int32_t KeepAlive         = 38;
    constexpr std::int32_t Login             = 43;
    constexpr std::int32_t MoveEntityPos     = 46;
    constexpr std::int32_t MoveEntityPosRot  = 47;
    constexpr std::int32_t MoveEntityRot     = 49;
    constexpr std::int32_t Ping              = 54;
    constexpr std::int32_t PlayerPosition    = 65;
    constexpr std::int32_t RemoveEntities    = 70;
    constexpr std::int32_t RotateHead        = 76;
    constexpr std::int32_t StartConfiguration= 111;
    constexpr std::int32_t TeleportEntity    = 118;
}
namespace PlayServerbound {
    constexpr std::int32_t AcceptTeleportation= 0;
    constexpr std::int32_t ChatCommand        = 6;
    constexpr std::int32_t ChatPacket         = 8;
    constexpr std::int32_t ChunkBatchReceived = 10;
    constexpr std::int32_t ConfigurationAcknowledged = 15;
    constexpr std::int32_t Interact           = 25;
    constexpr std::int32_t KeepAlive          = 27;
    constexpr std::int32_t MovePlayerPos      = 29;
    constexpr std::int32_t MovePlayerPosRot   = 30;
    constexpr std::int32_t PlayerLoaded       = 43;
    constexpr std::int32_t Pong               = 44;
    constexpr std::int32_t Swing              = 60;
    constexpr std::int32_t UseItemOn          = 63;
    constexpr std::int32_t UseItem            = 64;
}
} // namespace PacketId

// ════════════════════════════════════════════════════════════════════════════
// TcpSocket 实现（lwIP POSIX 兼容层）
// ════════════════════════════════════════════════════════════════════════════

TcpSocket::~TcpSocket() { Close(); }

void TcpSocket::Connect(const std::string& host, const std::uint16_t port)
{
    addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* addresses = nullptr;
    const std::string port_str = std::to_string(port);
    const int gai_ret = getaddrinfo(host.c_str(), port_str.c_str(), &hints, &addresses);
    if (gai_ret != 0)
        throw std::runtime_error("getaddrinfo failed: " + std::to_string(gai_ret));

    for (addrinfo* a = addresses; a != nullptr; a = a->ai_next) {
        socket_ = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (socket_ < 0) continue;
        if (connect(socket_, a->ai_addr, static_cast<int>(a->ai_addrlen)) == 0) break;
        Close();
    }
    freeaddrinfo(addresses);

    if (socket_ < 0)
        throw std::runtime_error("could not connect to " + host + ':' + port_str);

    // 接收超时 1 秒，使 ReceiveByte 能定期检查 running 标志
    timeval tv{};
    tv.tv_sec  = 1;
    tv.tv_usec = 0;
    setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    // 发送超时 10 秒：对端假死时 SendAll 不会永久阻塞
    // （HTTP 注入发送在锁内等待，必须有界）
    timeval snd_tv{};
    snd_tv.tv_sec  = 10;
    snd_tv.tv_usec = 0;
    setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
}

void TcpSocket::SendAll(const Bytes& bytes)
{
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        const std::size_t rem = bytes.size() - sent;
        const int chunk = static_cast<int>(
            rem > static_cast<std::size_t>(std::numeric_limits<int>::max())
                ? std::numeric_limits<int>::max() : rem);
        const int n = send(socket_,
                           reinterpret_cast<const char*>(bytes.data() + sent),
                           chunk, 0);
        if (n <= 0) throw std::runtime_error("socket send failed");
        sent += static_cast<std::size_t>(n);
    }
}

bool TcpSocket::ReceiveByte(std::uint8_t& byte, const volatile bool& running)
{
    while (running) {
        const int n = recv(socket_, reinterpret_cast<char*>(&byte), 1, 0);
        if (n == 1) return true;
        if (n == 0) throw std::runtime_error("server closed the connection");
        if (IsTimeout()) continue;
        throw std::runtime_error("socket recv failed");
    }
    return false;
}

void TcpSocket::ReceiveExact(Bytes& output, const std::size_t length,
                             const volatile bool& running)
{
    output.resize(length);
    std::size_t received = 0;
    while (received < length && running) {
        const std::size_t rem = length - received;
        const int chunk = static_cast<int>(
            rem > static_cast<std::size_t>(std::numeric_limits<int>::max())
                ? std::numeric_limits<int>::max() : rem);
        const int n = recv(socket_,
                           reinterpret_cast<char*>(output.data() + received),
                           chunk, 0);
        if (n > 0) { received += static_cast<std::size_t>(n); continue; }
        if (n == 0) throw std::runtime_error("server closed the connection");
        if (IsTimeout()) continue;
        throw std::runtime_error("socket recv failed");
    }
    if (received != length)
        throw std::runtime_error("receive interrupted before completion");
}

void TcpSocket::Shutdown()
{
    // 只 shutdown 不 close：fd 的关闭仍归属主任务（析构），
    // 避免 fd 号被复用后误伤其他连接
    if (socket_ >= 0)
        shutdown(socket_, SHUT_RDWR);
}

bool TcpSocket::IsTimeout()
{
    return errno == EAGAIN || errno == EWOULDBLOCK;
}

void TcpSocket::Close()
{
    if (socket_ < 0) return;
    close(socket_);
    socket_ = -1;
}

// ════════════════════════════════════════════════════════════════════════════
// MinecraftConnection 实现
// ════════════════════════════════════════════════════════════════════════════

namespace {
struct MutexGuard {
    explicit MutexGuard(SemaphoreHandle_t mutex) : mutex_(mutex) { xSemaphoreTakeRecursive(mutex_, portMAX_DELAY); }
    ~MutexGuard() { xSemaphoreGiveRecursive(mutex_); }
    MutexGuard(const MutexGuard&)            = delete;
    MutexGuard& operator=(const MutexGuard&) = delete;
    SemaphoreHandle_t mutex_;
};
} // namespace

MinecraftConnection::MinecraftConnection()
{
    send_mutex_ = xSemaphoreCreateRecursiveMutex();
    if (send_mutex_ == nullptr)
        throw std::runtime_error("failed to create send mutex");
}

MinecraftConnection::~MinecraftConnection()
{
    if (send_mutex_ != nullptr)
        vSemaphoreDelete(send_mutex_);
}

const char* MinecraftConnection::StateName() const
{
    switch (state_) {
    case State::Login:         return "login";
    case State::Configuration: return "configuration";
    case State::Play:          return "play";
    }
    return "unknown";
}

void MinecraftConnection::Connect(const std::string& host, const std::uint16_t port,
                                  const std::string& username)
{
    if (username.empty() || username.size() > 16)
        throw std::runtime_error("offline username must be 1-16 bytes");

    socket_.Connect(host, port);
    ESP_LOGI(TAG, "[network] connected to %s:%" PRIu16, host.c_str(), port);

    // Handshake
    Bytes hs;
    AppendVarInt(hs, kProtocolVersion);
    AppendString(hs, host);
    AppendInt16(hs, port);
    AppendVarInt(hs, 2); // next state: login
    SendPacket(0, hs);

    // Login Start（offline-mode：UUID 全零）
    Bytes ls;
    AppendString(ls, username);
    ls.insert(ls.end(), 16, 0);
    SendPacket(PacketId::LoginServerbound::LoginStart, ls);
    ESP_LOGI(TAG, "[login] sent Login Start as %s", username.c_str());
}

void MinecraftConnection::Run(const volatile bool& running)
{
    while (running) {
        const Bytes packet = ReceivePacket(running);
        if (packet.empty()) break; // running=false 时 ReceiveSocketVarInt 可能返回空

        std::size_t offset = 0;
        const std::int32_t pid = ReadVarInt(packet, offset);

        switch (state_) {
        case State::Login:         HandleLogin(pid, packet, offset);         break;
        case State::Configuration: HandleConfiguration(pid, packet, offset); break;
        case State::Play:          HandlePlay(pid, packet, offset);           break;
        }
    }
}

// ── 私有辅助 ─────────────────────────────────────────────────────────────────

std::int32_t MinecraftConnection::ReceiveSocketVarInt(const volatile bool& running)
{
    std::uint32_t result = 0;
    for (unsigned int i = 0; i < 5; ++i) {
        std::uint8_t byte = 0;
        if (!socket_.ReceiveByte(byte, running))
            return 0; // running=false，正常退出
        result |= static_cast<std::uint32_t>(byte & 0x7FU) << (7U * i);
        if ((byte & 0x80U) == 0)
            return static_cast<std::int32_t>(result);
    }
    throw std::runtime_error("frame length VarInt too large");
}

Bytes MinecraftConnection::ReceivePacket(const volatile bool& running)
{
    const std::int32_t frame_len = ReceiveSocketVarInt(running);
    if (frame_len == 0) return {}; // running=false

    if (frame_len < 0 || frame_len > CONFIG_MC_MAX_FRAME_LENGTH)
        throw std::runtime_error("invalid frame length: " + std::to_string(frame_len));

    Bytes frame;
    socket_.ReceiveExact(frame, static_cast<std::size_t>(frame_len), running);
    received_wire_bytes_ += static_cast<std::uint64_t>(frame_len);

    // 未启用压缩
    if (compression_threshold_ < 0) return frame;

    // 解析压缩帧头部的 uncompressed_length
    std::size_t off = 0;
    const std::int32_t uncomp_len = ReadVarInt(frame, off);
    if (uncomp_len == 0) // 未压缩（小于阈值的包）
        return Bytes(frame.begin() + static_cast<std::ptrdiff_t>(off), frame.end());

    if (uncomp_len < compression_threshold_ || uncomp_len > CONFIG_MC_MAX_FRAME_LENGTH)
        throw std::runtime_error("bad uncompressed_length: " + std::to_string(uncomp_len));

    if (uncomp_len > 100000) {
        // 在 QEMU 或无外置 PSRAM 模式下，直接忽略超过 100KB 的世界区块渲染包（对 AFK 挂机发指令无任何作用）
        return {0x80, 0x80, 0x01}; // 返回一个未使用的虚拟 Packet ID (16384)，让状态机静默丢弃
    }

    Bytes packet(static_cast<std::size_t>(uncomp_len));
    uLongf dest_len = static_cast<uLongf>(packet.size());
    const int z = uncompress(packet.data(), &dest_len,
                             frame.data() + off,
                             static_cast<uLong>(frame.size() - off));
    if (z != Z_OK || dest_len != packet.size())
        throw std::runtime_error("zlib uncompress failed: " + std::to_string(z));
    return packet;
}

void MinecraftConnection::SendPacket(const std::int32_t pid, const Bytes& payload)
{
    // 发送互斥锁：本任务与控制任务（HTTP 注入）可能并发调用，
    // 同时保护 compression_threshold_ 的读取与 wire 写入的原子性
    const MutexGuard guard(send_mutex_);

    Bytes packet;
    AppendVarInt(packet, pid);
    packet.insert(packet.end(), payload.begin(), payload.end());

    Bytes frame;
    if (compression_threshold_ < 0) {
        frame = std::move(packet);
    } else if (packet.size() < static_cast<std::size_t>(compression_threshold_)) {
        // 低于阈值：发送未压缩（uncompressed_length = 0）
        AppendVarInt(frame, 0);
        frame.insert(frame.end(), packet.begin(), packet.end());
    } else {
        // 超过阈值：压缩发送
        AppendVarInt(frame, static_cast<std::int32_t>(packet.size()));
        uLongf comp_size = compressBound(static_cast<uLong>(packet.size()));
        const std::size_t start = frame.size();
        frame.resize(start + static_cast<std::size_t>(comp_size));
        const int z = compress2(frame.data() + start, &comp_size,
                                packet.data(), static_cast<uLong>(packet.size()),
                                Z_DEFAULT_COMPRESSION);
        if (z != Z_OK)
            throw std::runtime_error("zlib compress failed: " + std::to_string(z));
        frame.resize(start + static_cast<std::size_t>(comp_size));
    }

    Bytes wire;
    AppendVarInt(wire, static_cast<std::int32_t>(frame.size()));
    wire.insert(wire.end(), frame.begin(), frame.end());
    socket_.SendAll(wire);
}

void MinecraftConnection::SendConfigurationIdentity()
{
    // minecraft:brand
    Bytes brand;
    AppendString(brand, "minecraft:brand");
    AppendString(brand, "esp32-afk");
    SendPacket(PacketId::ConfigurationServerbound::CustomPayload, brand);

    // Client Information
    Bytes info;
    AppendString(info, "en_US");
    info.push_back(2);          // view distance
    AppendVarInt(info, 0);      // chat mode: disabled
    info.push_back(1);          // chat colours
    info.push_back(0);          // displayed skin parts: none
    AppendVarInt(info, 1);      // main hand: right
    info.push_back(0);          // text filtering: disabled
    info.push_back(0);          // allow listing: no
    AppendVarInt(info, 2);      // particle status: minimal
    SendPacket(PacketId::ConfigurationServerbound::ClientInformation, info);
}

void MinecraftConnection::SendChatCommand(const std::string& command)
{
    std::string cmd = command;
    if (!cmd.empty() && cmd[0] == '/') {
        cmd = cmd.substr(1);
    }
    Bytes payload;
    AppendString(payload, cmd);
    SendPacket(PacketId::PlayServerbound::ChatCommand, payload);
    ESP_LOGI(TAG, "[play] sent ChatCommand: /%s", cmd.c_str());
}

void MinecraftConnection::SendChatMessage(const std::string& message)
{
    Bytes payload;
    AppendString(payload, message);
    AppendInt64(payload, 1700000000000LL); // Timestamp
    AppendInt64(payload, 0LL);             // Salt
    payload.push_back(0x00);               // Signature optional (false)
    AppendVarInt(payload, 0);              // LastSeenMessages Offset
    payload.push_back(0x00);               // Acknowledged bitset byte 1
    payload.push_back(0x00);               // Acknowledged bitset byte 2
    payload.push_back(0x00);               // Acknowledged bitset byte 3
    payload.push_back(0x00);               // Checksum (1.21.4+)
    SendPacket(PacketId::PlayServerbound::ChatPacket, payload);
    ESP_LOGI(TAG, "[play] sent ChatMessage: %s", message.c_str());
}


// ── 移动与交互 ───────────────────────────────────────────────────────────────

void MinecraftConnection::StepMove(const double dx, const double dy, const double dz,
                                   const bool on_ground, const float* yaw_deg)
{
    const MutexGuard guard(send_mutex_);
    if (!has_position_) return;

    x_ += dx;
    y_ += dy;
    z_ += dz;
    if (yaw_deg != nullptr) yaw_ = *yaw_deg;

    Bytes payload;
    AppendDouble(payload, x_);
    AppendDouble(payload, y_);
    AppendDouble(payload, z_);
    if (yaw_deg != nullptr) {
        AppendFloat(payload, yaw_);
        AppendFloat(payload, pitch_);
    }
    payload.push_back(on_ground ? 0x01 : 0x00); // flags：bit0 = on_ground
    SendPacket(yaw_deg != nullptr ? PacketId::PlayServerbound::MovePlayerPosRot
                                  : PacketId::PlayServerbound::MovePlayerPos,
               payload);
}

bool MinecraftConnection::GetPosition(double* x, double* y, double* z) const
{
    const MutexGuard guard(send_mutex_);
    if (!has_position_) return false;
    *x = x_;
    *y = y_;
    *z = z_;
    return true;
}

void MinecraftConnection::SendUseItem()
{
    const MutexGuard guard(send_mutex_);

    Bytes payload;
    AppendVarInt(payload, 0);            // hand：主手
    AppendVarInt(payload, ++sequence_);
    AppendFloat(payload, yaw_);          // 服务器以此定投掷物/视线方向
    AppendFloat(payload, pitch_);
    SendPacket(PacketId::PlayServerbound::UseItem, payload);

    Bytes swing;
    AppendVarInt(swing, 0);
    SendPacket(PacketId::PlayServerbound::Swing, swing);
    ESP_LOGI(TAG, "[play] sent UseItem (main hand)");
}

void MinecraftConnection::SendUseItemOn(const std::int32_t bx, const std::int32_t by,
                                        const std::int32_t bz, const std::int32_t face)
{
    const MutexGuard guard(send_mutex_);

    Bytes payload;
    AppendVarInt(payload, 0);                        // hand：主手
    AppendInt64(payload, EncodeBlockPos(bx, by, bz));
    AppendVarInt(payload, face);
    AppendFloat(payload, 0.5F);                      // 命中点取方块面中心
    AppendFloat(payload, 0.5F);
    AppendFloat(payload, 0.5F);
    payload.push_back(0x00);                         // inside_block = false
    payload.push_back(0x00);                         // world_border_hit = false
    AppendVarInt(payload, ++sequence_);
    SendPacket(PacketId::PlayServerbound::UseItemOn, payload);

    Bytes swing;
    AppendVarInt(swing, 0);
    SendPacket(PacketId::PlayServerbound::Swing, swing);
    ESP_LOGI(TAG, "[play] sent UseItemOn (%" PRId32 ", %" PRId32 ", %" PRId32 ") face=%" PRId32,
             bx, by, bz, face);
}

// ── 实体追踪与攻击 ───────────────────────────────────────────────────────────

/// 实体相关 clientbound 包的统一入口；返回 true = 已处理。
/// 视距设为 2（ClientInformation），服务器只同步附近少量实体，映射表很小；
/// 上限 256 条作熔断，防止异常服务器撑爆内存
bool MinecraftConnection::HandleEntityPacket(const std::int32_t pid, const Bytes& pkt,
                                             const std::size_t off)
{
    if (pid == PacketId::PlayClientbound::AddEntity) {
        std::size_t o = off;
        const std::int32_t eid = ReadVarInt(pkt, o);
        o += 16;              // UUID
        ReadVarInt(pkt, o);   // 实体类型（活体判据不依赖类型表，见 living）
        const double ex = ReadDouble(pkt, o);
        const double ey = ReadDouble(pkt, o + 8);
        const double ez = ReadDouble(pkt, o + 16);
        const MutexGuard guard(send_mutex_);
        if (entities_.size() < 256 || entities_.count(eid) != 0)
            entities_[eid] = TrackedEntity{ex, ey, ez, false};
        return true;
    }

    if (pid == PacketId::PlayClientbound::EntityPositionSync ||
        pid == PacketId::PlayClientbound::TeleportEntity) {
        // 两者同构：eid + 位置 3×double + 速度 3×double + yaw/pitch + …
        std::size_t o = off;
        const std::int32_t eid = ReadVarInt(pkt, o);
        const double ex = ReadDouble(pkt, o);
        const double ey = ReadDouble(pkt, o + 8);
        const double ez = ReadDouble(pkt, o + 16);
        const MutexGuard guard(send_mutex_);
        const auto it = entities_.find(eid);
        if (it != entities_.end()) {
            it->second.x = ex;
            it->second.y = ey;
            it->second.z = ez;
        }
        return true;
    }

    if (pid == PacketId::PlayClientbound::MoveEntityPos ||
        pid == PacketId::PlayClientbound::MoveEntityPosRot) {
        std::size_t o = off;
        const std::int32_t eid = ReadVarInt(pkt, o);
        const double dx = ReadInt16(pkt, o)     / 4096.0;   // 定点：格 × 4096
        const double dy = ReadInt16(pkt, o + 2) / 4096.0;
        const double dz = ReadInt16(pkt, o + 4) / 4096.0;
        const MutexGuard guard(send_mutex_);
        const auto it = entities_.find(eid);
        if (it != entities_.end()) {
            it->second.x += dx;
            it->second.y += dy;
            it->second.z += dz;
            if (pid == PacketId::PlayClientbound::MoveEntityPosRot)
                it->second.living = true;
        }
        return true;
    }

    if (pid == PacketId::PlayClientbound::MoveEntityRot ||
        pid == PacketId::PlayClientbound::RotateHead) {
        std::size_t o = off;
        const std::int32_t eid = ReadVarInt(pkt, o);
        const MutexGuard guard(send_mutex_);
        const auto it = entities_.find(eid);
        if (it != entities_.end())
            it->second.living = true;
        return true;
    }

    if (pid == PacketId::PlayClientbound::RemoveEntities) {
        std::size_t o = off;
        const std::int32_t count = ReadVarInt(pkt, o);
        const MutexGuard guard(send_mutex_);
        for (std::int32_t i = 0; i < count; ++i)
            entities_.erase(ReadVarInt(pkt, o));
        return true;
    }

    return false;
}

MinecraftConnection::AttackOutcome MinecraftConnection::AttackNearest()
{
    const MutexGuard guard(send_mutex_);
    AttackOutcome outcome{false, 0, 0.0};
    if (!has_position_) return outcome;

    // 原版近战触及距离 3 格（按脚底坐标近似）
    double best = 3.0 * 3.0;
    for (const auto& [eid, e] : entities_) {
        if (!e.living) continue;
        const double dx = e.x - x_;
        const double dy = e.y - y_;
        const double dz = e.z - z_;
        const double d2 = dx * dx + dy * dy + dz * dz;
        if (d2 <= best) {
            best              = d2;
            outcome.found     = true;
            outcome.entity_id = eid;
        }
    }
    if (!outcome.found) return outcome;
    outcome.distance = std::sqrt(best);

    Bytes payload;
    AppendVarInt(payload, outcome.entity_id);
    AppendVarInt(payload, 1);   // type = attack
    payload.push_back(0x00);    // sneaking = false
    SendPacket(PacketId::PlayServerbound::Interact, payload);

    Bytes swing;
    AppendVarInt(swing, 0);
    SendPacket(PacketId::PlayServerbound::Swing, swing);
    ESP_LOGI(TAG, "[play] attacked entity %" PRId32 " at %.2f blocks",
             outcome.entity_id, outcome.distance);
    return outcome;
}

std::size_t MinecraftConnection::EntityCount() const
{
    const MutexGuard guard(send_mutex_);
    return entities_.size();
}

// ── 状态处理器 ───────────────────────────────────────────────────────────────

void MinecraftConnection::HandleLogin(const std::int32_t pid, const Bytes& pkt,
                                      std::size_t off)
{
    if (pid == PacketId::LoginClientbound::SetCompression) {
        const std::int32_t thr = ReadVarInt(pkt, off);
        if (thr < 0) throw std::runtime_error("negative compression threshold");
        compression_threshold_ = thr;
        ESP_LOGI(TAG, "[login] compression enabled, threshold=%" PRId32, thr);
        return;
    }
    if (pid == PacketId::LoginClientbound::LoginFinished) {
        SendPacket(PacketId::LoginServerbound::Acknowledged);
        state_ = State::Configuration;
        SendConfigurationIdentity();
        ESP_LOGI(TAG, "[login] accepted; entered Configuration state");
        return;
    }
    if (pid == PacketId::LoginClientbound::Disconnect)
        throw std::runtime_error("server disconnected during Login");
}

void MinecraftConnection::HandleConfiguration(const std::int32_t pid, const Bytes& pkt,
                                              std::size_t off)
{
    if (pid == PacketId::ConfigurationClientbound::KeepAlive) {
        SendPacket(PacketId::ConfigurationServerbound::KeepAlive,
                   CopyPayload(pkt, off, 8));
        return;
    }
    if (pid == PacketId::ConfigurationClientbound::Ping) {
        SendPacket(PacketId::ConfigurationServerbound::Pong,
                   CopyPayload(pkt, off, 4));
        return;
    }
    if (pid == PacketId::ConfigurationClientbound::SelectKnownPacks) {
        Bytes empty;
        AppendVarInt(empty, 0);
        SendPacket(PacketId::ConfigurationServerbound::SelectKnownPacks, empty);
        ESP_LOGI(TAG, "[config] selected no known packs");
        return;
    }
    if (pid == PacketId::ConfigurationClientbound::Finish) {
        SendPacket(PacketId::ConfigurationServerbound::Finish);
        state_ = State::Play;
        ESP_LOGI(TAG, "[config] finished; entered Play state");
        return;
    }
    if (pid == PacketId::ConfigurationClientbound::Disconnect)
        throw std::runtime_error("server disconnected during Configuration");
}

void MinecraftConnection::HandlePlay(const std::int32_t pid, const Bytes& pkt,
                                     std::size_t off)
{
    if (HandleEntityPacket(pid, pkt, off)) return;

    if (pid == PacketId::PlayClientbound::KeepAlive) {
        const std::int64_t id = ReadInt64(pkt, off);
        SendPacket(PacketId::PlayServerbound::KeepAlive,
                   CopyPayload(pkt, off, 8));
        ++keepalive_count_;
        ESP_LOGI(TAG, "[play] KeepAlive %" PRId64 " replied; rcvd %" PRIu64 " KiB; pings %" PRIu64,
                 id, received_wire_bytes_ / 1024ULL, ping_count_);
        return;
    }
    if (pid == PacketId::PlayClientbound::Ping) {
        const std::int32_t id = ReadInt32(pkt, off);
        (void)id;
        SendPacket(PacketId::PlayServerbound::Pong,
                   CopyPayload(pkt, off, 4));
        ++ping_count_;
        return;
    }
    if (pid == PacketId::PlayClientbound::PlayerPosition) {
        const std::int32_t tp_id = ReadVarInt(pkt, off);

        // 772 格式：teleport_id 之后是 位置 3×double、速度 3×double、
        // yaw/pitch 2×float、相对标志 int32，共 60 字节。
        // 这是自身坐标的唯一权威来源（区块被丢弃，无世界模型），
        // 也承担走进墙里之后的服务器纠偏
        if (pkt.size() - off >= 60) {
            const double px        = ReadDouble(pkt, off);
            const double py        = ReadDouble(pkt, off + 8);
            const double pz        = ReadDouble(pkt, off + 16);
            const float  pyaw      = ReadFloat(pkt, off + 48);
            const float  ppitch    = ReadFloat(pkt, off + 52);
            const std::int32_t rel = ReadInt32(pkt, off + 56);

            const MutexGuard guard(send_mutex_);
            x_     = (rel & 0x01) ? x_ + px : px;
            y_     = (rel & 0x02) ? y_ + py : py;
            z_     = (rel & 0x04) ? z_ + pz : pz;
            yaw_   = (rel & 0x08) ? yaw_ + pyaw : pyaw;
            pitch_ = (rel & 0x10) ? pitch_ + ppitch : ppitch;
            has_position_ = true;
        }

        Bytes resp;
        AppendVarInt(resp, tp_id);
        SendPacket(PacketId::PlayServerbound::AcceptTeleportation, resp);

        // 仿原版客户端：确认传送后立刻回报落点，让服务器认可当前坐标
        if (has_position_) {
            const MutexGuard guard(send_mutex_);
            Bytes confirm;
            AppendDouble(confirm, x_);
            AppendDouble(confirm, y_);
            AppendDouble(confirm, z_);
            AppendFloat(confirm, yaw_);
            AppendFloat(confirm, pitch_);
            confirm.push_back(0x00);
            SendPacket(PacketId::PlayServerbound::MovePlayerPosRot, confirm);
            ESP_LOGI(TAG, "[play] teleport %" PRId32 " confirmed at (%.1f, %.1f, %.1f)",
                     tp_id, x_, y_, z_);
        } else {
            ESP_LOGI(TAG, "[play] teleport %" PRId32 " confirmed", tp_id);
        }
        return;
    }
    if (pid == PacketId::PlayClientbound::Login) {
        SendPacket(PacketId::PlayServerbound::PlayerLoaded);
        ESP_LOGI(TAG, "[play] Join Game received; Player Loaded sent");
#ifdef CONFIG_MC_AUTHME_PASSWORD
        if (std::string(CONFIG_MC_AUTHME_PASSWORD).length() > 0) {
            std::string pass = CONFIG_MC_AUTHME_PASSWORD;
            SendChatCommand("login " + pass);
        }
#endif
        SendChatMessage("1");
        return;
    }

    if (pid == PacketId::PlayClientbound::ChunkBatchStart) return;
    if (pid == PacketId::PlayClientbound::ChunkBatchFinished) {
        Bytes resp;
        AppendFloat(resp, 1.0F);
        SendPacket(PacketId::PlayServerbound::ChunkBatchReceived, resp);
        ESP_LOGI(TAG, "[play] chunk batch discarded and acknowledged");
        return;
    }
    if (pid == PacketId::PlayClientbound::Disconnect)

        throw std::runtime_error("server disconnected during Play");

    if (pid == PacketId::PlayClientbound::StartConfiguration) {
        SendPacket(PacketId::PlayServerbound::ConfigurationAcknowledged);
        state_ = State::Configuration;
        ESP_LOGI(TAG, "[play] Start Configuration received; returned to Configuration state");
        return;
    }
}



} // namespace mc
