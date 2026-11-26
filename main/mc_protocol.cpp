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
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
// errno 通过 <cerrno> 引入（见下方 C++ 头文件区）

// ── zlib（通过 idf_component.yml 引入 espressif/zlib）────────────────────────
#include <zlib.h>

// ── ESP-IDF ──────────────────────────────────────────────────────────────────
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

// ── 标准 C++ ─────────────────────────────────────────────────────────────────
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

#include "mc_protocol.hpp"
#include "mc_proxy.hpp"
#include "mc_proxy_latency.hpp"
#include "mc_proxy_transport.hpp"
#include "slot_reader.hpp"
#include "text_component.hpp"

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

std::int32_t ReadVarInt(std::span<const std::uint8_t> input, std::size_t& offset)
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

void AppendDouble(Bytes& output, const double value)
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
// 数据包 ID 常量（协议 774 = Java 1.21.11）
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
    constexpr std::int32_t ContainerSetContent = 18;
    constexpr std::int32_t ContainerSetSlot  = 20;
    constexpr std::int32_t Disconnect        = 32;
    constexpr std::int32_t EntityPositionSync= 35;
    constexpr std::int32_t KeepAlive         = 43;
    constexpr std::int32_t LevelChunkWithLight = 44;
    constexpr std::int32_t Login             = 48;
    constexpr std::int32_t MoveEntityPos     = 51;
    constexpr std::int32_t MoveEntityPosRot  = 52;
    constexpr std::int32_t MoveEntityRot     = 54;
    constexpr std::int32_t Ping              = 59;
    constexpr std::int32_t PlayerPosition    = 70;
    constexpr std::int32_t RemoveEntities    = 75;
    constexpr std::int32_t RotateHead        = 81;
    constexpr std::int32_t SetHeldSlot       = 103;
    constexpr std::int32_t SetPlayerInventory= 106;
    constexpr std::int32_t SetTitleSubtitle  = 110;
    constexpr std::int32_t SetTitleText      = 112;
    constexpr std::int32_t StartConfiguration= 116;
    constexpr std::int32_t TeleportEntity    = 123;
}
namespace PlayServerbound {
    constexpr std::int32_t AcceptTeleportation= 0;
    constexpr std::int32_t ChatCommand        = 6;
    constexpr std::int32_t ChatPacket         = 8;
    constexpr std::int32_t ChunkBatchReceived = 10;
    constexpr std::int32_t ClientTickEnd       = 12;
    constexpr std::int32_t ConfigurationAcknowledged = 15;
    constexpr std::int32_t Interact           = 25;
    constexpr std::int32_t KeepAlive          = 27;
    constexpr std::int32_t MovePlayerPos      = 29;
    constexpr std::int32_t MovePlayerPosRot   = 30;
    constexpr std::int32_t MovePlayerRot      = 31;
    constexpr std::int32_t MovePlayerStatusOnly = 32;
    constexpr std::int32_t PingRequest        = 37;
    constexpr std::int32_t PlayerInput         = 42;
    constexpr std::int32_t PlayerLoaded       = 43;
    constexpr std::int32_t Pong               = 44;
    constexpr std::int32_t SetCarriedItem     = 52;
    constexpr std::int32_t Swing              = 60;
    constexpr std::int32_t UseItemOn          = 63;
    constexpr std::int32_t UseItem            = 64;
}
} // namespace PacketId

// ════════════════════════════════════════════════════════════════════════════
// TcpSocket 实现（lwIP POSIX 兼容层）
// ════════════════════════════════════════════════════════════════════════════

TcpSocket::~TcpSocket() { Close(); }

#if CONFIG_MC_PROXY_ENABLE
void TcpSocket::TrackProxyTransport()
{
    transport_tracked_ = mc_proxy_transport::Track(socket_, next_send_sequence_);
}
#endif

void TcpSocket::Connect(const std::string& host, const std::uint16_t port)
{
    rx_pos_ = 0;
    rx_len_ = 0;
    rx_buf_.resize(kRxBufferSize);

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

    int nodelay = 1;
    setsockopt(socket_, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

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
#if CONFIG_MC_PROXY_ENABLE
        if (transport_tracked_) next_send_sequence_ += static_cast<std::uint32_t>(n);
#endif
    }
}

bool TcpSocket::WaitReadable(const int timeout_us)
{
    if (rx_pos_ < rx_len_) return true;
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(socket_, &readable);
    timeval timeout{timeout_us / 1000000, timeout_us % 1000000};
    const int ready = select(socket_ + 1, &readable, nullptr, nullptr, &timeout);
    if (ready < 0 && errno != EINTR)
        throw std::runtime_error("upstream select failed");
    return ready > 0;
}

bool TcpSocket::ReceiveByte(std::uint8_t& byte, const volatile bool& running)
{
    if (rx_pos_ < rx_len_) {
        byte = rx_buf_[rx_pos_++];
        return true;
    }
    if (rx_buf_.empty()) rx_buf_.resize(kRxBufferSize);
    while (running) {
        const int n = recv(socket_, reinterpret_cast<char*>(rx_buf_.data()),
                           static_cast<int>(rx_buf_.size()), 0);
        if (n > 0) {
            rx_len_ = static_cast<std::size_t>(n);
            rx_pos_ = 1;
            byte = rx_buf_[0];
            return true;
        }
        if (n == 0) throw std::runtime_error("server closed the connection");
        if (IsTimeout()) continue;
        throw std::runtime_error("socket recv failed");
    }
    return false;
}

void TcpSocket::ReceiveExact(Bytes& output, const std::size_t length,
                             const volatile bool& running,
                             void (*on_idle)(void*), void* ctx)
{
    output.resize(length);
    std::size_t received = 0;
    if (rx_pos_ < rx_len_) {
        const std::size_t take = std::min(length, rx_len_ - rx_pos_);
        std::memcpy(output.data(), rx_buf_.data() + rx_pos_, take);
        rx_pos_ += take;
        received = take;
    }
    if (received == length) return;
    if (rx_buf_.empty()) rx_buf_.resize(kRxBufferSize);
    if (on_idle == nullptr) {
        while (received < length && running) {
            const std::size_t rem = length - received;
            if (rem >= rx_buf_.size()) {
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
            const int n = recv(socket_,
                               reinterpret_cast<char*>(rx_buf_.data()),
                               static_cast<int>(rx_buf_.size()), 0);
            if (n > 0) {
                const std::size_t avail = static_cast<std::size_t>(n);
                const std::size_t take = std::min(rem, avail);
                std::memcpy(output.data() + received, rx_buf_.data(), take);
                received += take;
                rx_pos_ = take;
                rx_len_ = avail;
                continue;
            }
            if (n == 0) throw std::runtime_error("server closed the connection");
            if (IsTimeout()) continue;
            throw std::runtime_error("socket recv failed");
        }
    } else {
        std::int64_t idle_since = 0;
        while (received < length && running) {
            const std::size_t rem = length - received;
            int n = 0;
            if (rem >= rx_buf_.size()) {
                const int chunk = static_cast<int>(
                    rem > static_cast<std::size_t>(std::numeric_limits<int>::max())
                        ? std::numeric_limits<int>::max() : rem);
                n = recv(socket_,
                         reinterpret_cast<char*>(output.data() + received),
                         chunk, MSG_DONTWAIT);
                if (n > 0) {
                    received += static_cast<std::size_t>(n);
                    idle_since = 0;
                    continue;
                }
            } else {
                n = recv(socket_,
                         reinterpret_cast<char*>(rx_buf_.data()),
                         static_cast<int>(rx_buf_.size()), MSG_DONTWAIT);
                if (n > 0) {
                    const std::size_t avail = static_cast<std::size_t>(n);
                    const std::size_t take = std::min(rem, avail);
                    std::memcpy(output.data() + received, rx_buf_.data(), take);
                    received += take;
                    rx_pos_ = take;
                    rx_len_ = avail;
                    idle_since = 0;
                    continue;
                }
            }
            if (n == 0) throw std::runtime_error("server closed the connection");
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                throw std::runtime_error("socket recv failed");
            const std::int64_t now = esp_timer_get_time();
            if (idle_since == 0) idle_since = now;
            else if (now - idle_since >= 15000000LL)
                throw std::runtime_error("socket recv timed out mid-frame");
            on_idle(ctx);
            (void)WaitReadable(2000);
        }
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

void TcpSocket::DiscardExact(const std::size_t length, const volatile bool& running)
{
    std::size_t received = 0;
    if (rx_pos_ < rx_len_) {
        const std::size_t take = std::min(length, rx_len_ - rx_pos_);
        rx_pos_ += take;
        received = take;
    }
    char sink[2048];
    while (received < length && running) {
        const std::size_t rem = length - received;
        const int chunk = static_cast<int>(rem > sizeof(sink) ? sizeof(sink) : rem);
        const int n = recv(socket_, sink, chunk, 0);
        if (n > 0) { received += static_cast<std::size_t>(n); continue; }
        if (n == 0) throw std::runtime_error("server closed the connection");
        if (IsTimeout()) continue;
        throw std::runtime_error("socket recv failed");
    }
    if (received != length)
        throw std::runtime_error("receive interrupted before completion");
}

bool TcpSocket::IsTimeout()
{
    return errno == EAGAIN || errno == EWOULDBLOCK;
}

void TcpSocket::Close()
{
    rx_pos_ = 0;
    rx_len_ = 0;
    if (socket_ < 0) return;
#if CONFIG_MC_PROXY_ENABLE
    if (transport_tracked_) {
        mc_proxy_transport::Untrack();
        transport_tracked_ = false;
    }
#endif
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

MinecraftConnection::MinecraftConnection(const bool proxy_enabled, const std::size_t account)
    : proxy_enabled_(proxy_enabled)
{
    send_mutex_ = xSemaphoreCreateRecursiveMutex();
    if (send_mutex_ == nullptr)
        throw std::runtime_error("failed to create send mutex");
#if CONFIG_MC_PROXY_ENABLE
    if (proxy_enabled_) mc_proxy::UpstreamStarted(account);
#else
    (void)account;
#endif
}

MinecraftConnection::~MinecraftConnection()
{
#if CONFIG_MC_PROXY_ENABLE
    if (proxy_enabled_) mc_proxy::UpstreamEnded();
#endif
    if (peek_stream_ != nullptr) {
        auto* zs = static_cast<z_stream*>(peek_stream_);
        inflateEnd(zs);
        delete zs;
    }
    if (send_mutex_ != nullptr)
        vSemaphoreDelete(send_mutex_);
}

bool MinecraftConnection::ReadyForChat() const
{
    return state_ == State::Play && !UnderPlayerControl();
}

bool MinecraftConnection::UnderPlayerControl() const
{
#if CONFIG_MC_PROXY_ENABLE
    return proxy_enabled_ && mc_proxy::ClientControls();
#else
    return false;
#endif
}

void MinecraftConnection::CheckBotControl() const
{
    if (UnderPlayerControl()) throw std::runtime_error("Minecraft client controls this account");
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

std::string MinecraftConnection::GetRankText() const
{
    const MutexGuard guard(send_mutex_);
    return latest_subtitle_.empty() ? latest_title_ : latest_subtitle_;
}

void MinecraftConnection::Connect(const std::string& host, const std::uint16_t port,
                                  const std::string& username,
                                  const std::string& auth_password)
{
    if (username.empty() || username.size() > 16)
        throw std::runtime_error("offline username must be 1-16 bytes");
    auth_password_ = auth_password;
    {
        const MutexGuard guard(send_mutex_);
        latest_title_.clear();
        latest_subtitle_.clear();
    }

    socket_.Connect(host, port);
#if CONFIG_MC_PROXY_ENABLE
    if (proxy_enabled_) socket_.TrackProxyTransport();
#endif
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

void MinecraftConnection::Run(const volatile bool& running,
                              const std::function<void()>& on_join)
{
    bool joined = false;
    while (running) {
#if CONFIG_MC_PROXY_ENABLE
        if (proxy_enabled_) {
            ServiceProxy();
            const int wait_us = mc_proxy::ClientActive() ? 2000 : 25000;
            if (!socket_.WaitReadable(wait_us)) continue;
        }
#endif
        const Bytes packet = ReceivePacket(running);
        if (packet.empty()) break; // running=false 时 ReceiveSocketVarInt 可能返回空

        std::size_t offset = 0;
        const std::int32_t pid = ReadVarInt(packet, offset);

        switch (state_) {
        case State::Login:         HandleLogin(pid, packet, offset);         break;
        case State::Configuration: HandleConfiguration(pid, packet, offset); break;
        case State::Play:
            HandlePlay(pid, packet, offset);
            if (!joined && pid == PacketId::PlayClientbound::Login) {
                joined = true;
                if (on_join) on_join();
            }
            break;
        }
    }
}

#if CONFIG_MC_PROXY_ENABLE
void MinecraftConnection::ServiceProxy()
{
    SendProxyFallbackReplies();
    if (mc_proxy::ReplayRequested()) {
        const MutexGuard guard(send_mutex_);
        if (state_ == State::Play && has_position_)
            mc_proxy::BeginPlay({x_, y_, z_, yaw_, pitch_});
    }
    PumpClientPackets();
}

void MinecraftConnection::PumpClientPackets()
{
    Bytes packet;
    for (int n = 0; n < 32 && mc_proxy::NextClientPacket(packet); ++n) {
        const MutexGuard guard(send_mutex_);
        if (state_ == State::Play && UnderPlayerControl())
            ForwardClientPacket(packet);
    }
}

void MinecraftConnection::PumpClientPacketsThunk(void* ctx)
{
    static_cast<MinecraftConnection*>(ctx)->PumpClientPackets();
}

void MinecraftConnection::SendProxyFallbackReplies()
{
    mc_proxy::PendingReply reply{};
    while (mc_proxy::NextOrphanedReply(reply)) {
        const MutexGuard guard(send_mutex_);
        Bytes payload;
        if (reply.kind == mc_proxy::ReplyKind::Pong) {
            AppendInt32(payload, reply.id);
            SendPacket(PacketId::PlayServerbound::Pong, payload);
        } else {
            AppendVarInt(payload, reply.id);
            SendPacket(PacketId::PlayServerbound::AcceptTeleportation, payload);
            Bytes position;
            AppendDouble(position, x_);
            AppendDouble(position, y_);
            AppendDouble(position, z_);
            AppendFloat(position, yaw_);
            AppendFloat(position, pitch_);
            position.push_back(on_ground_ ? 1 : 0);
            SendPacket(PacketId::PlayServerbound::MovePlayerPosRot, position);
        }
    }
}

void MinecraftConnection::ForwardClientPacket(const Bytes& packet)
{
    using namespace PacketId::PlayServerbound;
    std::size_t offset = 0;
    int id;
    Bytes payload;
    try {
        id = ReadVarInt(packet, offset);
        payload = CopyPayload(packet, offset, packet.size() - offset);
        bool position = id == MovePlayerPos || id == MovePlayerPosRot;
        bool rotation = id == MovePlayerRot || id == MovePlayerPosRot;
        if (id == AcceptTeleportation) {
            std::size_t end = 0;
            const auto teleport = ReadVarInt(payload, end);
            if (end != payload.size() ||
                !mc_proxy::AcceptClientReply(mc_proxy::ReplyKind::Teleport, teleport)) return;
        } else if (id == Pong) {
            if (payload.size() != 4 ||
                !mc_proxy::AcceptClientReply(mc_proxy::ReplyKind::Pong, ReadInt32(payload, 0))) return;
        } else if (position || rotation || id == MovePlayerStatusOnly) {
            if (payload.size() != (position ? 24U : 0U) + (rotation ? 8U : 0U) + 1U) return;
            const double x = position ? ReadDouble(payload, 0) : x_;
            const double y = position ? ReadDouble(payload, 8) : y_;
            const double z = position ? ReadDouble(payload, 16) : z_;
            const float yaw = rotation ? ReadFloat(payload, position ? 24 : 0) : yaw_;
            const float pitch = rotation ? ReadFloat(payload, position ? 28 : 4) : pitch_;
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
                !std::isfinite(yaw) || !std::isfinite(pitch) ||
                std::abs(x) > 3.0e7 || std::abs(y) > 3.0e7 || std::abs(z) > 3.0e7) return;
            if (!mc_proxy::ClientTeleportPending()) {
                x_ = x;
                y_ = y;
                z_ = z;
                yaw_ = yaw;
                pitch_ = pitch;
                on_ground_ = (payload.back() & 1U) != 0;
                if (position) mc_proxy::TrackPosition(x_, z_);
            }
        } else if (id == PlayerInput) {
            if (payload.size() != 1) return;
            last_player_input_flags_ = payload.front();
        } else if (id == SetCarriedItem) {
            if (payload.size() != 2) return;
            const int slot = ReadInt16(payload, 0);
            if (slot < 0 || slot > 8) return;
            held_index_ = static_cast<std::uint8_t>(slot);
        } else if (id == UseItem || id == UseItemOn || id == 40 /* Player Action */) {
            std::size_t sequence_offset = 0;
            (void)ReadVarInt(payload, sequence_offset);
            if (id == UseItemOn) {
                sequence_offset += 8;
                (void)ReadVarInt(payload, sequence_offset);
                sequence_offset += 14;
            } else if (id == 40) {
                sequence_offset += 9;
            }
            const std::int32_t sequence = ReadVarInt(payload, sequence_offset);
            if (sequence >= 0 && sequence < std::numeric_limits<std::int32_t>::max() - 1)
                sequence_ = std::max(sequence_, sequence);
        } else if (id == 7 /* Signed Chat Command */ || id == ChatPacket) {
            std::size_t text_end = 0;
            const int length = ReadVarInt(payload, text_end);
            if (length < 0 || static_cast<std::size_t>(length) > payload.size() - text_end)
                return;
            text_end += length;
            if (id == 7) {
                // The downstream client's signature does not identify the upstream bot.
                payload.resize(text_end);
                id = ChatCommand;
            } else {
                if (payload.size() - text_end < 17) return;
                payload.resize(text_end + 8); // Preserve the client's timestamp.
                AppendInt64(payload, 0);
                payload.insert(payload.end(), 6, 0); // Signature and last-seen fields.
            }
        }
    } catch (const std::exception&) {
        return; // A malformed downstream packet must not terminate the bot session.
    }
    if (id == PingRequest && payload.size() == 8) {
        const auto token = ReadInt64(payload, 0);
        const auto sent_us = esp_timer_get_time();
        SendPacket(id, payload);
        mc_proxy_latency::Sent(token, socket_.NextSendSequence(), sent_us);
        return;
    }
    SendPacket(id, payload);
}
#endif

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

bool MinecraftConnection::ShouldInflatePacket(const std::int32_t pid,
                                              const bool has_chunk_coords,
                                              const std::int32_t cx,
                                              const std::int32_t cz) const
{
    if (state_ == State::Login) return true;
    if (state_ == State::Configuration) {
        using namespace PacketId::ConfigurationClientbound;
        return pid == Disconnect || pid == Finish || pid == KeepAlive ||
               pid == Ping || pid == SelectKnownPacks;
    }
    using namespace PacketId::PlayClientbound;
    if (pid == LevelChunkWithLight) {
        if (UnderPlayerControl() || !has_chunk_coords) return false;
        std::int32_t my_cx = 0, my_cz = 0;
        return CurrentChunk(&my_cx, &my_cz) && cx == my_cx && cz == my_cz;
    }
    switch (pid) {
    case AddEntity:
    case ChunkBatchFinished:
    case ContainerSetContent:
    case ContainerSetSlot:
    case Disconnect:
    case EntityPositionSync:
    case KeepAlive:
    case Login:
    case MoveEntityPos:
    case MoveEntityPosRot:
    case MoveEntityRot:
    case Ping:
    case PlayerPosition:
    case RemoveEntities:
    case RotateHead:
    case SetHeldSlot:
    case SetPlayerInventory:
    case SetTitleSubtitle:
    case SetTitleText:
    case StartConfiguration:
    case TeleportEntity:
        return true;
    default:
        return false;
    }
}

bool MinecraftConnection::PeekCompressedHeader(const Bytes& frame, const std::size_t off,
                                               std::int32_t* pid, bool* has_chunk_coords,
                                               std::int32_t* cx, std::int32_t* cz)
{
    auto* zs = static_cast<z_stream*>(peek_stream_);
    if (zs == nullptr) {
        zs = new (std::nothrow) z_stream{};
        if (zs == nullptr) return false;
        if (inflateInit(zs) != Z_OK) {
            delete zs;
            return false;
        }
        peek_stream_ = zs;
    } else if (inflateReset(zs) != Z_OK) {
        inflateEnd(zs);
        *zs = {};
        if (inflateInit(zs) != Z_OK) {
            delete zs;
            peek_stream_ = nullptr;
            return false;
        }
    }
    std::uint8_t head[16] = {};
    zs->next_in = const_cast<Bytef*>(frame.data() + off);
    zs->avail_in = static_cast<uInt>(frame.size() - off);
    zs->next_out = head;
    zs->avail_out = sizeof(head);
    const int zret = inflate(zs, Z_NO_FLUSH);
    const std::size_t peeked = sizeof(head) - zs->avail_out;
    if ((zret != Z_OK && zret != Z_STREAM_END) || peeked == 0) return false;

    Bytes peek(head, head + peeked);
    std::size_t po = 0;
    try {
        *pid = ReadVarInt(peek, po);
        *has_chunk_coords = false;
        if (*pid == PacketId::PlayClientbound::LevelChunkWithLight && peek.size() - po >= 8) {
            *cx = ReadInt32(peek, po);
            *cz = ReadInt32(peek, po + 4);
            *has_chunk_coords = true;
        }
        return true;
    } catch (...) {
        return false;
    }
}

Bytes MinecraftConnection::ReceivePacket(const volatile bool& running)
{
#if CONFIG_MC_PROXY_ENABLE
    proxy_reply_ = false;
    mc_proxy::ObservedFrame observed{};
    const bool has_observed = proxy_enabled_;
#endif
    const std::int32_t frame_len = ReceiveSocketVarInt(running);
    if (frame_len == 0) return {}; // running=false

    if (frame_len < 0 || frame_len > CONFIG_MC_MAX_FRAME_LENGTH)
        throw std::runtime_error("invalid frame length: " + std::to_string(frame_len));

    // 压缩帧要先整帧落进内存。无 PSRAM 时区块爆发期的超大帧可能超过最大
    // 连续空闲块——此时流式读丢保连接，而不是 bad_alloc 崩掉重连
    if (static_cast<std::size_t>(frame_len) + 16384 >
        heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)) {
        ESP_LOGW(TAG, "[recv] frame %" PRId32 " B exceeds free heap, discarded", frame_len);
#if CONFIG_MC_PROXY_ENABLE
        if (proxy_enabled_) mc_proxy::FrameDropped();
#endif
        socket_.DiscardExact(static_cast<std::size_t>(frame_len), running);
        received_wire_bytes_ += static_cast<std::uint64_t>(frame_len);
        return {0x80, 0x80, 0x01};
    }

    Bytes frame;
#if CONFIG_MC_PROXY_ENABLE
    if (proxy_enabled_ && state_ == State::Play && UnderPlayerControl()) {
        socket_.ReceiveExact(frame, static_cast<std::size_t>(frame_len), running,
                             &MinecraftConnection::PumpClientPacketsThunk, this);
    } else {
        socket_.ReceiveExact(frame, static_cast<std::size_t>(frame_len), running);
    }
#else
    socket_.ReceiveExact(frame, static_cast<std::size_t>(frame_len), running);
#endif
    received_wire_bytes_ += static_cast<std::uint64_t>(frame_len);

#if CONFIG_MC_PROXY_ENABLE
    if (proxy_enabled_) {
        const auto stage = state_ == State::Login ? mc_proxy::Stage::Login :
                           state_ == State::Configuration ? mc_proxy::Stage::Configuration :
                           mc_proxy::Stage::Play;
        observed = mc_proxy::ObserveFrame(stage, compression_threshold_, frame, esp_timer_get_time());
        proxy_reply_ = observed.proxy_reply;
    }
#endif

    // 未启用压缩
    if (compression_threshold_ < 0) return frame;

    // 解析压缩帧头部的 uncompressed_length
    std::size_t off = 0;
    const std::int32_t uncomp_len = ReadVarInt(frame, off);
    if (uncomp_len == 0) // 未压缩（小于阈值的包）
        return Bytes(frame.begin() + static_cast<std::ptrdiff_t>(off), frame.end());

    if (uncomp_len < compression_threshold_ || uncomp_len > CONFIG_MC_MAX_FRAME_LENGTH)
        throw std::runtime_error("bad uncompressed_length: " + std::to_string(uncomp_len));

    std::int32_t peek_pid = -1;
    bool has_chunk_coords = false;
    std::int32_t cx = 0, cz = 0;
    bool header_known = false;
#if CONFIG_MC_PROXY_ENABLE
    if (has_observed && observed.packet_id >= 0) {
        peek_pid = observed.packet_id;
        has_chunk_coords = observed.has_chunk_coords;
        cx = observed.chunk_x;
        cz = observed.chunk_z;
        header_known = true;
    }
#endif
    if (!header_known) {
        header_known = PeekCompressedHeader(frame, off, &peek_pid, &has_chunk_coords, &cx, &cz);
    }
    if (header_known && !ShouldInflatePacket(peek_pid, has_chunk_coords, cx, cz)) {
        return {0x80, 0x80, 0x01}; // 状态机无需处理的压缩大包（如边缘区块/光照），跳过全量解压
    }

    try {
        Bytes packet(static_cast<std::size_t>(uncomp_len));
        uLongf dest_len = static_cast<uLongf>(packet.size());
        const int z = uncompress(packet.data(), &dest_len,
                                 frame.data() + off,
                                 static_cast<uLong>(frame.size() - off));
        if (z != Z_OK || dest_len != packet.size())
            throw std::runtime_error("zlib uncompress failed: " + std::to_string(z));
        if (peek_pid == PacketId::PlayClientbound::LevelChunkWithLight && uncomp_len > 100000)
            ESP_LOGI(TAG, "[chunk] inflated own-chunk packet (%" PRId32 " B)", uncomp_len);
        return packet;
    } catch (const std::bad_alloc&) {
        // 解压缓冲分配失败：丢这一包，别丢整条连接
        ESP_LOGW(TAG, "[recv] no heap for %" PRId32 " B packet, discarded", uncomp_len);
        return {0x80, 0x80, 0x01};
    }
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
    info.push_back(kViewDistance); // view distance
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
    const MutexGuard guard(send_mutex_);
    CheckBotControl();

    std::string cmd = command;
    if (!cmd.empty() && cmd[0] == '/') {
        cmd = cmd.substr(1);
    }
    Bytes payload;
    AppendString(payload, cmd);
    SendPacket(PacketId::PlayServerbound::ChatCommand, payload);

    const size_t separator = cmd.find(' ');
    std::string verb = cmd.substr(0, separator);
    for (char& ch : verb) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    if (verb == "login" || verb == "register") {
        ESP_LOGI(TAG, "[play] sent ChatCommand: /%s [redacted]", verb.c_str());
    } else {
        ESP_LOGI(TAG, "[play] sent ChatCommand: /%s", cmd.c_str());
    }
}

void MinecraftConnection::SendChatMessage(const std::string& message)
{
    const MutexGuard guard(send_mutex_);
    CheckBotControl();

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

void MinecraftConnection::SendMovementTick(const std::uint8_t input_flags,
                                           const bool send_position,
                                           const double dx, const double dy,
                                           const double dz, const bool on_ground,
                                           const float* yaw_deg)
{
    const MutexGuard guard(send_mutex_);
    CheckBotControl();
    if (state_ != State::Play || !has_position_) {
        return;
    }

    // 1.21.2+ 的 Player Input 是 7 位按键 bitset；原版仅在状态变化时发送。
    if (input_flags != last_player_input_flags_) {
        Bytes input{input_flags};
        SendPacket(PacketId::PlayServerbound::PlayerInput, input);
        last_player_input_flags_ = input_flags;
    }

    if (send_position)
        StepMove(dx, dy, dz, on_ground, yaw_deg);

    // 1.21.2+ 每个客户端 tick 必须以此空包收尾。Grim 的 TickTimer 也以它
    // 区分连续的 movement tick。
    SendPacket(PacketId::PlayServerbound::ClientTickEnd);
}

void MinecraftConnection::StepMove(const double dx, const double dy, const double dz,
                                   const bool on_ground, const float* yaw_deg)
{
    const MutexGuard guard(send_mutex_);
    CheckBotControl();
    if (!has_position_) return;

    x_ += dx;
    y_ += dy;
    z_ += dz;
    if (yaw_deg != nullptr) yaw_ = *yaw_deg;
    on_ground_ = on_ground;
#if CONFIG_MC_PROXY_ENABLE
    if (proxy_enabled_) mc_proxy::TrackPosition(x_, z_);
#endif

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
    CheckBotControl();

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
    CheckBotControl();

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
    CheckBotControl();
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

// ── 背包 ─────────────────────────────────────────────────────────────────────

void MinecraftConnection::StoreInvSlot(const std::int32_t slot,
                                       const std::int32_t item_id,
                                       const std::int32_t count)
{
    if (slot < 0 || slot >= static_cast<std::int32_t>(kInventorySize)) return;
    const MutexGuard guard(send_mutex_);
    inventory_[slot].item_id = static_cast<std::int16_t>(item_id);
    inventory_[slot].count   = static_cast<std::uint8_t>(count);
    inventory_[slot].known   = true;
}

/// 背包相关 clientbound 包；返回 true = 已处理。
/// Slot 解析失败被限制在本包内（帧有长度框定），后续由单槽更新自愈
bool MinecraftConnection::HandleInventoryPacket(const std::int32_t pid, const Bytes& pkt,
                                                std::size_t off)
{
    if (pid == PacketId::PlayClientbound::ContainerSetContent) {
        const std::int32_t window_id = ReadVarInt(pkt, off);
        if (window_id != 0) return true;   // 只关心玩家背包
        ReadVarInt(pkt, off);              // state id
        const std::int32_t count = ReadVarInt(pkt, off);

        SlotReader reader(pkt, off);
        std::int32_t parsed = 0;
        for (std::int32_t i = 0; i < count && i < static_cast<std::int32_t>(kInventorySize); ++i) {
            SlotInfo info{};
            bool tail_ok = false;
            if (!reader.ReadSlot(&info, &tail_ok)) break;
            StoreInvSlot(i, info.present ? info.item_id : 0,
                         info.present ? info.count : 0);
            parsed = i + 1;
            if (!tail_ok) break;           // 未知组件：本包到此为止，已解析的保留
        }
        {
            const MutexGuard guard(send_mutex_);
            inventory_synced_ = true;
        }
        ESP_LOGI(TAG, "[play] inventory content: %" PRId32 "/%" PRId32 " slots parsed",
                 parsed, count);
        return true;
    }

    if (pid == PacketId::PlayClientbound::ContainerSetSlot) {
        const std::int32_t window_id = ReadVarInt(pkt, off);
        if (window_id != 0) return true;
        ReadVarInt(pkt, off);              // state id
        const std::int16_t slot = ReadInt16(pkt, off);
        off += 2;
        SlotReader reader(pkt, off);
        SlotInfo info{};
        bool tail_ok = false;
        // 物品在包尾：组件即使跳不过也无妨，id/count 已到手
        if (reader.ReadSlot(&info, &tail_ok))
            StoreInvSlot(slot, info.present ? info.item_id : 0,
                         info.present ? info.count : 0);
        return true;
    }

    if (pid == PacketId::PlayClientbound::SetPlayerInventory) {
        const std::int32_t slot = ReadVarInt(pkt, off);
        SlotReader reader(pkt, off);
        SlotInfo info{};
        bool tail_ok = false;
        if (reader.ReadSlot(&info, &tail_ok))
            StoreInvSlot(slot, info.present ? info.item_id : 0,
                         info.present ? info.count : 0);
        return true;
    }

    if (pid == PacketId::PlayClientbound::SetHeldSlot) {
        const std::int32_t slot = ReadVarInt(pkt, off);
        if (slot >= 0 && slot <= 8) {
            const MutexGuard guard(send_mutex_);
            held_index_ = static_cast<std::uint8_t>(slot);
        }
        return true;
    }

    return false;
}

// ── 区块 ─────────────────────────────────────────────────────────────────────

bool MinecraftConnection::CurrentChunk(std::int32_t* cx, std::int32_t* cz) const
{
    const MutexGuard guard(send_mutex_);
    if (!has_position_) return false;
    *cx = static_cast<std::int32_t>(std::floor(x_ / 16.0));
    *cz = static_cast<std::int32_t>(std::floor(z_ / 16.0));
    return true;
}

namespace {

// 有界游标：解析 sections 缓冲（调色板容器），不抛异常
struct ChunkCursor {
    std::span<const std::uint8_t> b;
    std::size_t  pos;
    bool U8(std::uint8_t* v) { if (pos >= b.size()) return false; *v = b[pos++]; return true; }
    bool VarInt(std::int32_t* v) {
        std::uint32_t r = 0;
        for (unsigned i = 0; i < 5; ++i) {
            std::uint8_t byte = 0;
            if (!U8(&byte)) return false;
            r |= static_cast<std::uint32_t>(byte & 0x7FU) << (7U * i);
            if ((byte & 0x80U) == 0) { *v = static_cast<std::int32_t>(r); return true; }
        }
        return false;
    }
    bool Skip(std::size_t n) { if (b.size() - pos < n) return false; pos += n; return true; }
};

// 1.21.5+：调色板容器的 data 数组无长度前缀，长度按 bpe 推算
inline std::size_t PalettedLongs(const int bpe, const int entries)
{
    const int per_long = 64 / bpe;
    return static_cast<std::size_t>((entries + per_long - 1) / per_long);
}

/// 跳过一个调色板容器；threshold = 间接调色板的 bpe 上限（方块 8，生物群系 3）。
/// want_index >= 0 时顺带取出该索引的值到 *out
bool WalkPaletted(ChunkCursor& c, const int entries, const int indirect_max,
                  const int want_index, std::int32_t* out,
                  std::span<std::uint16_t> slab = {})
{
    std::uint8_t bpe = 0;
    if (!c.U8(&bpe) || bpe > 31) return false;

    if (bpe == 0) {                       // 单值调色板
        std::int32_t value = 0;
        if (!c.VarInt(&value)) return false;
        if (out) *out = value;
        std::ranges::fill(slab, static_cast<std::uint16_t>(value));
        return true;
    }

    std::int32_t palette[256];
    std::int32_t palette_len = -1;        // -1 = 直接编码
    if (bpe <= indirect_max) {            // 间接调色板
        if (!c.VarInt(&palette_len) || palette_len < 0 || palette_len > 256) return false;
        for (std::int32_t i = 0; i < palette_len; ++i)
            if (!c.VarInt(&palette[i])) return false;
    }

    const int per_long = 64 / bpe;
    const std::size_t longs = PalettedLongs(bpe, entries);
    const std::size_t data_start = c.pos;
    if (!c.Skip(longs * 8)) return false;

    if (want_index >= 0) {
        const int end = want_index + (out ? 1 : static_cast<int>(slab.size()));
        const std::uint64_t mask = (1ULL << bpe) - 1;
        for (int index = want_index; index < end;) {
            const auto li = static_cast<std::size_t>(index / per_long);
            std::uint64_t word = 0;
            for (std::uint8_t byte : c.b.subspan(data_start + li * 8, 8))
                word = (word << 8U) | byte;
            word >>= (index % per_long) * bpe;
            const int word_end = std::min(end, (index / per_long + 1) * per_long);
            for (; index < word_end; ++index, word >>= bpe) {
                auto value = static_cast<std::int32_t>(word & mask);
                if (palette_len >= 0) value = value < palette_len ? palette[value] : 0;
                if (out) *out = value;
                else slab[index - want_index] = static_cast<std::uint16_t>(value);
            }
        }
    }
    return true;
}

/// 走一个 section（方块计数 + 方块容器 + 生物群系容器）。
/// want_block >= 0：取出该方块索引的状态 ID
bool WalkSection(ChunkCursor& c, const int want_block, std::int32_t* out,
                 std::span<std::uint16_t> slab = {})
{
    if (!c.Skip(2)) return false;                       // block count (short)
    if (!WalkPaletted(c, 4096, 8, want_block, out, slab)) return false; // 方块
    return WalkPaletted(c, 64, 3, -1, nullptr);         // 生物群系（仅跳过）
}

std::span<const std::uint8_t> ChunkSections(std::span<const std::uint8_t> payload)
{
    ChunkCursor cursor{payload, 0};
    std::int32_t count = 0;
    if (!cursor.Skip(8) || !cursor.VarInt(&count) || count < 0) return {};
    for (int i = 0; i < count; ++i) {
        std::int32_t type = 0, longs = 0;
        if (!cursor.VarInt(&type) || !cursor.VarInt(&longs) || longs < 0 ||
            static_cast<std::size_t>(longs) > (payload.size() - cursor.pos) / 8)
            return {};
        cursor.Skip(static_cast<std::size_t>(longs) * 8);
    }
    std::int32_t size = 0;
    if (!cursor.VarInt(&size) || size <= 0 ||
        static_cast<std::size_t>(size) > payload.size() - cursor.pos)
        return {};
    return payload.subspan(cursor.pos, size);
}

int CountSections(std::span<const std::uint8_t> data)
{
    ChunkCursor cursor{data, 0};
    int sections = 0;
    while (cursor.pos < data.size()) {
        if (!WalkSection(cursor, -1, nullptr)) return 0;
        ++sections;
    }
    return sections;
}

int ChunkBaseY(int sections)
{
    return sections == 24 ? -64 : 0;
}

} // namespace

bool DecodeChunkSlab(std::span<const std::uint8_t> payload, int& y0,
                     std::span<std::uint16_t> states)
{
    const auto data = ChunkSections(payload);
    const int sections = CountSections(data);
    if (states.empty() || states.size() % 256 || states.size() / 256 > sections * 16U)
        return false;
    const int count = static_cast<int>(states.size() / 256);
    const int base = ChunkBaseY(sections);
    y0 = std::clamp(y0, base, base + sections * 16 - count);
    const int first = y0 - base, end = first + count;
    ChunkCursor cursor{data, 0};
    for (int row = 0; row < end; row += 16) {
        const int lo = std::max(row, first), hi = std::min(row + 16, end);
        if (lo >= hi) {
            if (!WalkSection(cursor, -1, nullptr)) return false;
        } else if (!WalkSection(cursor, (lo - row) * 256, nullptr,
                                states.subspan((lo - first) * 256, (hi - lo) * 256))) {
            return false;
        }
    }
    return true;
}

void MinecraftConnection::ParseChunkPacket(const Bytes& pkt, std::size_t off)
{
    const std::int32_t cx = ReadInt32(pkt, off);
    const std::int32_t cz = ReadInt32(pkt, off + 4);

    std::int32_t my_cx = 0, my_cz = 0;
    if (!CurrentChunk(&my_cx, &my_cz) || cx != my_cx || cz != my_cz)
        return;   // 只缓存自己脚下的区块

    const auto data = ChunkSections(std::span(pkt).subspan(off));
    const int sections = CountSections(data);
    if (sections == 0) return;
    Bytes saved(data.begin(), data.end());

    {
        const MutexGuard guard(send_mutex_);
        chunk_.known    = true;
        chunk_.cx       = cx;
        chunk_.cz       = cz;
        chunk_.sections = sections;
        chunk_.data     = std::move(saved);
    }
    ESP_LOGI(TAG, "[chunk] cached own chunk (%" PRId32 ", %" PRId32 "): %" PRId32
             " sections, %zu B", cx, cz, static_cast<std::int32_t>(sections), data.size());
}

MinecraftConnection::ChunkStatus MinecraftConnection::GetChunkStatus() const
{
    const MutexGuard guard(send_mutex_);
    ChunkStatus st{};
    st.cached = chunk_.known;
    if (!chunk_.known) return st;
    st.cx         = chunk_.cx;
    st.cz         = chunk_.cz;
    st.sections   = chunk_.sections;
    st.base_y     = ChunkBaseY(chunk_.sections);
    st.data_bytes = chunk_.data.size();
    if (has_position_) {
        const std::int32_t mx = static_cast<std::int32_t>(std::floor(x_ / 16.0));
        const std::int32_t mz = static_cast<std::int32_t>(std::floor(z_ / 16.0));
        st.current = (mx == chunk_.cx && mz == chunk_.cz);
    }
    return st;
}

int MinecraftConnection::GetColumnStates(std::uint16_t* out, const int max,
                                         std::int32_t* base_y) const
{
    const MutexGuard guard(send_mutex_);
    if (!chunk_.known || !has_position_) return 0;

    const std::int32_t mx = static_cast<std::int32_t>(std::floor(x_));
    const std::int32_t mz = static_cast<std::int32_t>(std::floor(z_));
    if (static_cast<std::int32_t>(std::floor(x_ / 16.0)) != chunk_.cx ||
        static_cast<std::int32_t>(std::floor(z_ / 16.0)) != chunk_.cz)
        return 0;   // 已走出缓存区块

    const int lx = mx & 15;
    const int lz = mz & 15;
    *base_y = ChunkBaseY(chunk_.sections);

    int written = 0;
    ChunkCursor cursor{chunk_.data, 0};
    for (std::int32_t s = 0; s < chunk_.sections; ++s) {
        // 同一 section 内 16 层：每层重走一次代价太高，改为记住 section 起点
        const std::size_t section_start = cursor.pos;
        for (int ly = 0; ly < 16 && written < max; ++ly) {
            ChunkCursor c2{chunk_.data, section_start};
            std::int32_t state = 0;
            if (!WalkSection(c2, (ly * 16 + lz) * 16 + lx, &state)) return written;
            out[written++] = static_cast<std::uint16_t>(state);
        }
        if (!WalkSection(cursor, -1, nullptr)) break;   // 推进到下一 section
    }
    return written;
}

bool MinecraftConnection::GetSlabLayer(const std::int32_t world_y, std::uint16_t* out) const
{
    const MutexGuard guard(send_mutex_);
    if (!chunk_.known || !has_position_) return false;
    if (static_cast<std::int32_t>(std::floor(x_ / 16.0)) != chunk_.cx ||
        static_cast<std::int32_t>(std::floor(z_ / 16.0)) != chunk_.cz)
        return false;

    const std::int32_t base = ChunkBaseY(chunk_.sections);
    const std::int32_t iy   = world_y - base;
    if (iy < 0 || iy >= chunk_.sections * 16) return false;
    const std::int32_t s  = iy / 16;
    const int          ly = iy % 16;

    // 定位第 s 个 section 起点（跳过全为指针步进，开销极小）
    ChunkCursor cursor{chunk_.data, 0};
    for (std::int32_t i = 0; i < s; ++i)
        if (!WalkSection(cursor, -1, nullptr)) return false;
    return WalkSection(cursor, ly * 256, nullptr, {out, 256});
}

void MinecraftConnection::GetInventory(InventoryView* out) const
{
    const MutexGuard guard(send_mutex_);
    out->synced = inventory_synced_;
    out->held   = held_index_;
    std::memcpy(out->slots, inventory_, sizeof(inventory_));
}

void MinecraftConnection::SendHoldSlot(const std::uint8_t slot)
{
    if (slot > 8) return;
    const MutexGuard guard(send_mutex_);
    CheckBotControl();
    Bytes payload;
    AppendInt16(payload, slot);
    SendPacket(PacketId::PlayServerbound::SetCarriedItem, payload);
    held_index_ = slot;   // 客户端主动切换不会收到回显，乐观更新
    ESP_LOGI(TAG, "[play] held slot -> %u", static_cast<unsigned>(slot));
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
    if (HandleInventoryPacket(pid, pkt, off)) return;

    if (pid == PacketId::PlayClientbound::KeepAlive) {
        const std::int64_t id = ReadInt64(pkt, off);
        const Bytes payload = CopyPayload(pkt, off, 8);
        SendPacket(PacketId::PlayServerbound::KeepAlive, payload);
        ++keepalive_count_;
        ESP_LOGI(TAG, "[play] KeepAlive %" PRId64 " replied; rcvd %" PRIu64 " KiB; pings %" PRIu64,
                 id, received_wire_bytes_ / std::uint64_t{1024}, ping_count_);
        return;
    }
    if (pid == PacketId::PlayClientbound::Ping) {
        ++ping_count_;
#if CONFIG_MC_PROXY_ENABLE
        if (proxy_reply_) return;
        if (proxy_enabled_) SendProxyFallbackReplies();
#endif
        const Bytes payload = CopyPayload(pkt, off, 4);
        SendPacket(PacketId::PlayServerbound::Pong, payload);
        return;
    }
    if (pid == PacketId::PlayClientbound::SetTitleText ||
        pid == PacketId::PlayClientbound::SetTitleSubtitle) {
        std::string text;
        if (ParseTextComponent(pkt, off, &text) && !text.empty()) {
            {
                const MutexGuard guard(send_mutex_);
                if (pid == PacketId::PlayClientbound::SetTitleSubtitle)
                    latest_subtitle_ = text;
                else
                    latest_title_ = text;
            }
            ESP_LOGI(TAG, "[play] rank %s: %s",
                     pid == PacketId::PlayClientbound::SetTitleSubtitle
                         ? "subtitle" : "title",
                     text.c_str());
        }
        return;
    }
    if (pid == PacketId::PlayClientbound::PlayerPosition) {
        const std::int32_t tp_id = ReadVarInt(pkt, off);

        // 774 格式：teleport_id 之后是 位置 3×double、速度 3×double、
        // yaw/pitch 2×float、相对标志 int32，共 60 字节。
        // 这是自身坐标的唯一权威来源（区块被丢弃，无世界模型），
        // 也承担走进墙里之后的服务器纠偏
        if (pkt.size() - off != 60) {
            ESP_LOGW(TAG,
                     "[play] malformed PlayerPosition payload: %u bytes",
                     static_cast<unsigned>(pkt.size() - off));
            return;
        }
        const double px        = ReadDouble(pkt, off);
        const double py        = ReadDouble(pkt, off + 8);
        const double pz        = ReadDouble(pkt, off + 16);
        const float  pyaw      = ReadFloat(pkt, off + 48);
        const float  ppitch    = ReadFloat(pkt, off + 52);
        const std::int32_t rel = ReadInt32(pkt, off + 56);

        {
            const MutexGuard guard(send_mutex_);
            x_     = (rel & 0x01) ? x_ + px : px;
            y_     = (rel & 0x02) ? y_ + py : py;
            z_     = (rel & 0x04) ? z_ + pz : pz;
            yaw_   = (rel & 0x08) ? yaw_ + pyaw : pyaw;
            pitch_ = (rel & 0x10) ? pitch_ + ppitch : ppitch;
            has_position_ = true;
#if CONFIG_MC_PROXY_ENABLE
            if (proxy_enabled_) mc_proxy::TrackPosition(x_, z_);
#endif
        }

#if CONFIG_MC_PROXY_ENABLE
        if (proxy_reply_) return;
#endif
        // Bot 控制阶段的原版顺序：先以 PosRot 回报落点，再 Accept。
        if (has_position_) {
            const MutexGuard guard(send_mutex_);
            Bytes confirm;
            AppendDouble(confirm, x_);
            AppendDouble(confirm, y_);
            AppendDouble(confirm, z_);
            AppendFloat(confirm, yaw_);
            AppendFloat(confirm, pitch_);
            // 本项目只支持平地：初始传送落点即站在完整方块顶面。若这里报告
            // airborne，随后空闲 tick 又没有位置包，Grim 会把首次步行按空中
            // 加速度（0.0196）预测，而客户端实际发送地面首步（0.098）。
            confirm.push_back(on_ground_ ? 0x01 : 0x00);
            if (!UnderPlayerControl())
                SendPacket(PacketId::PlayServerbound::MovePlayerPosRot, confirm);

            Bytes resp;
            AppendVarInt(resp, tp_id);
            SendPacket(PacketId::PlayServerbound::AcceptTeleportation, resp);
            ESP_LOGI(TAG, "[play] teleport %" PRId32 " confirmed at (%.1f, %.1f, %.1f)",
                     tp_id, x_, y_, z_);
        } else {
            Bytes resp;
            AppendVarInt(resp, tp_id);
            SendPacket(PacketId::PlayServerbound::AcceptTeleportation, resp);
            ESP_LOGI(TAG, "[play] teleport %" PRId32 " confirmed", tp_id);
        }
        return;
    }
    if (pid == PacketId::PlayClientbound::Login) {
        SendPacket(PacketId::PlayServerbound::PlayerLoaded);
        ESP_LOGI(TAG, "[play] Join Game received; Player Loaded sent");
        if (!auth_password_.empty())
            SendChatCommand("login " + auth_password_);
        SendChatMessage("1");
        return;
    }

    if (pid == PacketId::PlayClientbound::LevelChunkWithLight) {
        ParseChunkPacket(pkt, off);
        return;
    }
    if (pid == PacketId::PlayClientbound::ChunkBatchStart) return;
    if (pid == PacketId::PlayClientbound::ChunkBatchFinished) {
        Bytes resp;
#if CONFIG_MC_PROXY_ENABLE
        const float rate = UnderPlayerControl() ? mc_proxy::DesiredChunksPerTick() : 1.0F;
#else
        constexpr float rate = 1.0F;
#endif
        AppendFloat(resp, rate);
        SendPacket(PacketId::PlayServerbound::ChunkBatchReceived, resp);
        if (!UnderPlayerControl())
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
