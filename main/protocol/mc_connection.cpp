// mc_connection.cpp ── Minecraft Java 1.21.11 会话状态机实现

#include "protocol/mc_connection.hpp"

#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "protocol/slot_reader.hpp"
#include "protocol/text_component.hpp"

static const char* TAG = "mc_proto";

namespace mc {

namespace {
struct MutexGuard {
    explicit MutexGuard(SemaphoreHandle_t mutex) : mutex_(mutex)
    {
        xSemaphoreTakeRecursive(mutex_, portMAX_DELAY);
    }
    ~MutexGuard() { xSemaphoreGiveRecursive(mutex_); }
    MutexGuard(const MutexGuard&) = delete;
    MutexGuard& operator=(const MutexGuard&) = delete;
    SemaphoreHandle_t mutex_;
};
} // namespace

MinecraftConnection::MinecraftConnection(IUpstreamBridge* bridge,
                                         const std::size_t account)
    : bridge_(bridge)
{
    send_mutex_ = xSemaphoreCreateRecursiveMutex();
    if (send_mutex_ == nullptr)
        throw std::runtime_error("failed to create send mutex");
    if (bridge_ != nullptr)
        bridge_->OnSessionStart(account);
}

MinecraftConnection::~MinecraftConnection()
{
    if (bridge_ != nullptr)
        bridge_->OnSessionEnd();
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
    return bridge_ != nullptr && bridge_->PlayerControls();
}

void MinecraftConnection::CheckBotControl() const
{
    if (UnderPlayerControl())
        throw std::runtime_error("Minecraft client controls this account");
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
    if (bridge_ != nullptr) {
        std::uint32_t initial_seq = 0;
        void (*on_close)() = nullptr;
        if (bridge_->TrackSocket(socket_.Fd(), initial_seq, &on_close))
            socket_.EnableSendSequenceTracking(initial_seq, on_close);
    }
    ESP_LOGI(TAG, "[network] connected to %s:%" PRIu16, host.c_str(), port);

    // Handshake
    Bytes hs;
    AppendVarInt(hs, kProtocolVersion);
    AppendString(hs, host);
    AppendInt16(hs, port);
    AppendVarInt(hs, 2); // next state: login
    SendPacket(PacketId::HandshakeServerbound::Intention, hs);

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
        if (bridge_ != nullptr) {
            ServiceBridge();
            const int wait_us = bridge_->ClientActive() ? 2000 : 25000;
            if (!socket_.WaitReadable(wait_us)) continue;
        }

        const Bytes packet = ReceivePacket(running);
        if (packet.empty()) break;

        std::size_t offset = 0;
        const std::int32_t pid = ReadVarInt(packet, offset);

        switch (state_) {
        case State::Login:
            HandleLogin(pid, packet, offset);
            break;
        case State::Configuration:
            HandleConfiguration(pid, packet, offset);
            break;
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

void MinecraftConnection::ServiceBridge()
{
    if (bridge_ == nullptr) return;
    SendBridgeFallbackReplies();
    if (bridge_->ReplayRequested()) {
        const MutexGuard guard(send_mutex_);
        if (state_ == State::Play && has_position_)
            bridge_->BeginPlay({x_, y_, z_, yaw_, pitch_});
    }
    PumpClientPackets();
}

void MinecraftConnection::PumpClientPackets()
{
    if (bridge_ == nullptr) return;
    Bytes packet;
    for (int n = 0; n < 32 && bridge_->NextClientPacket(packet); ++n) {
        const MutexGuard guard(send_mutex_);
        if (state_ == State::Play && UnderPlayerControl())
            ForwardClientPacket(packet);
    }
}

void MinecraftConnection::PumpClientPacketsThunk(void* ctx)
{
    static_cast<MinecraftConnection*>(ctx)->PumpClientPackets();
}

void MinecraftConnection::SendBridgeFallbackReplies()
{
    if (bridge_ == nullptr) return;
    UpstreamPendingReply reply{};
    while (bridge_->NextOrphanedReply(reply)) {
        const MutexGuard guard(send_mutex_);
        Bytes payload;
        if (reply.kind == UpstreamReplyKind::Pong) {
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
        const bool position = id == MovePlayerPos || id == MovePlayerPosRot;
        const bool rotation = id == MovePlayerRot || id == MovePlayerPosRot;
        if (id == AcceptTeleportation) {
            std::size_t end = 0;
            const auto teleport = ReadVarInt(payload, end);
            if (end != payload.size() ||
                !bridge_->AcceptClientReply(UpstreamReplyKind::Teleport, teleport))
                return;
        } else if (id == Pong) {
            if (payload.size() != 4 ||
                !bridge_->AcceptClientReply(UpstreamReplyKind::Pong, ReadInt32(payload, 0)))
                return;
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
            if (!bridge_->ClientTeleportPending()) {
                x_ = x;
                y_ = y;
                z_ = z;
                yaw_ = yaw;
                pitch_ = pitch;
                on_ground_ = (payload.back() & 1U) != 0;
                if (position) bridge_->TrackPosition(x_, z_);
            }
        } else if (id == PlayerInput) {
            if (payload.size() != 1) return;
            last_player_input_flags_ = payload.front();
        } else if (id == SetCarriedItem) {
            if (payload.size() != 2) return;
            const int slot = ReadInt16(payload, 0);
            if (slot < 0 || slot > 8) return;
            held_index_ = static_cast<std::uint8_t>(slot);
        } else if (id == UseItem || id == UseItemOn || id == PlayerAction) {
            std::size_t sequence_offset = 0;
            (void)ReadVarInt(payload, sequence_offset);
            if (id == UseItemOn) {
                sequence_offset += 8;
                (void)ReadVarInt(payload, sequence_offset);
                sequence_offset += 14;
            } else if (id == PlayerAction) {
                sequence_offset += 9;
            }
            const std::int32_t sequence = ReadVarInt(payload, sequence_offset);
            if (sequence >= 0 && sequence < std::numeric_limits<std::int32_t>::max() - 1)
                sequence_ = std::max(sequence_, sequence);
        } else if (id == ChatCommandSigned || id == ChatPacket) {
            std::size_t text_end = 0;
            const int length = ReadVarInt(payload, text_end);
            if (length < 0 || static_cast<std::size_t>(length) > payload.size() - text_end)
                return;
            text_end += static_cast<std::size_t>(length);
            if (id == ChatCommandSigned) {
                payload.resize(text_end);
                id = ChatCommand;
            } else {
                if (payload.size() - text_end < 17) return;
                payload.resize(text_end + 8); // Preserve client timestamp.
                AppendInt64(payload, 0);
                payload.insert(payload.end(), 6, 0); // Unsigned signature & last-seen fields.
            }
        }
    } catch (const std::exception&) {
        return;
    }
    if (id == PingRequest && payload.size() == 8) {
        const auto token = ReadInt64(payload, 0);
        const auto sent_us = esp_timer_get_time();
        SendPacket(id, payload);
        bridge_->OnPingSent(token, socket_.NextSendSequence(), sent_us);
        return;
    }
    SendPacket(id, payload);
}

std::int32_t MinecraftConnection::ReceiveSocketVarInt(const volatile bool& running)
{
    std::uint32_t result = 0;
    for (unsigned int i = 0; i < 5; ++i) {
        std::uint8_t byte = 0;
        if (!socket_.ReceiveByte(byte, running))
            return 0;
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

    std::span<const std::uint8_t> peek(head, peeked);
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
    proxy_reply_ = false;
    UpstreamObservedFrame observed{};

    const std::int32_t frame_len = ReceiveSocketVarInt(running);
    if (frame_len == 0) return {};

    if (frame_len < 0 || frame_len > CONFIG_MC_MAX_FRAME_LENGTH)
        throw std::runtime_error("invalid frame length: " + std::to_string(frame_len));

    if (static_cast<std::size_t>(frame_len) + 16384 >
        heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)) {
        ESP_LOGW(TAG, "[recv] frame %" PRId32 " B exceeds free heap, discarded", frame_len);
        if (bridge_ != nullptr) bridge_->OnFrameDropped();
        socket_.DiscardExact(static_cast<std::size_t>(frame_len), running);
        received_wire_bytes_ += static_cast<std::uint64_t>(frame_len);
        return {0x80, 0x80, 0x01};
    }

    Bytes frame;
    if (bridge_ != nullptr && state_ == State::Play && UnderPlayerControl()) {
        socket_.ReceiveExact(frame, static_cast<std::size_t>(frame_len), running,
                             &MinecraftConnection::PumpClientPacketsThunk, this);
    } else {
        socket_.ReceiveExact(frame, static_cast<std::size_t>(frame_len), running);
    }
    received_wire_bytes_ += static_cast<std::uint64_t>(frame_len);

    if (bridge_ != nullptr) {
        const auto stage = state_ == State::Login ? UpstreamStage::Login :
                           state_ == State::Configuration ? UpstreamStage::Configuration :
                           UpstreamStage::Play;
        observed = bridge_->ObserveFrame(stage, compression_threshold_, frame,
                                         esp_timer_get_time());
        proxy_reply_ = observed.proxy_reply;
    }

    if (compression_threshold_ < 0) return frame;

    std::size_t off = 0;
    const std::int32_t uncomp_len = ReadVarInt(frame, off);
    if (uncomp_len == 0)
        return Bytes(frame.begin() + static_cast<std::ptrdiff_t>(off), frame.end());

    if (uncomp_len < compression_threshold_ || uncomp_len > CONFIG_MC_MAX_FRAME_LENGTH)
        throw std::runtime_error("bad uncompressed_length: " + std::to_string(uncomp_len));

    std::int32_t peek_pid = -1;
    bool has_chunk_coords = false;
    std::int32_t cx = 0, cz = 0;
    bool header_known = false;
    if (bridge_ != nullptr && observed.packet_id >= 0) {
        peek_pid = observed.packet_id;
        has_chunk_coords = observed.has_chunk_coords;
        cx = observed.chunk_x;
        cz = observed.chunk_z;
        header_known = true;
    } else {
        header_known = PeekCompressedHeader(frame, off, &peek_pid,
                                            &has_chunk_coords, &cx, &cz);
    }
    if (header_known && !ShouldInflatePacket(peek_pid, has_chunk_coords, cx, cz))
        return {0x80, 0x80, 0x01};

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
        ESP_LOGW(TAG, "[recv] no heap for %" PRId32 " B packet, discarded", uncomp_len);
        return {0x80, 0x80, 0x01};
    }
}

void MinecraftConnection::SendPacket(const std::int32_t pid, const Bytes& payload)
{
    const MutexGuard guard(send_mutex_);

    Bytes packet;
    AppendVarInt(packet, pid);
    packet.insert(packet.end(), payload.begin(), payload.end());

    Bytes frame;
    if (compression_threshold_ < 0) {
        frame = std::move(packet);
    } else if (packet.size() < static_cast<std::size_t>(compression_threshold_)) {
        AppendVarInt(frame, 0);
        frame.insert(frame.end(), packet.begin(), packet.end());
    } else {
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
    Bytes brand;
    AppendString(brand, "minecraft:brand");
    AppendString(brand, "esp32-afk");
    SendPacket(PacketId::ConfigurationServerbound::CustomPayload, brand);

    Bytes info;
    AppendString(info, "en_US");
    info.push_back(static_cast<std::uint8_t>(kViewDistance));
    AppendVarInt(info, 0); // chat mode: disabled
    info.push_back(1);     // chat colours
    info.push_back(0);     // displayed skin parts: none
    AppendVarInt(info, 1); // main hand: right
    info.push_back(0);     // text filtering: disabled
    info.push_back(0);     // allow listing: no
    AppendVarInt(info, 2); // particle status: minimal
    SendPacket(PacketId::ConfigurationServerbound::ClientInformation, info);
}

void MinecraftConnection::SendChatCommand(const std::string& command)
{
    const MutexGuard guard(send_mutex_);
    CheckBotControl();

    std::string cmd = command;
    if (!cmd.empty() && cmd[0] == '/')
        cmd = cmd.substr(1);

    Bytes payload;
    AppendString(payload, cmd);
    SendPacket(PacketId::PlayServerbound::ChatCommand, payload);

    const size_t separator = cmd.find(' ');
    std::string verb = cmd.substr(0, separator);
    for (char& ch : verb)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (verb == "login" || verb == "register")
        ESP_LOGI(TAG, "[play] sent ChatCommand: /%s [redacted]", verb.c_str());
    else
        ESP_LOGI(TAG, "[play] sent ChatCommand: /%s", cmd.c_str());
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
    payload.push_back(0x00);               // Acknowledged bitset (3 bytes)
    payload.push_back(0x00);
    payload.push_back(0x00);
    payload.push_back(0x00);               // Checksum (1.21.4+)
    SendPacket(PacketId::PlayServerbound::ChatPacket, payload);
    ESP_LOGI(TAG, "[play] sent ChatMessage: %s", message.c_str());
}

void MinecraftConnection::SendMovementTick(const std::uint8_t input_flags,
                                           const bool send_position,
                                           const double dx, const double dy,
                                           const double dz, const bool on_ground,
                                           const float* yaw_deg)
{
    const MutexGuard guard(send_mutex_);
    CheckBotControl();
    if (state_ != State::Play || !has_position_) return;

    if (input_flags != last_player_input_flags_) {
        Bytes input{input_flags};
        SendPacket(PacketId::PlayServerbound::PlayerInput, input);
        last_player_input_flags_ = input_flags;
    }

    if (send_position)
        StepMove(dx, dy, dz, on_ground, yaw_deg);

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
    if (bridge_ != nullptr) bridge_->TrackPosition(x_, z_);

    Bytes payload;
    AppendDouble(payload, x_);
    AppendDouble(payload, y_);
    AppendDouble(payload, z_);
    if (yaw_deg != nullptr) {
        AppendFloat(payload, yaw_);
        AppendFloat(payload, pitch_);
    }
    payload.push_back(on_ground ? 0x01 : 0x00);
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
    AppendVarInt(payload, 0);
    AppendVarInt(payload, ++sequence_);
    AppendFloat(payload, yaw_);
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
    AppendVarInt(payload, 0);
    AppendInt64(payload, EncodeBlockPos(bx, by, bz));
    AppendVarInt(payload, face);
    AppendFloat(payload, 0.5F);
    AppendFloat(payload, 0.5F);
    AppendFloat(payload, 0.5F);
    payload.push_back(0x00);
    payload.push_back(0x00);
    AppendVarInt(payload, ++sequence_);
    SendPacket(PacketId::PlayServerbound::UseItemOn, payload);

    Bytes swing;
    AppendVarInt(swing, 0);
    SendPacket(PacketId::PlayServerbound::Swing, swing);
    ESP_LOGI(TAG, "[play] sent UseItemOn (%" PRId32 ", %" PRId32 ", %" PRId32 ") face=%" PRId32,
             bx, by, bz, face);
}

MinecraftConnection::AttackOutcome MinecraftConnection::AttackNearest()
{
    const MutexGuard guard(send_mutex_);
    CheckBotControl();
    if (!has_position_) return {};

    const auto outcome = entities_.FindNearestLiving(x_, y_, z_);
    if (!outcome.found) return outcome;

    Bytes payload;
    AppendVarInt(payload, outcome.entity_id);
    AppendVarInt(payload, 1); // type = attack
    payload.push_back(0x00);  // sneaking = false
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

bool MinecraftConnection::HandleInventoryPacket(const std::int32_t pid, const Bytes& pkt,
                                                std::size_t off)
{
    using namespace PacketId::PlayClientbound;
    if (pid == ContainerSetContent) {
        const std::int32_t window_id = ReadVarInt(pkt, off);
        if (window_id != 0) return true;
        (void)ReadVarInt(pkt, off); // state id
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
            if (!tail_ok) break;
        }
        {
            const MutexGuard guard(send_mutex_);
            inventory_synced_ = true;
        }
        ESP_LOGI(TAG, "[play] inventory content: %" PRId32 "/%" PRId32 " slots parsed",
                 parsed, count);
        return true;
    }

    if (pid == ContainerSetSlot) {
        const std::int32_t window_id = ReadVarInt(pkt, off);
        if (window_id != 0) return true;
        (void)ReadVarInt(pkt, off); // state id
        const std::int16_t slot = ReadInt16(pkt, off);
        off += 2;
        SlotReader reader(pkt, off);
        SlotInfo info{};
        bool tail_ok = false;
        if (reader.ReadSlot(&info, &tail_ok))
            StoreInvSlot(slot, info.present ? info.item_id : 0,
                         info.present ? info.count : 0);
        return true;
    }

    if (pid == SetPlayerInventory) {
        const std::int32_t slot = ReadVarInt(pkt, off);
        SlotReader reader(pkt, off);
        SlotInfo info{};
        bool tail_ok = false;
        if (reader.ReadSlot(&info, &tail_ok))
            StoreInvSlot(slot, info.present ? info.item_id : 0,
                         info.present ? info.count : 0);
        return true;
    }

    if (pid == SetHeldSlot) {
        const std::int32_t slot = ReadVarInt(pkt, off);
        if (slot >= 0 && slot <= 8) {
            const MutexGuard guard(send_mutex_);
            held_index_ = static_cast<std::uint8_t>(slot);
        }
        return true;
    }

    return false;
}

bool MinecraftConnection::CurrentChunk(std::int32_t* cx, std::int32_t* cz) const
{
    const MutexGuard guard(send_mutex_);
    if (!has_position_) return false;
    *cx = static_cast<std::int32_t>(std::floor(x_ / 16.0));
    *cz = static_cast<std::int32_t>(std::floor(z_ / 16.0));
    return true;
}

void MinecraftConnection::ParseChunkPacket(const Bytes& pkt, const std::size_t off)
{
    std::int32_t my_cx = 0, my_cz = 0;
    if (!CurrentChunk(&my_cx, &my_cz)) return;

    bool stored = false;
    std::int32_t sections = 0;
    std::size_t bytes = 0;
    {
        const MutexGuard guard(send_mutex_);
        stored = chunk_.StoreIfCurrent(std::span(pkt).subspan(off), my_cx, my_cz);
        if (stored) {
            sections = chunk_.sections();
            bytes = chunk_.data_bytes();
        }
    }
    if (stored) {
        ESP_LOGI(TAG, "[chunk] cached own chunk (%" PRId32 ", %" PRId32 "): %" PRId32
                 " sections, %zu B", my_cx, my_cz, sections, bytes);
    }
}

MinecraftConnection::ChunkStatus MinecraftConnection::GetChunkStatus() const
{
    const MutexGuard guard(send_mutex_);
    return chunk_.GetStatus(has_position_, x_, z_);
}

int MinecraftConnection::GetColumnStates(std::uint16_t* out, const int max,
                                         std::int32_t* base_y) const
{
    const MutexGuard guard(send_mutex_);
    return chunk_.GetColumnStates(has_position_, x_, z_, out, max, base_y);
}

bool MinecraftConnection::GetSlabLayer(const std::int32_t world_y,
                                       std::uint16_t* out256) const
{
    const MutexGuard guard(send_mutex_);
    return chunk_.GetSlabLayer(has_position_, x_, z_, world_y, out256);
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
    held_index_ = slot;
    ESP_LOGI(TAG, "[play] held slot -> %u", static_cast<unsigned>(slot));
}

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
    if (EntityTracker::IsEntityPacket(pid)) {
        const MutexGuard guard(send_mutex_);
        entities_.HandlePacket(pid, pkt, off);
        return;
    }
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
        if (proxy_reply_) return;
        if (bridge_ != nullptr) SendBridgeFallbackReplies();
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
        if (pkt.size() - off != 60) {
            ESP_LOGW(TAG, "[play] malformed PlayerPosition payload: %u bytes",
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
            if (bridge_ != nullptr) bridge_->TrackPosition(x_, z_);
        }

        if (proxy_reply_) return;

        if (has_position_) {
            const MutexGuard guard(send_mutex_);
            Bytes confirm;
            AppendDouble(confirm, x_);
            AppendDouble(confirm, y_);
            AppendDouble(confirm, z_);
            AppendFloat(confirm, yaw_);
            AppendFloat(confirm, pitch_);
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
        const float rate = (bridge_ != nullptr && UnderPlayerControl())
                               ? bridge_->DesiredChunksPerTick()
                               : 1.0F;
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
