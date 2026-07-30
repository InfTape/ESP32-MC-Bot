#include "takeover_proxy.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zlib.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mc_protocol.hpp"
#include "sdkconfig.h"

static const char* TAG = "takeover";

namespace takeover_proxy {
namespace {

using Frame = std::vector<std::uint8_t>;

constexpr std::int32_t kLoginClientboundSuccess = 2;
constexpr std::int32_t kLoginClientboundCompression = 3;
constexpr std::int32_t kLoginServerboundStart = 0;
constexpr std::int32_t kLoginServerboundAcknowledged = 3;

constexpr std::int32_t kConfigClientboundDisconnect = 2;
constexpr std::int32_t kConfigClientboundFinish = 3;
constexpr std::int32_t kConfigClientboundKeepAlive = 4;
constexpr std::int32_t kConfigClientboundPing = 5;
constexpr std::int32_t kConfigServerboundFinish = 3;

constexpr std::int32_t kPlayClientboundAddEntity = 1;
constexpr std::int32_t kPlayClientboundChunkBatchFinished = 11;
constexpr std::int32_t kPlayClientboundChunkBatchStart = 12;
constexpr std::int32_t kPlayClientboundContainerContent = 18;
constexpr std::int32_t kPlayClientboundContainerSlot = 20;
constexpr std::int32_t kPlayClientboundDisconnect = 32;
constexpr std::int32_t kPlayClientboundEntityPositionSync = 35;
constexpr std::int32_t kPlayClientboundUnloadChunk = 37;
constexpr std::int32_t kPlayClientboundKeepAlive = 43;
constexpr std::int32_t kPlayClientboundChunk = 44;
constexpr std::int32_t kPlayClientboundLogin = 48;
constexpr std::int32_t kPlayClientboundMoveEntityPos = 51;
constexpr std::int32_t kPlayClientboundMoveEntityPosRot = 52;
constexpr std::int32_t kPlayClientboundMoveEntityRot = 54;
constexpr std::int32_t kPlayClientboundPing = 59;
constexpr std::int32_t kPlayClientboundPlayerRemove = 67;
constexpr std::int32_t kPlayClientboundPlayerInfo = 68;
constexpr std::int32_t kPlayClientboundPosition = 70;
constexpr std::int32_t kPlayClientboundRemoveEntities = 75;
constexpr std::int32_t kPlayClientboundRotateHead = 81;
constexpr std::int32_t kPlayClientboundSetChunkCacheCenter = 92;
constexpr std::int32_t kPlayClientboundSetChunkCacheRadius = 93;
constexpr std::int32_t kPlayClientboundEntityMetadata = 97;
constexpr std::int32_t kPlayClientboundEntityVelocity = 99;
constexpr std::int32_t kPlayClientboundEntityEquipment = 100;
constexpr std::int32_t kPlayClientboundHeldSlot = 103;
constexpr std::int32_t kPlayClientboundPlayerInventory = 106;
constexpr std::int32_t kPlayClientboundStartConfiguration = 116;
constexpr std::int32_t kPlayClientboundTeleportEntity = 123;
constexpr std::int32_t kPlayClientboundEntityAttributes = 129;

constexpr std::int32_t kPlayServerboundAcceptTeleport = 0;
constexpr std::int32_t kPlayServerboundChunkBatchAck = 10;
constexpr std::int32_t kPlayServerboundConfigurationAck = 15;
constexpr std::int32_t kPlayServerboundKeepAlive = 27;
constexpr std::int32_t kPlayServerboundMovePos = 29;
constexpr std::int32_t kPlayServerboundMovePosRot = 30;
constexpr std::int32_t kPlayServerboundMoveRot = 31;
constexpr std::int32_t kPlayServerboundMoveStatusOnly = 32;
constexpr std::int32_t kPlayServerboundPlayerLoaded = 43;
constexpr std::int32_t kPlayServerboundPong = 44;
// This teleport exists only between the ESP32 proxy and the downstream client.
// It is intentionally far outside a normal upstream session's short-lived
// sequence and is never forwarded to the real server.
constexpr std::int32_t kLocalTakeoverTeleportId = 0x3fffffff;

constexpr std::size_t kBootstrapLimit = 512 * 1024;
constexpr std::size_t kMaxServerboundPacket = 256 * 1024;
constexpr std::int32_t kPlayerEntityType = 155;
constexpr std::size_t kMaxCachedPlayerEntities = 128;
constexpr std::size_t kMaxCachedPlayerProfiles = 128;
constexpr std::size_t kMaxEntityStateFrames = 64;
constexpr std::size_t kMaxPlayerListLifecycleFrames = 256;
constexpr std::size_t kPeekPrefixCapacity = 96;
constexpr std::int32_t kDownstreamViewDistance = 4;
// Modded clients may open a silent TCP probe immediately before the real
// Minecraft connection. Keep it short so that probe cannot make the login
// socket sit in the listener backlog until the client gives up.
constexpr int kHandshakeTimeoutMs = 1000;
constexpr int kStatusPingTimeoutMs = 750;
constexpr int kLoginTimeoutMs = 10000;
constexpr int kConfigurationTimeoutMs = 15000;
constexpr int kPlayTimeoutMs = 30000;
// The byte budget is the real memory guard. World/backend transitions can
// burst hundreds of tiny packets, so a shallow item-count limit would close a
// healthy downstream while almost all of the byte budget is still unused.
constexpr std::size_t kOutboundQueueDepth = 512;
constexpr std::size_t kOutboundQueueByteLimit = 4 * 1024 * 1024;
constexpr int kOutboundQueueWaitMs = 256;
enum class SessionStage : std::uint8_t {
    Idle,
    Handshake,
    Status,
    LoginStart,
    LoginAcknowledged,
    Configuration,
    Replay,
    Play,
    Closing,
};

struct CachedChunk {
    std::int32_t x;
    std::int32_t z;
    std::uint64_t sequence;
    Frame frame;
};

struct LatestFrame {
    std::int32_t packet_id;
    Frame frame;
};

struct CachedPlayerEntity {
    std::int32_t entity_id;
    double x, y, z;
    double dx, dy, dz;
    float yaw, pitch;
    bool on_ground;
    Frame player_info;
    Frame spawn;
    std::vector<Frame> state_frames;
};

struct CachedPlayerProfile {
    std::array<std::uint8_t, 16> uuid;
    Frame frame;
};

struct OutboundFrame {
    int fd = -1;
    std::uint32_t generation = 0;
    Frame frame;
};

SemaphoreHandle_t s_mutex = nullptr;
SemaphoreHandle_t s_send_mutex = nullptr;
QueueHandle_t s_outbound_queue = nullptr;
int s_listener_fd = -1;
int s_client_fd = -1;
bool s_listening = false;
bool s_upstream_play = false;
bool s_config_ready = false;
bool s_bootstrap_open = false;
bool s_cache_overflow = false;
bool s_has_view_center = false;
bool s_login_session = false;
bool s_disconnect_requested = false;
bool s_client_in_play = false;
bool s_replaying = false;
std::atomic_bool s_control_active{false};
std::atomic_size_t s_outbound_queue_bytes{0};
std::uint32_t s_session_generation = 0;
std::atomic_int s_active_client_fd{-1};
std::atomic_uint32_t s_active_session_generation{0};
std::int32_t s_compression_threshold = -1;
std::int32_t s_view_center_x = 0;
std::int32_t s_view_center_z = 0;
std::int32_t s_view_distance = -1;
std::uint64_t s_chunk_sequence = 0;
std::size_t s_cache_bytes = 0;
std::size_t s_bootstrap_bytes = 0;
char s_client_username[17] = {};
char s_client_peer[48] = {};
char s_last_error_stage[24] = {};
char s_last_error[160] = {};
SessionStage s_session_stage = SessionStage::Idle;
mc::MinecraftConnection* s_upstream = nullptr;
std::atomic<mc::MinecraftConnection*> s_controlled_connection{nullptr};
std::vector<Frame> s_configuration_frames;
std::vector<Frame> s_bootstrap_frames;
std::vector<CachedChunk> s_chunks;
std::vector<LatestFrame> s_latest_frames;
Frame s_latest_position;
std::vector<Frame> s_player_list_lifecycle_frames;
std::vector<LatestFrame> s_player_list_latest_frames;
std::vector<CachedPlayerProfile> s_player_profiles;
std::vector<CachedPlayerEntity> s_player_entities;

struct Lock {
    Lock()
    {
        xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
    }
    ~Lock()
    {
        xSemaphoreGiveRecursive(s_mutex);
    }
};

const char* StageName(const SessionStage stage)
{
    switch (stage) {
        case SessionStage::Idle:              return "idle";
        case SessionStage::Handshake:         return "handshake";
        case SessionStage::Status:            return "status";
        case SessionStage::LoginStart:        return "login_start";
        case SessionStage::LoginAcknowledged: return "login_ack";
        case SessionStage::Configuration:     return "configuration";
        case SessionStage::Replay:            return "replay";
        case SessionStage::Play:              return "play";
        case SessionStage::Closing:           return "closing";
    }
    return "unknown";
}

void SetReceiveTimeout(const int fd, const int milliseconds)
{
    const timeval timeout{
        milliseconds / 1000,
        (milliseconds % 1000) * 1000,
    };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
}

void SetStage(const int fd, const SessionStage stage)
{
    Lock lock;
    if (s_client_fd != fd || s_session_stage == stage) return;
    ESP_LOGI(TAG, "downstream %s stage %s -> %s",
             s_client_peer[0] ? s_client_peer : "unknown",
             StageName(s_session_stage), StageName(stage));
    s_session_stage = stage;
}

void SetFailure(const int fd, const char* reason)
{
    Lock lock;
    if (s_client_fd != fd) return;
    if (s_disconnect_requested) {
        ESP_LOGI(TAG, "downstream %s ended by web control in stage %s",
                 s_client_peer[0] ? s_client_peer : "unknown",
                 StageName(s_session_stage));
        return;
    }
    std::snprintf(s_last_error_stage, sizeof(s_last_error_stage), "%s",
                  StageName(s_session_stage));
    std::snprintf(s_last_error, sizeof(s_last_error), "%s", reason);
    ESP_LOGW(TAG, "downstream %s failed in %s: %s",
             s_client_peer[0] ? s_client_peer : "unknown",
             s_last_error_stage, s_last_error);
}

void FailClientboundSession(const int fd, const std::uint32_t generation,
                            const char* reason)
{
    Lock lock;
    if (s_client_fd != fd || s_session_generation != generation) return;
    SetFailure(fd, reason);
    shutdown(fd, SHUT_RDWR);
}

void BeginSession(const int fd, const char* address)
{
    Lock lock;
    ++s_session_generation;
    if (s_session_generation == 0) ++s_session_generation;
    s_client_fd = fd;
    s_active_session_generation.store(s_session_generation,
                                      std::memory_order_release);
    s_active_client_fd.store(fd, std::memory_order_release);
    s_login_session = false;
    s_disconnect_requested = false;
    s_session_stage = SessionStage::Handshake;
    std::snprintf(s_client_peer, sizeof(s_client_peer), "%s",
                  address != nullptr ? address : "unknown");
    std::memset(s_client_username, 0, sizeof(s_client_username));
    ESP_LOGI(TAG, "downstream %s accepted; stage handshake", s_client_peer);
}

void BeginLoginSession(const int fd)
{
    Lock lock;
    if (s_client_fd != fd) return;
    s_login_session = true;
    std::memset(s_last_error_stage, 0, sizeof(s_last_error_stage));
    std::memset(s_last_error, 0, sizeof(s_last_error));
}

void YieldDuringReplay(const std::size_t frames_sent)
{
    // Cached worlds can contain more than a thousand bootstrap frames. Give
    // the lower-priority HTTP task regular scheduling windows so the replay
    // stage remains observable and interruptible from the web console.
    if ((frames_sent & 0x0fU) == 0)
        vTaskDelay(pdMS_TO_TICKS(1));
}

bool ReadVarIntBuffer(const std::uint8_t* data, const std::size_t length,
                      std::size_t* offset, std::int32_t* value)
{
    std::uint32_t result = 0;
    for (unsigned i = 0; i < 5; ++i) {
        if (*offset >= length) return false;
        const std::uint8_t byte = data[(*offset)++];
        result |= static_cast<std::uint32_t>(byte & 0x7fU) << (7U * i);
        if ((byte & 0x80U) == 0) {
            *value = static_cast<std::int32_t>(result);
            return true;
        }
    }
    return false;
}

std::int32_t ReadBigEndianInt(const std::uint8_t* data)
{
    return static_cast<std::int32_t>(
        (static_cast<std::uint32_t>(data[0]) << 24U) |
        (static_cast<std::uint32_t>(data[1]) << 16U) |
        (static_cast<std::uint32_t>(data[2]) << 8U) |
        static_cast<std::uint32_t>(data[3]));
}

std::int16_t ReadBigEndianShort(const std::uint8_t* data)
{
    return static_cast<std::int16_t>(
        (static_cast<std::uint16_t>(data[0]) << 8U) |
        static_cast<std::uint16_t>(data[1]));
}

std::uint64_t ReadBigEndianLong(const std::uint8_t* data)
{
    std::uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i)
        value = (value << 8U) | static_cast<std::uint64_t>(data[i]);
    return value;
}

double ReadBigEndianDouble(const std::uint8_t* data)
{
    const std::uint64_t bits = ReadBigEndianLong(data);
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

float ReadBigEndianFloat(const std::uint8_t* data)
{
    const std::uint32_t bits =
        (static_cast<std::uint32_t>(data[0]) << 24U) |
        (static_cast<std::uint32_t>(data[1]) << 16U) |
        (static_cast<std::uint32_t>(data[2]) << 8U) |
        static_cast<std::uint32_t>(data[3]);
    float value = 0.0F;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

float DecodeEntityAngle(const std::uint8_t value)
{
    return static_cast<float>(value) * (360.0F / 256.0F);
}

bool PeekPacket(const Frame& frame, const std::int32_t threshold,
                std::int32_t* packet_id, std::uint8_t* prefix,
                std::size_t* prefix_length)
{
    const std::uint8_t* packet = frame.data();
    std::size_t packet_length = frame.size();
    std::size_t frame_offset = 0;

    if (threshold >= 0) {
        std::int32_t uncompressed_length = 0;
        if (!ReadVarIntBuffer(frame.data(), frame.size(), &frame_offset,
                              &uncompressed_length)) {
            return false;
        }
        if (uncompressed_length == 0) {
            packet = frame.data() + frame_offset;
            packet_length = frame.size() - frame_offset;
        } else {
            z_stream stream{};
            stream.next_in = const_cast<Bytef*>(
                reinterpret_cast<const Bytef*>(frame.data() + frame_offset));
            stream.avail_in =
                static_cast<uInt>(frame.size() - frame_offset);
            stream.next_out = reinterpret_cast<Bytef*>(prefix);
            stream.avail_out = kPeekPrefixCapacity;
            if (inflateInit(&stream) != Z_OK) return false;
            const int result = inflate(&stream, Z_SYNC_FLUSH);
            const std::size_t produced =
                kPeekPrefixCapacity - stream.avail_out;
            inflateEnd(&stream);
            if ((result != Z_OK && result != Z_STREAM_END) || produced == 0)
                return false;
            packet = prefix;
            packet_length = produced;
        }
    }

    const std::size_t copy_length =
        std::min<std::size_t>(packet_length, kPeekPrefixCapacity);
    if (packet != prefix)
        std::memcpy(prefix, packet, copy_length);
    *prefix_length = copy_length;
    std::size_t packet_offset = 0;
    return ReadVarIntBuffer(prefix, copy_length, &packet_offset, packet_id);
}

std::size_t CachedEntityBytes(const CachedPlayerEntity& entity)
{
    std::size_t bytes = entity.player_info.size() + entity.spawn.size();
    for (const Frame& frame : entity.state_frames)
        bytes += frame.size();
    return bytes;
}

void ClearPlayCachesLocked()
{
    for (const Frame& frame : s_bootstrap_frames)
        s_cache_bytes -= frame.size();
    s_bootstrap_frames.clear();
    s_bootstrap_bytes = 0;
    for (const CachedChunk& chunk : s_chunks)
        s_cache_bytes -= chunk.frame.size();
    s_chunks.clear();
    for (const LatestFrame& latest : s_latest_frames)
        s_cache_bytes -= latest.frame.size();
    s_latest_frames.clear();
    s_cache_bytes -= s_latest_position.size();
    s_latest_position.clear();
    for (const Frame& frame : s_player_list_lifecycle_frames)
        s_cache_bytes -= frame.size();
    s_player_list_lifecycle_frames.clear();
    for (const LatestFrame& latest : s_player_list_latest_frames)
        s_cache_bytes -= latest.frame.size();
    s_player_list_latest_frames.clear();
    for (const CachedPlayerProfile& profile : s_player_profiles)
        s_cache_bytes -= profile.frame.size();
    s_player_profiles.clear();
    for (const CachedPlayerEntity& entity : s_player_entities)
        s_cache_bytes -= CachedEntityBytes(entity);
    s_player_entities.clear();
    s_has_view_center = false;
    s_view_center_x = 0;
    s_view_center_z = 0;
    s_view_distance = -1;
    s_bootstrap_open = false;
    s_upstream_play = false;
}

void ClearAllCachesLocked()
{
    ClearPlayCachesLocked();
    for (const Frame& frame : s_configuration_frames)
        s_cache_bytes -= frame.size();
    s_configuration_frames.clear();
    s_cache_bytes = 0;
    s_config_ready = false;
    s_cache_overflow = false;
    s_compression_threshold = -1;
}

std::int32_t ChunkDistanceLocked(const CachedChunk& chunk)
{
    if (!s_has_view_center) return 0;
    const std::int32_t dx = std::abs(chunk.x - s_view_center_x);
    const std::int32_t dz = std::abs(chunk.z - s_view_center_z);
    return std::max(dx, dz);
}

void EvictLeastUsefulChunkLocked()
{
    if (s_chunks.empty()) return;
    auto victim = s_chunks.begin();
    for (auto chunk = s_chunks.begin() + 1; chunk != s_chunks.end();
         ++chunk) {
        const std::int32_t distance = ChunkDistanceLocked(*chunk);
        const std::int32_t victim_distance =
            ChunkDistanceLocked(*victim);
        if (distance > victim_distance ||
            (distance == victim_distance &&
             chunk->sequence < victim->sequence)) {
            victim = chunk;
        }
    }
    s_cache_bytes -= victim->frame.size();
    s_chunks.erase(victim);
}

bool ReserveEssentialLocked(const std::size_t bytes)
{
    while (!s_chunks.empty() &&
           s_cache_bytes + bytes >
               static_cast<std::size_t>(CONFIG_MC_TAKEOVER_CACHE_BYTES)) {
        EvictLeastUsefulChunkLocked();
    }
    if (s_cache_bytes + bytes >
        static_cast<std::size_t>(CONFIG_MC_TAKEOVER_CACHE_BYTES)) {
        s_cache_overflow = true;
        return false;
    }
    return true;
}

void ErasePlayerEntityLocked(
    const std::vector<CachedPlayerEntity>::iterator entity)
{
    s_cache_bytes -= CachedEntityBytes(*entity);
    s_player_entities.erase(entity);
}

std::vector<CachedPlayerEntity>::iterator FindPlayerEntityLocked(
    const std::int32_t entity_id)
{
    return std::find_if(
        s_player_entities.begin(), s_player_entities.end(),
        [entity_id](const CachedPlayerEntity& entity) {
            return entity.entity_id == entity_id;
        });
}

void AppendPlayerListLifecycleLocked(const Frame& frame)
{
    while (s_player_list_lifecycle_frames.size() >=
           kMaxPlayerListLifecycleFrames) {
        s_cache_bytes -= s_player_list_lifecycle_frames.front().size();
        s_player_list_lifecycle_frames.erase(
            s_player_list_lifecycle_frames.begin());
    }
    if (!ReserveEssentialLocked(frame.size())) return;
    s_player_list_lifecycle_frames.push_back(frame);
    s_cache_bytes += frame.size();
}

void StorePlayerProfileLocked(
    const std::array<std::uint8_t, 16>& uuid, const Frame& frame)
{
    auto profile = std::find_if(
        s_player_profiles.begin(), s_player_profiles.end(),
        [&uuid](const CachedPlayerProfile& item) {
            return item.uuid == uuid;
        });
    const std::size_t previous =
        profile == s_player_profiles.end() ? 0 : profile->frame.size();
    if (frame.size() > previous &&
        !ReserveEssentialLocked(frame.size() - previous)) {
        return;
    }
    if (profile == s_player_profiles.end()) {
        while (s_player_profiles.size() >= kMaxCachedPlayerProfiles) {
            s_cache_bytes -= s_player_profiles.front().frame.size();
            s_player_profiles.erase(s_player_profiles.begin());
        }
        s_player_profiles.push_back({uuid, frame});
    } else {
        s_cache_bytes -= profile->frame.size();
        profile->frame = frame;
    }
    s_cache_bytes += frame.size();
}

void RemovePlayerProfilesLocked(const std::uint8_t* prefix,
                                const std::size_t prefix_length,
                                std::size_t offset)
{
    std::int32_t count = 0;
    if (!ReadVarIntBuffer(prefix, prefix_length, &offset, &count) ||
        count < 0 || count > 1024) {
        return;
    }
    for (std::int32_t index = 0; index < count; ++index) {
        if (prefix_length - offset < 16) return;
        std::array<std::uint8_t, 16> uuid{};
        std::memcpy(uuid.data(), prefix + offset, uuid.size());
        offset += uuid.size();
        const auto profile = std::find_if(
            s_player_profiles.begin(), s_player_profiles.end(),
            [&uuid](const CachedPlayerProfile& item) {
                return item.uuid == uuid;
            });
        if (profile == s_player_profiles.end()) continue;
        s_cache_bytes -= profile->frame.size();
        s_player_profiles.erase(profile);
    }
}

bool StorePlayerListLocked(const Frame& frame,
                           const std::int32_t packet_id,
                           const std::uint8_t* prefix,
                           const std::size_t prefix_length)
{
    if (packet_id == kPlayClientboundPlayerRemove) {
        std::size_t offset = 0;
        std::int32_t parsed_id = -1;
        if (ReadVarIntBuffer(prefix, prefix_length, &offset, &parsed_id) &&
            parsed_id == packet_id) {
            RemovePlayerProfilesLocked(prefix, prefix_length, offset);
        }
        AppendPlayerListLifecycleLocked(frame);
        return true;
    }
    if (packet_id != kPlayClientboundPlayerInfo) return false;

    std::size_t offset = 0;
    std::int32_t parsed_id = -1;
    if (!ReadVarIntBuffer(prefix, prefix_length, &offset, &parsed_id) ||
        parsed_id != packet_id || offset >= prefix_length) {
        return true;
    }
    const std::uint8_t actions = prefix[offset];
    // Add-player frames are a lifecycle journal. Replaying every add/remove
    // in order reconstructs the current tab list without needing to decode
    // profile properties, signed chat sessions, or NBT display names.
    if ((actions & 0x01U) != 0) {
        ++offset;
        std::int32_t count = 0;
        if (ReadVarIntBuffer(prefix, prefix_length, &offset, &count) &&
            count > 0 && prefix_length - offset >= 16) {
            // Servers normally send one Add Player entry immediately before
            // spawning that player. Keep the first entry indexed by UUID so
            // heavy tab-list churn cannot evict the profile required by the
            // vanilla client to render the corresponding entity.
            std::array<std::uint8_t, 16> uuid{};
            std::memcpy(uuid.data(), prefix + offset, uuid.size());
            StorePlayerProfileLocked(uuid, frame);
        }
        AppendPlayerListLifecycleLocked(frame);
        return true;
    }

    auto latest = std::find_if(
        s_player_list_latest_frames.begin(),
        s_player_list_latest_frames.end(),
        [actions](const LatestFrame& item) {
            return item.packet_id == actions;
        });
    const std::size_t previous =
        latest == s_player_list_latest_frames.end()
            ? 0 : latest->frame.size();
    if (frame.size() > previous &&
        !ReserveEssentialLocked(frame.size() - previous)) {
        return true;
    }
    if (latest == s_player_list_latest_frames.end()) {
        s_player_list_latest_frames.push_back(
            {static_cast<std::int32_t>(actions), frame});
    } else {
        s_cache_bytes -= latest->frame.size();
        latest->frame = frame;
    }
    s_cache_bytes += frame.size();
    return true;
}

void AppendEntityStateLocked(CachedPlayerEntity* entity,
                             const Frame& frame)
{
    if (entity == nullptr) return;
    while (entity->state_frames.size() >= kMaxEntityStateFrames) {
        s_cache_bytes -= entity->state_frames.front().size();
        entity->state_frames.erase(entity->state_frames.begin());
    }
    if (!ReserveEssentialLocked(frame.size())) return;
    entity->state_frames.push_back(frame);
    s_cache_bytes += frame.size();
}

bool StorePlayerEntityLocked(const Frame& frame,
                             const std::int32_t packet_id,
                             const std::uint8_t* prefix,
                             const std::size_t prefix_length)
{
    std::size_t offset = 0;
    std::int32_t parsed_id = -1;
    if (!ReadVarIntBuffer(prefix, prefix_length, &offset, &parsed_id) ||
        parsed_id != packet_id) {
        return false;
    }

    if (packet_id == kPlayClientboundAddEntity) {
        std::int32_t entity_id = 0;
        if (!ReadVarIntBuffer(prefix, prefix_length, &offset, &entity_id) ||
            prefix_length - offset < 16) {
            return false;
        }
        std::array<std::uint8_t, 16> uuid{};
        std::memcpy(uuid.data(), prefix + offset, uuid.size());
        offset += 16; // UUID
        std::int32_t entity_type = 0;
        if (!ReadVarIntBuffer(prefix, prefix_length, &offset, &entity_type) ||
            entity_type != kPlayerEntityType ||
            prefix_length - offset < 24) {
            return false;
        }

        auto existing = FindPlayerEntityLocked(entity_id);
        if (existing != s_player_entities.end())
            ErasePlayerEntityLocked(existing);
        while (s_player_entities.size() >= kMaxCachedPlayerEntities)
            ErasePlayerEntityLocked(s_player_entities.begin());
        const auto profile = std::find_if(
            s_player_profiles.begin(), s_player_profiles.end(),
            [&uuid](const CachedPlayerProfile& item) {
                return item.uuid == uuid;
            });
        const std::size_t profile_bytes =
            profile == s_player_profiles.end() ? 0 : profile->frame.size();
        if (!ReserveEssentialLocked(frame.size() + profile_bytes))
            return true;

        CachedPlayerEntity entity{};
        entity.entity_id = entity_id;
        entity.x = ReadBigEndianDouble(prefix + offset);
        entity.y = ReadBigEndianDouble(prefix + offset + 8);
        entity.z = ReadBigEndianDouble(prefix + offset + 16);
        entity.dx = 0.0;
        entity.dy = 0.0;
        entity.dz = 0.0;
        entity.yaw = 0.0F;
        entity.pitch = 0.0F;
        entity.on_ground = true;
        if (profile != s_player_profiles.end())
            entity.player_info = profile->frame;
        entity.spawn = frame;
        s_player_entities.push_back(std::move(entity));
        s_cache_bytes += frame.size() + profile_bytes;
        return true;
    }

    if (packet_id == kPlayClientboundRemoveEntities) {
        std::int32_t count = 0;
        if (!ReadVarIntBuffer(prefix, prefix_length, &offset, &count) ||
            count < 0 || count > 1024) {
            return false;
        }
        bool removed_player = false;
        for (std::int32_t i = 0; i < count; ++i) {
            std::int32_t entity_id = 0;
            if (!ReadVarIntBuffer(prefix, prefix_length, &offset,
                                  &entity_id)) {
                break;
            }
            const auto entity = FindPlayerEntityLocked(entity_id);
            if (entity == s_player_entities.end()) continue;
            ErasePlayerEntityLocked(entity);
            removed_player = true;
        }
        return removed_player;
    }

    std::int32_t entity_id = 0;
    if (!ReadVarIntBuffer(prefix, prefix_length, &offset, &entity_id))
        return false;
    auto found = FindPlayerEntityLocked(entity_id);
    if (found == s_player_entities.end()) return false;
    CachedPlayerEntity& entity = *found;

    if (packet_id == kPlayClientboundEntityPositionSync) {
        if (prefix_length - offset < 57) return true;
        entity.x = ReadBigEndianDouble(prefix + offset);
        entity.y = ReadBigEndianDouble(prefix + offset + 8);
        entity.z = ReadBigEndianDouble(prefix + offset + 16);
        entity.dx = ReadBigEndianDouble(prefix + offset + 24);
        entity.dy = ReadBigEndianDouble(prefix + offset + 32);
        entity.dz = ReadBigEndianDouble(prefix + offset + 40);
        entity.yaw = ReadBigEndianFloat(prefix + offset + 48);
        entity.pitch = ReadBigEndianFloat(prefix + offset + 52);
        entity.on_ground = prefix[offset + 56] != 0;
        return true;
    }
    if (packet_id == kPlayClientboundTeleportEntity) {
        if (prefix_length - offset < 27) return true;
        entity.x = ReadBigEndianDouble(prefix + offset);
        entity.y = ReadBigEndianDouble(prefix + offset + 8);
        entity.z = ReadBigEndianDouble(prefix + offset + 16);
        entity.yaw = DecodeEntityAngle(prefix[offset + 24]);
        entity.pitch = DecodeEntityAngle(prefix[offset + 25]);
        entity.on_ground = prefix[offset + 26] != 0;
        return true;
    }
    if (packet_id == kPlayClientboundMoveEntityPos ||
        packet_id == kPlayClientboundMoveEntityPosRot) {
        const std::size_t required =
            packet_id == kPlayClientboundMoveEntityPosRot ? 9 : 7;
        if (prefix_length - offset < required) return true;
        entity.x += ReadBigEndianShort(prefix + offset) / 4096.0;
        entity.y += ReadBigEndianShort(prefix + offset + 2) / 4096.0;
        entity.z += ReadBigEndianShort(prefix + offset + 4) / 4096.0;
        if (packet_id == kPlayClientboundMoveEntityPosRot) {
            entity.yaw = DecodeEntityAngle(prefix[offset + 6]);
            entity.pitch = DecodeEntityAngle(prefix[offset + 7]);
            entity.on_ground = prefix[offset + 8] != 0;
        } else {
            entity.on_ground = prefix[offset + 6] != 0;
        }
        return true;
    }
    if (packet_id == kPlayClientboundMoveEntityRot) {
        if (prefix_length - offset < 3) return true;
        entity.yaw = DecodeEntityAngle(prefix[offset]);
        entity.pitch = DecodeEntityAngle(prefix[offset + 1]);
        entity.on_ground = prefix[offset + 2] != 0;
        return true;
    }
    if (packet_id == kPlayClientboundRotateHead) {
        AppendEntityStateLocked(&entity, frame);
        return true;
    }
    if (packet_id == kPlayClientboundEntityMetadata ||
        packet_id == kPlayClientboundEntityVelocity ||
        packet_id == kPlayClientboundEntityEquipment ||
        packet_id == kPlayClientboundEntityAttributes) {
        AppendEntityStateLocked(&entity, frame);
        return true;
    }
    return false;
}

void StoreConfigurationLocked(const Frame& frame,
                              const std::int32_t packet_id)
{
    if (packet_id == kConfigClientboundDisconnect ||
        packet_id == kConfigClientboundKeepAlive ||
        packet_id == kConfigClientboundPing) {
        return;
    }
    if (!ReserveEssentialLocked(frame.size())) return;
    s_configuration_frames.push_back(frame);
    s_cache_bytes += frame.size();
    if (packet_id == kConfigClientboundFinish)
        s_config_ready = true;
}

void StoreLatestLocked(const std::int32_t packet_id, const Frame& frame)
{
    auto found = std::find_if(
        s_latest_frames.begin(), s_latest_frames.end(),
        [packet_id](const LatestFrame& item) {
            return item.packet_id == packet_id;
        });
    const std::size_t previous =
        found == s_latest_frames.end() ? 0 : found->frame.size();
    if (frame.size() > previous &&
        !ReserveEssentialLocked(frame.size() - previous)) {
        return;
    }
    if (found == s_latest_frames.end()) {
        s_latest_frames.push_back({packet_id, frame});
    } else {
        s_cache_bytes -= found->frame.size();
        found->frame = frame;
    }
    s_cache_bytes += frame.size();
}

void StorePositionLocked(const Frame& frame)
{
    const std::size_t previous = s_latest_position.size();
    if (frame.size() > previous &&
        !ReserveEssentialLocked(frame.size() - previous)) {
        return;
    }
    s_cache_bytes -= previous;
    s_latest_position = frame;
    s_cache_bytes += frame.size();
}

void StoreChunkLocked(const Frame& frame, const std::uint8_t* prefix,
                      const std::size_t prefix_length)
{
    std::size_t offset = 0;
    std::int32_t packet_id = 0;
    if (!ReadVarIntBuffer(prefix, prefix_length, &offset, &packet_id) ||
        packet_id != kPlayClientboundChunk ||
        prefix_length - offset < 8) {
        return;
    }
    const std::int32_t x = ReadBigEndianInt(prefix + offset);
    const std::int32_t z = ReadBigEndianInt(prefix + offset + 4);

    auto existing = std::find_if(
        s_chunks.begin(), s_chunks.end(),
        [x, z](const CachedChunk& chunk) {
            return chunk.x == x && chunk.z == z;
        });
    if (existing != s_chunks.end()) {
        s_cache_bytes -= existing->frame.size();
        s_chunks.erase(existing);
    }

    s_chunks.push_back({x, z, ++s_chunk_sequence, frame});
    s_cache_bytes += frame.size();
    while (!s_chunks.empty() &&
           (s_chunks.size() >
                static_cast<std::size_t>(CONFIG_MC_TAKEOVER_MAX_CHUNKS) ||
            s_cache_bytes >
                static_cast<std::size_t>(CONFIG_MC_TAKEOVER_CACHE_BYTES))) {
        EvictLeastUsefulChunkLocked();
    }
}

void RemoveChunkLocked(const std::uint8_t* prefix,
                       const std::size_t prefix_length)
{
    std::size_t offset = 0;
    std::int32_t packet_id = 0;
    if (!ReadVarIntBuffer(prefix, prefix_length, &offset, &packet_id) ||
        packet_id != kPlayClientboundUnloadChunk ||
        prefix_length - offset < 8) {
        return;
    }
    // Protocol 774 Unload Chunk encodes Z first, then X.
    const std::int32_t z = ReadBigEndianInt(prefix + offset);
    const std::int32_t x = ReadBigEndianInt(prefix + offset + 4);
    const auto chunk = std::find_if(
        s_chunks.begin(), s_chunks.end(),
        [x, z](const CachedChunk& item) {
            return item.x == x && item.z == z;
        });
    if (chunk == s_chunks.end()) return;
    s_cache_bytes -= chunk->frame.size();
    s_chunks.erase(chunk);
}

void StoreViewStateLocked(const Frame& frame, const std::int32_t packet_id,
                          const std::uint8_t* prefix,
                          const std::size_t prefix_length)
{
    std::size_t offset = 0;
    std::int32_t parsed_id = 0;
    std::int32_t first = 0;
    if (!ReadVarIntBuffer(prefix, prefix_length, &offset, &parsed_id) ||
        parsed_id != packet_id ||
        !ReadVarIntBuffer(prefix, prefix_length, &offset, &first)) {
        return;
    }
    if (packet_id == kPlayClientboundSetChunkCacheCenter) {
        std::int32_t second = 0;
        if (!ReadVarIntBuffer(prefix, prefix_length, &offset, &second))
            return;
        s_has_view_center = true;
        s_view_center_x = first;
        s_view_center_z = second;
    } else {
        s_view_distance = first;
    }
    StoreLatestLocked(packet_id, frame);
}

bool IsLatestPacket(const std::int32_t packet_id)
{
    return packet_id == kPlayClientboundContainerContent ||
           packet_id == kPlayClientboundContainerSlot ||
           packet_id == kPlayClientboundHeldSlot ||
           packet_id == kPlayClientboundPlayerInventory;
}

void StorePlayLocked(const Frame& frame, const std::int32_t packet_id,
                     const std::uint8_t* prefix,
                     const std::size_t prefix_length)
{
    if (packet_id == kPlayClientboundStartConfiguration) {
        // A backend/server switch starts a brand-new registry stream. Old
        // configuration frames cannot be replayed together with the new set.
        // Disconnect an active downstream; it can reconnect after the bot has
        // completed the switch and rebuilt a coherent snapshot.
        if (s_client_fd >= 0) {
            SetFailure(s_client_fd,
                       "upstream started configuration; reconnect after cache rebuild");
            shutdown(s_client_fd, SHUT_RDWR);
        }
        const std::int32_t threshold = s_compression_threshold;
        ClearAllCachesLocked();
        s_compression_threshold = threshold;
        return;
    }
    if (packet_id == kPlayClientboundLogin) {
        ClearPlayCachesLocked();
        s_upstream_play = true;
        s_bootstrap_open = true;
    }

    if (StorePlayerListLocked(frame, packet_id, prefix, prefix_length))
        return;
    if (StorePlayerEntityLocked(frame, packet_id, prefix, prefix_length))
        return;

    if (packet_id == kPlayClientboundChunk) {
        s_bootstrap_open = false;
        StoreChunkLocked(frame, prefix, prefix_length);
        return;
    }
    if (packet_id == kPlayClientboundUnloadChunk) {
        RemoveChunkLocked(prefix, prefix_length);
        return;
    }
    if (packet_id == kPlayClientboundSetChunkCacheCenter ||
        packet_id == kPlayClientboundSetChunkCacheRadius) {
        StoreViewStateLocked(frame, packet_id, prefix, prefix_length);
        return;
    }
    if (packet_id == kPlayClientboundChunkBatchStart ||
        packet_id == kPlayClientboundChunkBatchFinished ||
        packet_id == kPlayClientboundKeepAlive ||
        packet_id == kPlayClientboundPing ||
        packet_id == kPlayClientboundDisconnect) {
        return;
    }
    if (packet_id == kPlayClientboundPosition) {
        StorePositionLocked(frame);
        return;
    }
    if (IsLatestPacket(packet_id)) {
        StoreLatestLocked(packet_id, frame);
    }
    if (s_bootstrap_open && frame.size() <= 64 * 1024 &&
        s_bootstrap_bytes + frame.size() <= kBootstrapLimit &&
        ReserveEssentialLocked(frame.size())) {
        s_bootstrap_frames.push_back(frame);
        s_bootstrap_bytes += frame.size();
        s_cache_bytes += frame.size();
    }
}

bool SendAll(const int fd, const std::uint8_t* data, const std::size_t length)
{
    std::size_t sent = 0;
    while (sent < length) {
        const int result = send(
            fd, reinterpret_cast<const char*>(data + sent),
            static_cast<int>(length - sent), 0);
        if (result <= 0) return false;
        sent += static_cast<std::size_t>(result);
    }
    return true;
}

bool SendRawFrameUnlocked(const int fd, const Frame& frame)
{
    Frame length;
    mc::AppendVarInt(length, static_cast<std::int32_t>(frame.size()));
    return SendAll(fd, length.data(), length.size()) &&
           SendAll(fd, frame.data(), frame.size());
}

bool SendRawFrame(const int fd, const Frame& frame)
{
    xSemaphoreTake(s_send_mutex, portMAX_DELAY);
    const bool sent = SendRawFrameUnlocked(fd, frame);
    xSemaphoreGive(s_send_mutex);
    return sent;
}

bool ReserveOutboundBytes(const std::size_t bytes)
{
    std::size_t current =
        s_outbound_queue_bytes.load(std::memory_order_relaxed);
    for (;;) {
        if (bytes > kOutboundQueueByteLimit - std::min(
                        current, kOutboundQueueByteLimit)) {
            return false;
        }
        if (s_outbound_queue_bytes.compare_exchange_weak(
                current, current + bytes, std::memory_order_acq_rel,
                std::memory_order_relaxed)) {
            return true;
        }
    }
}

void ReleaseOutboundBytes(const std::size_t bytes)
{
    s_outbound_queue_bytes.fetch_sub(bytes, std::memory_order_acq_rel);
}

bool EnqueueClientboundFrame(const int fd, const std::uint32_t generation,
                             const Frame& frame)
{
    if (!ReserveOutboundBytes(frame.size())) return false;

    OutboundFrame* item = new (std::nothrow) OutboundFrame;
    if (item == nullptr) {
        ReleaseOutboundBytes(frame.size());
        return false;
    }
    item->fd = fd;
    item->generation = generation;
    try {
        item->frame = frame;
    } catch (...) {
        delete item;
        ReleaseOutboundBytes(frame.size());
        return false;
    }

    if (xQueueSend(s_outbound_queue, &item,
                   pdMS_TO_TICKS(kOutboundQueueWaitMs)) != pdPASS) {
        const std::size_t bytes = item->frame.size();
        delete item;
        ReleaseOutboundBytes(bytes);
        return false;
    }
    return true;
}

void ClientboundSenderTask(void*)
{
    for (;;) {
        OutboundFrame* item = nullptr;
        if (xQueueReceive(s_outbound_queue, &item, portMAX_DELAY) != pdPASS ||
            item == nullptr) {
            continue;
        }

        bool sent = true;
        xSemaphoreTake(s_send_mutex, portMAX_DELAY);
        const bool current =
            s_active_client_fd.load(std::memory_order_acquire) == item->fd &&
            s_active_session_generation.load(std::memory_order_acquire) ==
                item->generation;
        if (current)
            sent = SendRawFrameUnlocked(item->fd, item->frame);
        xSemaphoreGive(s_send_mutex);

        const int fd = item->fd;
        const std::uint32_t generation = item->generation;
        const std::size_t bytes = item->frame.size();
        delete item;
        ReleaseOutboundBytes(bytes);

        if (current && !sent) {
            FailClientboundSession(
                fd, generation,
                "failed to forward a clientbound play packet");
        }
    }
}

bool BuildPacketFrame(const std::int32_t threshold,
                      const std::int32_t packet_id, const Frame& payload,
                      Frame* frame)
{
    if (frame == nullptr) return false;
    Frame packet;
    mc::AppendVarInt(packet, packet_id);
    packet.insert(packet.end(), payload.begin(), payload.end());

    frame->clear();
    if (threshold < 0) {
        *frame = std::move(packet);
    } else if (packet.size() < static_cast<std::size_t>(threshold)) {
        mc::AppendVarInt(*frame, 0);
        frame->insert(frame->end(), packet.begin(), packet.end());
    } else {
        mc::AppendVarInt(*frame, static_cast<std::int32_t>(packet.size()));
        uLongf compressed_size =
            compressBound(static_cast<uLong>(packet.size()));
        const std::size_t start = frame->size();
        frame->resize(start + compressed_size);
        const int result = compress2(
            frame->data() + start, &compressed_size, packet.data(),
            static_cast<uLong>(packet.size()), Z_DEFAULT_COMPRESSION);
        if (result != Z_OK) return false;
        frame->resize(start + compressed_size);
    }
    return true;
}

bool SendPacket(const int fd, const std::int32_t threshold,
                const std::int32_t packet_id, const Frame& payload = {})
{
    Frame frame;
    if (!BuildPacketFrame(threshold, packet_id, payload, &frame))
        return false;
    return SendRawFrame(fd, frame);
}

bool ReceiveExact(const int fd, std::uint8_t* output,
                  const std::size_t length)
{
    std::size_t received = 0;
    while (received < length) {
        const int result = recv(
            fd, reinterpret_cast<char*>(output + received),
            static_cast<int>(length - received), 0);
        if (result <= 0) return false;
        received += static_cast<std::size_t>(result);
    }
    return true;
}

bool ReceiveSocketVarInt(const int fd, std::int32_t* value)
{
    std::uint32_t result = 0;
    for (unsigned i = 0; i < 5; ++i) {
        std::uint8_t byte = 0;
        if (!ReceiveExact(fd, &byte, 1)) return false;
        result |= static_cast<std::uint32_t>(byte & 0x7fU) << (7U * i);
        if ((byte & 0x80U) == 0) {
            *value = static_cast<std::int32_t>(result);
            return true;
        }
    }
    return false;
}

bool ReceivePacket(const int fd, const std::int32_t threshold,
                   std::int32_t* packet_id, Frame* payload)
{
    std::int32_t frame_length = 0;
    if (!ReceiveSocketVarInt(fd, &frame_length) || frame_length <= 0 ||
        frame_length > static_cast<std::int32_t>(kMaxServerboundPacket)) {
        return false;
    }
    Frame frame(static_cast<std::size_t>(frame_length));
    if (!ReceiveExact(fd, frame.data(), frame.size())) return false;

    Frame packet;
    if (threshold < 0) {
        packet = std::move(frame);
    } else {
        std::size_t offset = 0;
        std::int32_t uncompressed_length = 0;
        if (!ReadVarIntBuffer(frame.data(), frame.size(), &offset,
                              &uncompressed_length)) {
            return false;
        }
        if (uncompressed_length == 0) {
            packet.assign(frame.begin() + static_cast<std::ptrdiff_t>(offset),
                          frame.end());
        } else {
            if (uncompressed_length < threshold ||
                uncompressed_length >
                    static_cast<std::int32_t>(kMaxServerboundPacket)) {
                return false;
            }
            packet.resize(static_cast<std::size_t>(uncompressed_length));
            uLongf output_length = static_cast<uLongf>(packet.size());
            const int result = uncompress(
                packet.data(), &output_length, frame.data() + offset,
                static_cast<uLong>(frame.size() - offset));
            if (result != Z_OK || output_length != packet.size())
                return false;
        }
    }

    std::size_t offset = 0;
    if (!ReadVarIntBuffer(packet.data(), packet.size(), &offset, packet_id))
        return false;
    payload->assign(packet.begin() + static_cast<std::ptrdiff_t>(offset),
                    packet.end());
    return true;
}

bool ReadString(const Frame& input, std::size_t* offset, std::string* output,
                const std::size_t maximum)
{
    std::int32_t length = 0;
    if (!ReadVarIntBuffer(input.data(), input.size(), offset, &length) ||
        length < 0 || static_cast<std::size_t>(length) > maximum ||
        input.size() - *offset < static_cast<std::size_t>(length)) {
        return false;
    }
    output->assign(
        reinterpret_cast<const char*>(input.data() + *offset),
        static_cast<std::size_t>(length));
    *offset += static_cast<std::size_t>(length);
    return true;
}

bool ValidUsername(const std::string& username)
{
    if (username.empty() || username.size() > 16) return false;
    return std::all_of(
        username.begin(), username.end(),
        [](const unsigned char character) {
            return (character >= 'a' && character <= 'z') ||
                   (character >= 'A' && character <= 'Z') ||
                   (character >= '0' && character <= '9') ||
                   character == '_';
        });
}

bool HandleStatus(const int fd)
{
    SetStage(fd, SessionStage::Status);
    std::int32_t packet_id = -1;
    Frame payload;
    if (!ReceivePacket(fd, -1, &packet_id, &payload) || packet_id != 0) {
        SetFailure(fd, "status request missing, closed, or invalid");
        return false;
    }
    const std::string json =
        "{\"version\":{\"name\":\"ESP32 takeover 1.21.11\","
        "\"protocol\":774},\"players\":{\"max\":1,\"online\":0},"
        "\"description\":{\"text\":\"ESP32-MC-Bot takeover\"}}";
    Frame response;
    mc::AppendString(response, json);
    if (!SendPacket(fd, -1, 0, response)) {
        SetFailure(fd, "failed to send status response");
        return false;
    }

    // A server-list ping may close immediately after reading the status JSON.
    // Keep that normal path short so it cannot monopolize the single listener.
    SetReceiveTimeout(fd, kStatusPingTimeoutMs);
    if (!ReceivePacket(fd, -1, &packet_id, &payload) || packet_id != 1 ||
        payload.size() != 8) {
        return true;
    }
    if (!SendPacket(fd, -1, 1, payload)) {
        SetFailure(fd, "failed to send status pong");
        return false;
    }
    return true;
}

bool UpstreamReadyLocked()
{
    return s_upstream != nullptr && s_upstream_play && s_config_ready &&
           !s_bootstrap_frames.empty() && !s_latest_position.empty() &&
           s_has_view_center && !s_chunks.empty() && !s_cache_overflow;
}

bool SendLoginDisconnect(const int fd, const std::string& text)
{
    Frame payload;
    mc::AppendString(payload, "{\"text\":\"" + text + "\"}");
    return SendPacket(fd, -1, 0, payload);
}

bool ReplayConfiguration(const int fd, const std::int32_t threshold)
{
    std::size_t index = 0;
    for (;;) {
        Frame frame;
        {
            Lock lock;
            if (fd != s_client_fd ||
                threshold != s_compression_threshold || !s_config_ready) {
                return false;
            }
            if (index >= s_configuration_frames.size()) return true;
            frame = s_configuration_frames[index++];
        }
        if (!SendRawFrame(fd, frame)) return false;
        YieldDuringReplay(index);
    }
}

bool ReplayPlay(const int fd, const std::int32_t threshold)
{
    std::size_t configuration_count = 0;
    std::size_t bootstrap_count = 0;
    std::int32_t view_center_x = 0;
    std::int32_t view_center_z = 0;
    std::int32_t view_distance = -1;
    std::vector<std::pair<std::int32_t, std::int32_t>> chunk_keys;
    std::vector<std::int32_t> latest_packet_ids;
    std::size_t player_list_lifecycle_count = 0;
    std::vector<std::int32_t> player_list_latest_actions;
    std::vector<std::int32_t> player_entity_ids;
    mc::MinecraftConnection::PlayerPose takeover_pose{};
    {
        Lock lock;
        if (fd != s_client_fd || threshold != s_compression_threshold ||
            !UpstreamReadyLocked()) {
            return false;
        }
        s_replaying = true;
        s_client_in_play = true;
        s_control_active.store(false, std::memory_order_release);
        if (!s_upstream->AcquireTakeoverControl(&takeover_pose)) {
            s_replaying = false;
            return false;
        }
        s_controlled_connection.store(s_upstream, std::memory_order_release);
        configuration_count = s_configuration_frames.size();
        bootstrap_count = s_bootstrap_frames.size();
        view_center_x = s_view_center_x;
        view_center_z = s_view_center_z;
        view_distance = s_view_distance;
        chunk_keys.reserve(s_chunks.size());
        for (const CachedChunk& chunk : s_chunks)
            chunk_keys.emplace_back(chunk.x, chunk.z);
        latest_packet_ids.reserve(s_latest_frames.size());
        for (const LatestFrame& latest : s_latest_frames)
            latest_packet_ids.push_back(latest.packet_id);
        player_list_lifecycle_count =
            s_player_list_lifecycle_frames.size();
        player_list_latest_actions.reserve(
            s_player_list_latest_frames.size());
        for (const LatestFrame& latest : s_player_list_latest_frames)
            player_list_latest_actions.push_back(latest.packet_id);
        player_entity_ids.reserve(s_player_entities.size());
        for (const CachedPlayerEntity& entity : s_player_entities)
            player_entity_ids.push_back(entity.entity_id);
    }

    for (std::size_t index = 0; index < bootstrap_count; ++index) {
        Frame frame;
        {
            Lock lock;
            if (fd != s_client_fd || index >= s_bootstrap_frames.size())
                return false;
            frame = s_bootstrap_frames[index];
        }
        if (!SendRawFrame(fd, frame)) return false;
        YieldDuringReplay(index + 1);
    }

    std::size_t player_list_frames_sent = 0;
    for (std::size_t index = 0;
         index < player_list_lifecycle_count; ++index) {
        Frame frame;
        {
            Lock lock;
            if (fd != s_client_fd ||
                index >= s_player_list_lifecycle_frames.size()) {
                return false;
            }
            frame = s_player_list_lifecycle_frames[index];
        }
        if (!SendRawFrame(fd, frame)) return false;
        ++player_list_frames_sent;
        YieldDuringReplay(bootstrap_count + player_list_frames_sent);
    }
    for (const std::int32_t actions : player_list_latest_actions) {
        Frame frame;
        {
            Lock lock;
            if (fd != s_client_fd) return false;
            const auto latest = std::find_if(
                s_player_list_latest_frames.begin(),
                s_player_list_latest_frames.end(),
                [actions](const LatestFrame& item) {
                    return item.packet_id == actions;
                });
            if (latest == s_player_list_latest_frames.end()) continue;
            frame = latest->frame;
        }
        if (!SendRawFrame(fd, frame)) return false;
        ++player_list_frames_sent;
        YieldDuringReplay(bootstrap_count + player_list_frames_sent);
    }

    // Build the downstream-only teleport from the authoritative live pose
    // captured while atomically pausing the bot writer. It is deliberately
    // sent after cached chunks below: the teleport confirmation is the gate
    // that enables upstream movement forwarding. Sending it before a slow
    // replay lets the vanilla client accumulate several ticks in the socket
    // receive buffer, which are then forwarded as a Grim-visible timer burst.
    Frame position;
    mc::AppendVarInt(position, kLocalTakeoverTeleportId);
    mc::AppendDouble(position, takeover_pose.x);
    mc::AppendDouble(position, takeover_pose.y);
    mc::AppendDouble(position, takeover_pose.z);
    mc::AppendDouble(position, 0.0); // velocity x
    mc::AppendDouble(position, 0.0); // velocity y
    mc::AppendDouble(position, 0.0); // velocity z
    mc::AppendFloat(position, takeover_pose.yaw);
    mc::AppendFloat(position, takeover_pose.pitch);
    mc::AppendInt32(position, 0);    // absolute position/rotation

    for (std::size_t latest_index = 0;
         latest_index < latest_packet_ids.size(); ++latest_index) {
        const std::int32_t packet_id = latest_packet_ids[latest_index];
        // The upstream may advertise its server-side maximum (for example
        // 128), but this proxy can replay exactly a 9x9 snapshot. Never make
        // the fresh downstream expect chunks that are outside that snapshot.
        if (packet_id == kPlayClientboundSetChunkCacheRadius) continue;
        Frame frame;
        {
            Lock lock;
            if (fd != s_client_fd) return false;
            const auto latest = std::find_if(
                s_latest_frames.begin(), s_latest_frames.end(),
                [packet_id](const LatestFrame& item) {
                    return item.packet_id == packet_id;
                });
            if (latest == s_latest_frames.end()) continue;
            frame = latest->frame;
        }
        if (!SendRawFrame(fd, frame)) return false;
        YieldDuringReplay(bootstrap_count + latest_index + 1);
    }

    Frame downstream_view_distance;
    mc::AppendVarInt(downstream_view_distance, kDownstreamViewDistance);
    if (!SendPacket(fd, threshold, kPlayClientboundSetChunkCacheRadius,
                    downstream_view_distance)) {
        return false;
    }

    std::size_t chunks_sent = 0;
    if (!chunk_keys.empty()) {
        if (!SendPacket(fd, threshold, kPlayClientboundChunkBatchStart))
            return false;
        for (const auto& key : chunk_keys) {
            Frame frame;
            {
                Lock lock;
                if (fd != s_client_fd) return false;
                const auto chunk = std::find_if(
                    s_chunks.begin(), s_chunks.end(),
                    [&key](const CachedChunk& item) {
                        return item.x == key.first && item.z == key.second;
                    });
                if (chunk == s_chunks.end()) continue;
                frame = chunk->frame;
            }
            if (!SendRawFrame(fd, frame)) return false;
            ++chunks_sent;
            YieldDuringReplay(chunks_sent);
        }
        Frame count;
        mc::AppendVarInt(count, static_cast<std::int32_t>(chunks_sent));
        if (!SendPacket(fd, threshold,
                        kPlayClientboundChunkBatchFinished, count)) {
            return false;
        }
    }

    std::size_t player_entities_sent = 0;
    for (const std::int32_t entity_id : player_entity_ids) {
        CachedPlayerEntity entity{};
        {
            Lock lock;
            if (fd != s_client_fd) return false;
            const auto found = FindPlayerEntityLocked(entity_id);
            if (found == s_player_entities.end()) continue;
            entity = *found;
        }
        if (!entity.player_info.empty() &&
            !SendRawFrame(fd, entity.player_info)) {
            return false;
        }
        if (!SendRawFrame(fd, entity.spawn)) return false;

        // Collapse every relative move since Add Entity into one absolute
        // synchronization packet at the entity's authoritative live pose.
        Frame sync;
        mc::AppendVarInt(sync, entity.entity_id);
        mc::AppendDouble(sync, entity.x);
        mc::AppendDouble(sync, entity.y);
        mc::AppendDouble(sync, entity.z);
        mc::AppendDouble(sync, entity.dx);
        mc::AppendDouble(sync, entity.dy);
        mc::AppendDouble(sync, entity.dz);
        mc::AppendFloat(sync, entity.yaw);
        mc::AppendFloat(sync, entity.pitch);
        sync.push_back(entity.on_ground ? 1U : 0U);
        if (!SendPacket(fd, threshold,
                        kPlayClientboundEntityPositionSync, sync)) {
            return false;
        }
        for (const Frame& state : entity.state_frames) {
            if (!SendRawFrame(fd, state)) return false;
        }
        ++player_entities_sent;
        YieldDuringReplay(chunks_sent + player_entities_sent);
    }

    if (!SendPacket(fd, threshold, kPlayClientboundPosition, position))
        return false;
    {
        Lock lock;
        if (fd != s_client_fd) return false;
        s_replaying = false;
    }
    ESP_LOGI(TAG,
             "replayed %u config, %u bootstrap, %u player-list, %u chunks "
             "and %u player entities centered at (%" PRId32 ",%" PRId32
             "), upstream distance %" PRId32
             ", downstream distance %" PRId32 ", to %s",
             static_cast<unsigned>(configuration_count),
             static_cast<unsigned>(bootstrap_count),
             static_cast<unsigned>(player_list_frames_sent),
             static_cast<unsigned>(chunks_sent),
             static_cast<unsigned>(player_entities_sent),
             view_center_x, view_center_z, view_distance,
             kDownstreamViewDistance, s_client_username);
    return true;
}

bool FilterAutomaticServerbound(const std::int32_t packet_id)
{
    return packet_id == kPlayServerboundChunkBatchAck ||
           packet_id == kPlayServerboundConfigurationAck ||
           packet_id == kPlayServerboundPlayerLoaded;
}

bool IsClientAutomaticReply(const std::int32_t packet_id)
{
    return packet_id == kPlayServerboundKeepAlive ||
           packet_id == kPlayServerboundPong;
}

bool IsMovementPacket(const std::int32_t packet_id)
{
    return packet_id == kPlayServerboundMovePos ||
           packet_id == kPlayServerboundMovePosRot ||
           packet_id == kPlayServerboundMoveRot ||
           packet_id == kPlayServerboundMoveStatusOnly;
}

void ReleaseClient(const int fd)
{
    SetStage(fd, SessionStage::Closing);
    Lock lock;
    if (s_client_fd != fd) return;
    s_active_client_fd.store(-1, std::memory_order_release);
    if (s_upstream != nullptr &&
        s_controlled_connection.load(std::memory_order_acquire) == s_upstream) {
        s_upstream->ReleaseTakeoverControl();
    }
    s_controlled_connection.store(nullptr, std::memory_order_release);
    s_client_fd = -1;
    s_login_session = false;
    s_disconnect_requested = false;
    s_client_in_play = false;
    s_replaying = false;
    s_control_active.store(false, std::memory_order_release);
    s_session_stage = SessionStage::Idle;
    std::memset(s_client_username, 0, sizeof(s_client_username));
    std::memset(s_client_peer, 0, sizeof(s_client_peer));
}

bool HandleLogin(const int fd, const std::int32_t protocol)
{
    BeginLoginSession(fd);
    SetStage(fd, SessionStage::LoginStart);
    SetReceiveTimeout(fd, kLoginTimeoutMs);
    if (protocol != mc::kProtocolVersion) {
        SetFailure(fd, "unsupported protocol; Minecraft 1.21.11 (774) required");
        SendLoginDisconnect(fd, "This proxy requires Minecraft 1.21.11");
        return false;
    }

    std::int32_t packet_id = -1;
    Frame payload;
    if (!ReceivePacket(fd, -1, &packet_id, &payload) ||
        packet_id != kLoginServerboundStart) {
        SetFailure(fd, "login start missing, timed out, closed, or invalid");
        return false;
    }
    std::size_t offset = 0;
    std::string username;
    if (!ReadString(payload, &offset, &username, 16) ||
        !ValidUsername(username)) {
        SetFailure(fd, "invalid offline username in login start");
        SendLoginDisconnect(fd, "Invalid offline username");
        return false;
    }
    std::uint8_t uuid[16] = {};
    if (payload.size() - offset >= sizeof(uuid))
        std::memcpy(uuid, payload.data() + offset, sizeof(uuid));

    std::int32_t threshold = -1;
    {
        Lock lock;
        if (s_client_fd != fd) return false;
        if (!UpstreamReadyLocked()) {
            SetFailure(fd, "account 1 world cache is not ready");
            SendLoginDisconnect(fd, "Bot world cache is not ready yet");
            return false;
        }
        s_client_fd = fd;
        std::strncpy(s_client_username, username.c_str(),
                     sizeof(s_client_username) - 1);
        threshold = s_compression_threshold;
    }

    if (threshold >= 0) {
        Frame compression;
        mc::AppendVarInt(compression, threshold);
        if (!SendPacket(fd, -1, kLoginClientboundCompression, compression)) {
            SetFailure(fd, "failed to send compression settings");
            return false;
        }
    }

    Frame success;
    success.insert(success.end(), uuid, uuid + sizeof(uuid));
    mc::AppendString(success, username);
    mc::AppendVarInt(success, 0); // profile properties
    if (!SendPacket(fd, threshold, kLoginClientboundSuccess, success)) {
        SetFailure(fd, "failed to send login success");
        return false;
    }

    SetStage(fd, SessionStage::LoginAcknowledged);
    if (!ReceivePacket(fd, threshold, &packet_id, &payload) ||
        packet_id != kLoginServerboundAcknowledged) {
        SetFailure(fd, "login acknowledged missing, timed out, closed, or invalid");
        return false;
    }
    SetStage(fd, SessionStage::Replay);
    if (!ReplayConfiguration(fd, threshold)) {
        SetFailure(fd, "failed to replay configuration cache");
        return false;
    }

    SetStage(fd, SessionStage::Configuration);
    SetReceiveTimeout(fd, kConfigurationTimeoutMs);
    bool configuration_finished = false;
    while (!configuration_finished) {
        if (!ReceivePacket(fd, threshold, &packet_id, &payload)) {
            SetFailure(fd, "configuration response timed out, closed, or invalid");
            return false;
        }
        configuration_finished =
            packet_id == kConfigServerboundFinish;
    }
    SetStage(fd, SessionStage::Replay);
    if (!ReplayPlay(fd, threshold)) {
        SetFailure(fd, "failed to replay play/world cache");
        return false;
    }

    SetStage(fd, SessionStage::Play);
    SetReceiveTimeout(fd, kPlayTimeoutMs);
    bool movement_armed = false;
    bool discard_post_load_movement = false;
    std::size_t discarded_startup_packets = 0;
    for (;;) {
        errno = 0;
        if (!ReceivePacket(fd, threshold, &packet_id, &payload)) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                SetFailure(fd, "play receive timed out");
            return true;
        }
        mc::MinecraftConnection* upstream = nullptr;
        {
            Lock lock;
            if (fd != s_client_fd || s_upstream == nullptr) return false;
            if (packet_id == kPlayServerboundAcceptTeleport) {
                std::size_t teleport_offset = 0;
                std::int32_t teleport_id = 0;
                if (!ReadVarIntBuffer(payload.data(), payload.size(),
                                      &teleport_offset, &teleport_id) ||
                    teleport_offset != payload.size()) {
                    SetFailure(fd, "invalid teleport confirmation");
                    return false;
                }
                if (teleport_id == kLocalTakeoverTeleportId) {
                    if (!s_control_active.load(std::memory_order_acquire)) {
                        s_control_active.store(true, std::memory_order_release);
                        ESP_LOGI(TAG,
                                 "%s confirmed takeover teleport; waiting for "
                                 "client world load",
                                 s_client_username);
                    }
                    continue;
                }
                if (!s_control_active.load(std::memory_order_acquire)) {
                    // A real upstream teleport cannot have been delegated
                    // before the private initialization teleport was
                    // acknowledged.
                    continue;
                }
            }
            if (!s_control_active.load(std::memory_order_acquire)) {
                continue;
            }
            const bool automatic_reply = IsClientAutomaticReply(packet_id);
            if (!automatic_reply && !movement_armed &&
                packet_id != kPlayServerboundAcceptTeleport) {
                if (packet_id == kPlayServerboundPlayerLoaded) {
                    movement_armed = true;
                    discard_post_load_movement = true;
                    ESP_LOGI(
                        TAG,
                        "%s movement armed after client world load; "
                        "discarded %u startup packets",
                        s_client_username,
                        static_cast<unsigned>(discarded_startup_packets));
                    // The upstream bot already sent Player Loaded during its
                    // original login. Here it is only the downstream readiness
                    // signal and must not be duplicated upstream.
                    continue;
                }
                ++discarded_startup_packets;
                // While the terrain screen is open, vanilla sends TickEnd for
                // up to 30 seconds without sending Player Loaded or ordinary
                // movement. Forwarding those ticks would advance Grim's timer
                // while its movement model is still owned by the paused bot.
                continue;
            }
            if (!automatic_reply && discard_post_load_movement &&
                IsMovementPacket(packet_id)) {
                discard_post_load_movement = false;
                ++discarded_startup_packets;
                ESP_LOGI(TAG,
                         "%s discarded post-load takeover position packet",
                         s_client_username);
                // Vanilla repeats the downstream-only initialization teleport
                // immediately after Player Loaded. Upstream never issued that
                // teleport, so forwarding its airborne flag would make Grim
                // compare a bootstrap response with the grounded bot state.
                continue;
            }
            if (!automatic_reply && FilterAutomaticServerbound(packet_id)) {
                continue;
            }
            upstream = s_upstream;
        }

        // The proxy state lock protects session ownership, not socket I/O.
        // Keeping it held while the serverbound send blocks would also freeze
        // cache/view-center updates and the takeover status endpoint.
        try {
            upstream->ForwardTakeoverPacket(packet_id, payload);
        } catch (const std::exception& error) {
            ESP_LOGW(TAG, "downstream forwarding failed: %s",
                     error.what());
            SetFailure(fd, "failed to forward a play packet upstream");
            return false;
        }
    }
}

void ConfigureClientSocket(const int fd)
{
    const timeval send_timeout{2, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout,
               sizeof(send_timeout));
    const int send_buffer = 64 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &send_buffer,
               sizeof(send_buffer));
    const int keepalive = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive,
               sizeof(keepalive));
    SetReceiveTimeout(fd, kHandshakeTimeoutMs);
}

void HandleConnection(const int fd, const char* address)
{
    ConfigureClientSocket(fd);
    std::int32_t packet_id = -1;
    Frame payload;
    if (!ReceivePacket(fd, -1, &packet_id, &payload) || packet_id != 0) {
        SetFailure(fd, "handshake not received within 1s, closed, or invalid");
        return;
    }

    std::size_t offset = 0;
    std::int32_t protocol = -1;
    std::string host;
    if (!ReadVarIntBuffer(payload.data(), payload.size(), &offset,
                          &protocol) ||
        !ReadString(payload, &offset, &host, 255) ||
        payload.size() - offset < 2) {
        SetFailure(fd, "malformed handshake");
        return;
    }
    offset += 2; // unsigned short port
    std::int32_t next_state = 0;
    if (!ReadVarIntBuffer(payload.data(), payload.size(), &offset,
                          &next_state)) {
        SetFailure(fd, "handshake has no next state");
        return;
    }
    if (next_state == 1) {
        (void)HandleStatus(fd);
        return;
    }
    if (next_state != 2) {
        SetFailure(fd, "unsupported handshake next state");
        return;
    }

    ESP_LOGI(TAG, "downstream login from %s", address);
    (void)HandleLogin(fd, protocol);
}

void ServerTask(void*)
{
    const int listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener < 0) {
        ESP_LOGE(TAG, "listener socket failed");
        vTaskDelete(nullptr);
        return;
    }
    const int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in bind_address{};
    bind_address.sin_family = AF_INET;
    bind_address.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_address.sin_port = htons(CONFIG_MC_TAKEOVER_PORT);
    if (bind(listener, reinterpret_cast<sockaddr*>(&bind_address),
             sizeof(bind_address)) != 0 ||
        listen(listener, 2) != 0) {
        ESP_LOGE(TAG, "failed listening on port %d: errno=%d",
                 CONFIG_MC_TAKEOVER_PORT, errno);
        close(listener);
        vTaskDelete(nullptr);
        return;
    }
    {
        Lock lock;
        s_listener_fd = listener;
        s_listening = true;
    }
    ESP_LOGI(TAG, "takeover proxy listening on 0.0.0.0:%d",
             CONFIG_MC_TAKEOVER_PORT);

    for (;;) {
        sockaddr_in peer{};
        socklen_t peer_length = sizeof(peer);
        const int client = accept(
            listener, reinterpret_cast<sockaddr*>(&peer), &peer_length);
        if (client < 0) {
            if (errno == EINTR) continue;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        char ip[INET_ADDRSTRLEN] = {};
        char address[48] = {};
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        std::snprintf(address, sizeof(address), "%s:%u", ip,
                      static_cast<unsigned>(ntohs(peer.sin_port)));
        BeginSession(client, address);
        try {
            HandleConnection(client, address);
        } catch (const std::exception& error) {
            ESP_LOGW(TAG, "downstream session ended: %s", error.what());
            SetFailure(client, "internal exception in downstream session");
        } catch (...) {
            ESP_LOGW(TAG, "downstream session ended");
            SetFailure(client, "unknown exception in downstream session");
        }
        ReleaseClient(client);
        xSemaphoreTake(s_send_mutex, portMAX_DELAY);
        shutdown(client, SHUT_RDWR);
        close(client);
        xSemaphoreGive(s_send_mutex);
        ESP_LOGI(TAG, "downstream disconnected; bot control restored");
    }
}

} // namespace

void Init()
{
#ifdef CONFIG_MC_TAKEOVER_ENABLE
    s_mutex = xSemaphoreCreateRecursiveMutex();
    configASSERT(s_mutex != nullptr);
    s_send_mutex = xSemaphoreCreateMutex();
    configASSERT(s_send_mutex != nullptr);
    s_outbound_queue =
        xQueueCreate(kOutboundQueueDepth, sizeof(OutboundFrame*));
    configASSERT(s_outbound_queue != nullptr);
#endif
}

void Start()
{
#ifdef CONFIG_MC_TAKEOVER_ENABLE
    const BaseType_t sender_created = xTaskCreate(
        ClientboundSenderTask, "mc_takeover_tx", 6144, nullptr, 7, nullptr);
    configASSERT(sender_created == pdPASS);
    const BaseType_t created = xTaskCreate(
        ServerTask, "mc_takeover", 16384, nullptr, 6, nullptr);
    configASSERT(created == pdPASS);
#endif
}

void AttachUpstream(const std::size_t account,
                    mc::MinecraftConnection* connection)
{
#ifdef CONFIG_MC_TAKEOVER_ENABLE
    if (account != 0 || connection == nullptr) return;
    Lock lock;
    s_upstream = connection;
    s_controlled_connection.store(nullptr, std::memory_order_release);
    ClearAllCachesLocked();
    ESP_LOGI(TAG, "account 0 upstream attached");
#else
    (void)account;
    (void)connection;
#endif
}

void DetachUpstream(const std::size_t account,
                    mc::MinecraftConnection* connection)
{
#ifdef CONFIG_MC_TAKEOVER_ENABLE
    if (account != 0 || connection == nullptr) return;
    Lock lock;
    if (s_upstream != connection) return;
    connection->ReleaseTakeoverControl();
    s_controlled_connection.store(nullptr, std::memory_order_release);
    s_upstream = nullptr;
    s_upstream_play = false;
    if (s_client_fd >= 0) {
        SetFailure(s_client_fd, "account 1 upstream disconnected");
        shutdown(s_client_fd, SHUT_RDWR);
    }
    ClearAllCachesLocked();
    ESP_LOGI(TAG, "account 0 upstream detached");
#else
    (void)account;
    (void)connection;
#endif
}

void OnUpstreamFrame(mc::MinecraftConnection* connection,
                     const mc::ProtocolPhase phase, const Frame& frame,
                     const std::int32_t compression_threshold) noexcept
{
#ifdef CONFIG_MC_TAKEOVER_ENABLE
    try {
        std::uint8_t prefix[kPeekPrefixCapacity] = {};
        std::size_t prefix_length = 0;
        std::int32_t packet_id = -1;
        if (!PeekPacket(frame, compression_threshold, &packet_id, prefix,
                        &prefix_length)) {
            return;
        }

        int client_fd = -1;
        std::uint32_t generation = 0;
        {
            Lock lock;
            if (connection != s_upstream) return;
            s_compression_threshold = compression_threshold;
            if (phase == mc::ProtocolPhase::Configuration) {
                StoreConfigurationLocked(frame, packet_id);
            } else if (phase == mc::ProtocolPhase::Play) {
                StorePlayLocked(frame, packet_id, prefix, prefix_length);
            }

            if (s_client_fd >= 0 && s_client_in_play && !s_replaying &&
                phase == mc::ProtocolPhase::Play &&
                packet_id != kPlayClientboundKeepAlive &&
                packet_id != kPlayClientboundPing &&
                packet_id != kPlayClientboundSetChunkCacheRadius) {
                client_fd = s_client_fd;
                generation = s_session_generation;
            }
        }

        // Clientbound chunk bursts must never perform a blocking socket send
        // on the upstream receive task. Otherwise one slow downstream reader
        // stops KeepAlive processing and cache/view-center updates as well.
        if (client_fd >= 0 &&
            !EnqueueClientboundFrame(client_fd, generation, frame)) {
            ESP_LOGW(TAG,
                     "clientbound queue full (%u bytes); closing downstream",
                     static_cast<unsigned>(
                         s_outbound_queue_bytes.load(std::memory_order_relaxed)));
            FailClientboundSession(
                client_fd, generation,
                "clientbound queue stalled while forwarding world data");
        }
    } catch (const std::bad_alloc&) {
        ESP_LOGW(TAG, "cache allocation failed; dropping takeover frame");
    } catch (...) {
        ESP_LOGW(TAG, "failed processing takeover frame");
    }
#else
    (void)connection;
    (void)phase;
    (void)frame;
    (void)compression_threshold;
#endif
}

bool ForwardAutomaticClientbound(
    mc::MinecraftConnection* connection, const std::int32_t packet_id,
    const Frame& payload) noexcept
{
#ifdef CONFIG_MC_TAKEOVER_ENABLE
    try {
        if (packet_id != kPlayClientboundKeepAlive &&
            packet_id != kPlayClientboundPing) {
            return false;
        }

        int client_fd = -1;
        std::uint32_t generation = 0;
        std::int32_t threshold = -1;
        {
            Lock lock;
            if (connection == nullptr || connection != s_upstream ||
                s_controlled_connection.load(std::memory_order_acquire) !=
                    connection ||
                !s_control_active.load(std::memory_order_acquire) ||
                s_client_fd < 0 || !s_client_in_play || s_replaying) {
                return false;
            }
            client_fd = s_client_fd;
            generation = s_session_generation;
            threshold = s_compression_threshold;
        }

        Frame frame;
        if (!BuildPacketFrame(threshold, packet_id, payload, &frame))
            return false;
        if (EnqueueClientboundFrame(client_fd, generation, frame))
            return true;

        FailClientboundSession(
            client_fd, generation,
            "clientbound automatic packet queue stalled");
        return false;
    } catch (...) {
        return false;
    }
#else
    (void)connection;
    (void)packet_id;
    (void)payload;
    return false;
#endif
}

bool ClientConfirmsTeleport(const mc::MinecraftConnection* connection)
{
#ifdef CONFIG_MC_TAKEOVER_ENABLE
    return connection != nullptr &&
           s_controlled_connection.load(std::memory_order_acquire) ==
               connection &&
           s_control_active.load(std::memory_order_acquire);
#else
    (void)connection;
    return false;
#endif
}

Status GetStatus()
{
    Status status{};
#ifdef CONFIG_MC_TAKEOVER_ENABLE
    Lock lock;
    status.enabled = true;
    status.listening = s_listening;
    status.upstream_ready = UpstreamReadyLocked();
    status.session_connected = s_client_fd >= 0;
    status.client_connected = s_login_session;
    status.control_active =
        s_control_active.load(std::memory_order_acquire);
    std::strncpy(status.username, s_client_username,
                 sizeof(status.username) - 1);
    std::strncpy(status.peer, s_client_peer,
                 sizeof(status.peer) - 1);
    std::strncpy(status.stage, StageName(s_session_stage),
                 sizeof(status.stage) - 1);
    std::strncpy(status.last_error_stage, s_last_error_stage,
                 sizeof(status.last_error_stage) - 1);
    std::strncpy(status.last_error, s_last_error,
                 sizeof(status.last_error) - 1);
    status.has_view_center = s_has_view_center;
    status.view_center_x = s_view_center_x;
    status.view_center_z = s_view_center_z;
    status.view_distance = s_view_distance;
    status.cache_bytes = s_cache_bytes;
    status.config_frames = s_configuration_frames.size();
    status.bootstrap_frames = s_bootstrap_frames.size();
    status.chunks = s_chunks.size();
    status.player_list_frames =
        s_player_list_lifecycle_frames.size() +
        s_player_list_latest_frames.size() +
        s_player_profiles.size();
    status.player_entities = s_player_entities.size();
#endif
    return status;
}

bool DisconnectClient()
{
#ifdef CONFIG_MC_TAKEOVER_ENABLE
    Lock lock;
    if (s_client_fd < 0) return false;
    ESP_LOGI(TAG, "disconnect requested for downstream %s in stage %s",
             s_client_peer[0] ? s_client_peer : "unknown",
             StageName(s_session_stage));
    s_disconnect_requested = true;
    shutdown(s_client_fd, SHUT_RDWR);
    return true;
#else
    return false;
#endif
}

} // namespace takeover_proxy
