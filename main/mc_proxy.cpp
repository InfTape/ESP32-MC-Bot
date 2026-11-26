#include "mc_proxy.hpp"

#if CONFIG_MC_PROXY_ENABLE

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

#include <zlib.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mc_proxy_latency.hpp"
#include "mc_proxy_transport.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace mc_proxy {
namespace {

using mc::AppendDouble;
using mc::AppendFloat;
using mc::AppendInt32;
using mc::AppendString;
using mc::AppendVarInt;
using mc::Bytes;
using mc::ReadInt32;
using mc::ReadVarInt;

constexpr char kTag[] = "mc_proxy";
constexpr std::size_t kConfigBytes = 384 * 1024;
constexpr std::size_t kWorldBytes = 4608 * 1024;
constexpr std::size_t kStateBytes = 128 * 1024;
constexpr std::size_t kBootstrapPacketBytes = 32 * 1024;
constexpr std::size_t kChunkUpdateBytes = 24 * 1024;
constexpr std::size_t kRelayBytes = 512 * 1024;
constexpr std::size_t kInputBytes = 64 * 1024;
constexpr std::size_t kClientPacketBytes = 16 * 1024;
constexpr std::size_t kChunkCount = 625;
constexpr int32_t kReplayRadius = 12;
constexpr int32_t kClientChunkRadius = 16;
constexpr int64_t kSecond = 1000000;

// Protocol 774 clientbound packet IDs used by the replay.
constexpr int kLoginSuccess = 2;
constexpr int kSetCompression = 3;
constexpr int kConfigFinish = 3;
constexpr int kJoinGame = 48;
constexpr int kPosition = 70;
constexpr int kPing = 59;
constexpr int kPingResult = 60;
constexpr int kRespawn = 80;
constexpr int kChunk = 44;
constexpr int kForgetChunk = 37;
constexpr int kChunkBatchStart = 12;
constexpr int kChunkBatchFinish = 11;
constexpr int kGameEvent = 38;
constexpr int kChunkCenter = 92;
constexpr int kChunkRadius = 93;
constexpr int kStartConfiguration = 116;
constexpr int kTransfer = 127;

struct FrameData {
    explicit FrameData(const std::size_t length, const bool is_bundle_delimiter = false)
        : data(static_cast<uint8_t*>(heap_caps_malloc(length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT))),
          size(length),
          bundle_delimiter(is_bundle_delimiter)
    {
        if (!data) throw std::bad_alloc();
    }
    ~FrameData() { free(data); }
    FrameData(const FrameData&) = delete;
    FrameData& operator=(const FrameData&) = delete;
    uint8_t* const data;
    const std::size_t size;
    const bool bundle_delimiter;
};

using Frame = std::shared_ptr<const FrameData>;

Frame SaveFrame(const Bytes& body, bool wire, bool bundle_delimiter = false)
{
    Bytes length;
    if (wire) AppendVarInt(length, static_cast<int32_t>(body.size()));
    auto frame = std::make_shared<FrameData>(length.size() + body.size(), bundle_delimiter);
    if (!length.empty()) std::memcpy(frame->data, length.data(), length.size());
    std::memcpy(frame->data + length.size(), body.data(), body.size());
    return frame;
}

Bytes WireBody(int id, const Bytes& payload, int compression)
{
    Bytes packet;
    AppendVarInt(packet, id);
    packet.insert(packet.end(), payload.begin(), payload.end());
    if (compression < 0) return packet;
    Bytes body;
    if (packet.size() < static_cast<std::size_t>(compression)) {
        AppendVarInt(body, 0);
        body.insert(body.end(), packet.begin(), packet.end());
        return body;
    }
    AppendVarInt(body, static_cast<int32_t>(packet.size()));
    const std::size_t offset = body.size();
    uLongf length = compressBound(static_cast<uLong>(packet.size()));
    body.resize(offset + length);
    if (compress2(body.data() + offset, &length, packet.data(),
                  static_cast<uLong>(packet.size()), Z_DEFAULT_COMPRESSION) != Z_OK)
        throw std::runtime_error("proxy packet compression failed");
    body.resize(offset + length);
    return body;
}

// Inspect only the ID and coordinates. Large chunk payloads stay compressed.
struct Header {
    int id;
    Bytes payload_prefix;
};

class PrefixInflater {
public:
    ~PrefixInflater()
    {
        if (initialized_) inflateEnd(&stream_);
    }

    std::size_t InflatePrefix(const uint8_t* input, const std::size_t input_size,
                              uint8_t* output, const std::size_t output_size)
    {
        std::lock_guard guard(mutex_);
        if (!initialized_) {
            stream_ = {};
            if (inflateInit(&stream_) != Z_OK)
                throw std::runtime_error("proxy inflate initialization failed");
            initialized_ = true;
        } else if (inflateReset(&stream_) != Z_OK) {
            inflateEnd(&stream_);
            initialized_ = false;
            stream_ = {};
            if (inflateInit(&stream_) != Z_OK)
                throw std::runtime_error("proxy inflate initialization failed");
            initialized_ = true;
        }
        stream_.next_in = const_cast<uint8_t*>(input);
        stream_.avail_in = static_cast<uInt>(input_size);
        stream_.next_out = output;
        stream_.avail_out = static_cast<uInt>(output_size);
        const int result = inflate(&stream_, Z_NO_FLUSH);
        if (result != Z_OK && result != Z_STREAM_END)
            throw std::runtime_error("invalid compressed packet prefix");
        return stream_.total_out;
    }

private:
    std::mutex mutex_;
    z_stream stream_{};
    bool initialized_ = false;
};

PrefixInflater s_peek_inflater;

Header Peek(const Bytes& body, const int compression)
{
    constexpr std::size_t limit = 16;
    std::size_t offset = 0;
    const int plain_length = compression < 0 ? 0 : ReadVarInt(body, offset);
    if (plain_length < 0) throw std::runtime_error("negative frame data length");
    Bytes prefix;
    if (plain_length == 0) {
        prefix = mc::CopyPayload(body, offset, std::min(limit, body.size() - offset));
    } else {
        std::array<uint8_t, limit> buffer{};
        const auto produced = s_peek_inflater.InflatePrefix(
            body.data() + offset, body.size() - offset, buffer.data(), buffer.size());
        prefix.assign(buffer.begin(), buffer.begin() + produced);
    }
    offset = 0;
    const int id = ReadVarInt(prefix, offset);
    prefix.erase(prefix.begin(), prefix.begin() + offset);
    return {id, std::move(prefix)};
}

struct BufferedFrames {
    std::deque<Frame> frames;
    std::size_t bytes = 0;

    bool Push(const Frame& frame, std::size_t limit, std::size_t count)
    {
        if (frame->size > limit - bytes || frames.size() >= count) return false;
        frames.push_back(frame);
        bytes += frame->size;
        return true;
    }

    Frame Pop()
    {
        if (frames.empty()) return {};
        Frame frame = std::move(frames.front());
        frames.pop_front();
        bytes -= frame->size;
        return frame;
    }

    void Clear()
    {
        frames.clear();
        bytes = 0;
    }
};

struct Chunk {
    int32_t x, z;
    Frame frame;
    std::size_t update_bytes = 0;
    std::vector<Frame> updates;
};

struct PlayState {
    int packet_id;
    int key;
    Frame frame;
};

enum class ClientPhase { None, Login, Replay, Play };

struct Session {
    std::mutex mutex;
    std::atomic_bool controls{false};
    std::atomic_bool active{false};
    bool bot_connected = false;
    std::size_t default_account = CONFIG_MC_PROXY_ACCOUNT - 1;
    bool current_binding = false;
    bool config_finished = false;
    bool replay_valid = true;
    bool has_position = false;
    bool in_bundle = false;
    bool delivering_bundle = false;
    int32_t center_x = 0, center_z = 0;
    uint32_t world_revision = 0;
    int compression = -1;
    Frame login;
    Frame join;
    Frame respawn;
    std::vector<Frame> configuration;
    std::size_t config_bytes = 0;
    std::deque<Chunk> chunks;
    std::size_t world_bytes = 0;
    std::deque<PlayState> play_state;
    std::size_t state_bytes = 0;
    ClientPhase phase = ClientPhase::None;
    uint32_t client = 0;
    uint32_t next_client = 0;
    std::deque<Frame> replay;
    BufferedFrames priority_output;
    BufferedFrames output;
    BufferedFrames input;
    std::deque<PendingReply> pending_replies;
    std::deque<PendingReply> orphaned_replies;

    void DropClient(bool keep_replies = true)
    {
        phase = ClientPhase::None;
        client = 0;
        controls.store(false);
        active.store(false);
        delivering_bundle = false;
        replay.clear();
        priority_output.Clear();
        output.Clear();
        input.Clear();
        mc_proxy_latency::ClearPending();
        if (!keep_replies) {
            orphaned_replies.clear();
            pending_replies.clear();
        } else if (!pending_replies.empty()) {
            orphaned_replies.swap(pending_replies);
        }
    }

    void ClearPlay()
    {
        join.reset();
        respawn.reset();
        has_position = false;
        in_bundle = false;
        delivering_bundle = false;
        ClearChunks();
        play_state.clear();
        state_bytes = 0;
    }

    void ClearChunks()
    {
        ++world_revision;
        chunks.clear();
        world_bytes = 0;
    }

    void ClearConfig()
    {
        config_finished = false;
        configuration.clear();
        config_bytes = 0;
        ClearPlay();
    }

    const char* ReplayUnavailable() const
    {
        if (!current_binding || !bot_connected || !login) return "Waiting for the upstream account to log in";
        if (!replay_valid) return "The upstream replay is unavailable until the account reconnects";
        if (!config_finished || !join) return "Waiting for the upstream account to enter the world";
        if (!has_position) return "Waiting for the upstream player position";
        if (std::none_of(chunks.begin(), chunks.end(), [&](const Chunk& chunk) {
                return chunk.x == center_x && chunk.z == center_z;
            }))
            return "Waiting for the chunk at the upstream player position";
        return nullptr;
    }

    const char* TakeoverUnavailable() const
    {
        if (phase != ClientPhase::None) return "The account is already in use";
        if (!orphaned_replies.empty()) return "Waiting for the account to finish handing back control";
        return ReplayUnavailable();
    }

    int64_t ChunkDistance(const int32_t x, const int32_t z) const
    {
        if (!has_position) return 0;
        return std::max(std::llabs(static_cast<int64_t>(x) - center_x),
                        std::llabs(static_cast<int64_t>(z) - center_z));
    }

    void ForgetChunk(const int32_t x, const int32_t z)
    {
        const auto found = std::find_if(chunks.begin(), chunks.end(), [&](const Chunk& chunk) {
            return chunk.x == x && chunk.z == z;
        });
        if (found == chunks.end()) return;
        world_bytes -= found->frame->size + found->update_bytes;
        chunks.erase(found);
    }

    void SaveChunk(const int32_t x, const int32_t z, const Frame& frame)
    {
        ForgetChunk(x, z);
        if (frame->size > kWorldBytes) return;
        const int64_t distance = ChunkDistance(x, z);
        while (chunks.size() >= kChunkCount || world_bytes + frame->size > kWorldBytes) {
            const auto victim = std::max_element(chunks.begin(), chunks.end(), [&](const Chunk& a, const Chunk& b) {
                return ChunkDistance(a.x, a.z) < ChunkDistance(b.x, b.z);
            });
            // Distant arrivals must never evict the chunk under the player.
            if (distance > ChunkDistance(victim->x, victim->z)) return;
            world_bytes -= victim->frame->size + victim->update_bytes;
            chunks.erase(victim);
        }
        chunks.push_back({x, z, frame, 0, {}});
        world_bytes += frame->size;
    }

    void SaveChunkUpdate(const int32_t x, const int32_t z, const Bytes& frame)
    {
        const auto found = std::find_if(chunks.begin(), chunks.end(), [&](const Chunk& chunk) {
            return chunk.x == x && chunk.z == z;
        });
        if (found == chunks.end()) return;
        const std::size_t estimate = frame.size() + 5;
        if (estimate > kChunkUpdateBytes) return;
        while (!found->updates.empty() &&
               (estimate > kChunkUpdateBytes - found->update_bytes ||
                estimate > kWorldBytes - world_bytes || found->updates.size() >= 32)) {
            const std::size_t bytes = found->updates.front()->size;
            found->update_bytes -= bytes;
            world_bytes -= bytes;
            found->updates.erase(found->updates.begin());
        }
        if (estimate > kWorldBytes - world_bytes) return;
        Frame saved = SaveFrame(frame, true);
        found->updates.push_back(saved);
        found->update_bytes += saved->size;
        world_bytes += saved->size;
    }

    void SavePlayState(int id, int key, const Frame& frame)
    {
        if (frame->size > kStateBytes) return;
        auto it = play_state.begin();
        while (it != play_state.end()) {
            // A window-zero full update supersedes its older slot deltas.
            if ((it->packet_id == id && it->key == key) ||
                (id == 18 && (it->packet_id == 20 || it->packet_id == 106))) {
                state_bytes -= it->frame->size;
                it = play_state.erase(it);
            } else {
                ++it;
            }
        }
        while (play_state.size() >= 112 || state_bytes + frame->size > kStateBytes) {
            state_bytes -= play_state.front().frame->size;
            play_state.pop_front();
        }
        play_state.push_back({id, key, frame});
        state_bytes += frame->size;
    }
};

Session s;
std::atomic_bool s_listening{false};

bool ConfigPacket(int id)
{
    return id == 1 || id == 7 || id == 12 || id == 13;
}

int32_t SignedBits(uint64_t value, unsigned bits)
{
    const uint64_t modulus = uint64_t{1} << bits;
    value &= modulus - 1;
    return static_cast<int32_t>(static_cast<int64_t>(value) -
        ((value & (modulus >> 1)) ? static_cast<int64_t>(modulus) : 0));
}

int32_t BlockToChunk(int32_t value)
{
    return value / 16 - (value % 16 < 0 ? 1 : 0);
}

bool ChunkUpdatePosition(const Header& header, int32_t& x, int32_t& z)
{
    if (header.id == 47 /* Light Update */) {
        std::size_t offset = 0;
        x = ReadVarInt(header.payload_prefix, offset);
        z = ReadVarInt(header.payload_prefix, offset);
        return true;
    }
    if (header.id != 6 && header.id != 8 && header.id != 82) return false;
    const auto packed = static_cast<uint64_t>(mc::ReadInt64(header.payload_prefix, 0));
    if (header.id == 82 /* Section Blocks Update */) {
        x = SignedBits(packed >> 42, 22);
        z = SignedBits(packed >> 20, 22);
    } else {
        x = BlockToChunk(SignedBits(packed >> 38, 26));
        z = BlockToChunk(SignedBits(packed >> 12, 26));
    }
    return true;
}

int ReplayKey(const Header& header)
{
    const Bytes& prefix = header.payload_prefix;
    std::size_t offset = 0;
    switch (header.id) {
    case 18: // Player inventory, window zero only.
        return ReadVarInt(prefix, offset) == 0 ? 0 : -1;
    case 20: // Player inventory slot update.
        if (ReadVarInt(prefix, offset) != 0) return -1;
        (void)ReadVarInt(prefix, offset);
        return mc::ReadInt16(prefix, offset);
    case 106:
        return ReadVarInt(prefix, offset);
    case kGameEvent:
        // Store gamemode changes. The initial chunk-loading event is generated locally.
        return !prefix.empty() && prefix.front() == 3 ? 0 : -1;
    case 10: case 16: case 42: case 62: case 93: case 95: case 101:
    case 102: case 103: case 109: case 111: case 110: case 112: case 113: case 120:
        return 0;
    default:
        return -1;
    }
}

struct Reservation {
    uint32_t id = 0;
    int compression = -1;
    Frame login;
    std::vector<Frame> configuration;

    ~Reservation()
    {
        if (!id) return;
        std::lock_guard lock(s.mutex);
        if (s.client == id) s.DropClient();
    }

    const char* Acquire()
    {
        std::lock_guard lock(s.mutex);
        if (const char* reason = s.TakeoverUnavailable()) return reason;
        compression = s.compression;
        login = s.login;
        configuration = s.configuration;
        if (++s.next_client == 0) ++s.next_client;
        id = s.next_client;
        s.client = id;
        s.phase = ClientPhase::Login;
        return nullptr;
    }
    bool Valid() const
    {
        std::lock_guard lock(s.mutex);
        return s.client == id;
    }
    bool RequestPlay() const
    {
        std::lock_guard lock(s.mutex);
        if (s.client != id || s.ReplayUnavailable()) return false;
        s.phase = ClientPhase::Replay;
        s.active.store(true);
        return true;
    }
    Frame TakeOutput() const
    {
        std::lock_guard lock(s.mutex);
        if (s.client != id) return {};
        if (!s.replay.empty()) {
            Frame frame = std::move(s.replay.front());
            s.replay.pop_front();
            return frame;
        }
        if (!s.delivering_bundle) {
            if (Frame urgent = s.priority_output.Pop()) return urgent;
        }
        Frame frame = s.output.Pop();
        if (frame && frame->bundle_delimiter)
            s.delivering_bundle = !s.delivering_bundle;
        return frame;
    }
    bool Submit(const Bytes& packet) const
    {
        std::lock_guard lock(s.mutex);
        if (s.client != id || s.phase != ClientPhase::Play) return false;
        if (s.input.Push(SaveFrame(packet, false), kInputBytes, 96)) return true;
        s.DropClient();
        return false;
    }
};

struct Socket {
    const int fd;
    explicit Socket(int fd) : fd(fd) {}
    ~Socket() { if (fd >= 0) close(fd); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
};

struct ListenerArgs {
    int fd;
    uint32_t allowed;
};

bool WouldBlock()
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

bool Wait(int fd, bool write, int64_t deadline)
{
    while (esp_timer_get_time() < deadline) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        timeval timeout{0, 25000};
        const int ready = select(fd + 1, write ? nullptr : &fds, write ? &fds : nullptr, nullptr, &timeout);
        if (ready > 0) return true;
        if (ready < 0 && errno != EINTR) break;
    }
    return false;
}

void Write(int fd, const Frame& frame, int64_t deadline)
{
    std::size_t sent = 0;
    while (sent < frame->size && Wait(fd, true, deadline)) {
        const int n = send(fd, frame->data + sent, frame->size - sent, MSG_DONTWAIT);
        if (n > 0) sent += n;
        else if (n == 0 || !WouldBlock()) break;
    }
    if (sent != frame->size) throw std::runtime_error("client write timed out");
}

void Send(int fd, int id, const Bytes& payload, int compression, int64_t deadline)
{
    Write(fd, SaveFrame(WireBody(id, payload, compression), true), deadline);
}

class Reader {
public:
    // Bound both complete packets and the temporary uncompressed body.
    bool Feed(uint8_t byte)
    {
        if (remaining_ > 0) {
            frame_.push_back(byte);
            return --remaining_ == 0;
        }
        length_ |= static_cast<uint32_t>(byte & 0x7f) << (7 * prefix_);
        if (++prefix_ > 3 || length_ > kClientPacketBytes)
            throw std::runtime_error("client packet exceeds limit");
        if ((byte & 0x80) != 0) return false;
        if (length_ == 0) throw std::runtime_error("empty client packet");
        remaining_ = length_;
        frame_.clear();
        frame_.reserve(length_);
        return false;
    }

    Bytes Finish(int compression)
    {
        prefix_ = 0;
        length_ = 0;
        if (compression < 0) return std::move(frame_);
        std::size_t offset = 0;
        const int length = ReadVarInt(frame_, offset);
        if (length == 0) return mc::CopyPayload(frame_, offset, frame_.size() - offset);
        if (length < compression || static_cast<std::size_t>(length) > kClientPacketBytes)
            throw std::runtime_error("invalid compressed client length");
        Bytes plain(static_cast<std::size_t>(length));
        uLongf actual = plain.size();
        if (uncompress(plain.data(), &actual, frame_.data() + offset, frame_.size() - offset) != Z_OK ||
            actual != plain.size())
            throw std::runtime_error("invalid compressed client frame");
        return plain;
    }

private:
    unsigned prefix_ = 0;
    uint32_t length_ = 0;
    uint32_t remaining_ = 0;
    Bytes frame_;
};

Bytes Read(int fd, int compression, int64_t deadline)
{
    Reader reader;
    while (Wait(fd, false, deadline)) {
        uint8_t byte;
        const int n = recv(fd, &byte, 1, MSG_DONTWAIT);
        if (n == 1) {
            if (reader.Feed(byte)) return reader.Finish(compression);
        } else if (n == 0 || !WouldBlock()) {
            break;
        }
    }
    throw std::runtime_error("client handshake ended or timed out");
}

std::size_t SkipString(const Bytes& packet, std::size_t& offset, const std::size_t max)
{
    const int length = ReadVarInt(packet, offset);
    if (length < 0 || static_cast<std::size_t>(length) > max ||
        static_cast<std::size_t>(length) > packet.size() - offset)
        throw std::runtime_error("invalid client string");
    offset += static_cast<std::size_t>(length);
    return static_cast<std::size_t>(length);
}

void Status(int fd, int64_t deadline)
{
    const Bytes request = Read(fd, -1, deadline);
    if (request != Bytes{0}) return;
    const char* reason;
    {
        std::lock_guard lock(s.mutex);
        reason = s.TakeoverUnavailable();
    }
    Bytes reply;
    std::string json = R"({"version":{"name":"1.21.11","protocol":774},"players":{"max":1,"online":0},"description":{"text":"ESP32-MC-Bot: )";
    json += reason ? reason : "ready for takeover";
    json += R"("}})";
    AppendString(reply, json);
    Send(fd, 0, reply, -1, deadline);
    const Bytes ping = Read(fd, -1, deadline);
    if (ping.size() == 9 && ping.front() == 1)
        Send(fd, 1, mc::CopyPayload(ping, 1, 8), -1, deadline);
}

void Reject(int fd, const char* reason, int64_t deadline)
{
    Bytes body;
    AppendString(body, std::string(R"({"text":")") + reason + R"("})");
    Send(fd, 0, body, -1, deadline);
}

void Relay(int fd, int compression, const Reservation& reservation)
{
    Reader reader;
    std::array<uint8_t, 2048> buffer{};
    Frame outgoing;
    std::size_t sent = 0;
    int64_t deadline = esp_timer_get_time() + 12 * kSecond;
    bool synchronized = false;
    while (reservation.Valid()) {
        if (!outgoing) {
            outgoing = reservation.TakeOutput();
            sent = 0;
        }
        fd_set read_set, write_set;
        FD_ZERO(&read_set);
        FD_ZERO(&write_set);
        FD_SET(fd, &read_set);
        if (outgoing) FD_SET(fd, &write_set);
        timeval timeout{0, 2000};
        const int ready = select(fd + 1, &read_set, &write_set, nullptr, &timeout);
        if (ready < 0 && errno != EINTR) return;
        if (ready > 0 && FD_ISSET(fd, &write_set)) {
            for (int burst = 0; burst < 16 && outgoing; ++burst) {
                const int n = send(fd, outgoing->data + sent, outgoing->size - sent, MSG_DONTWAIT);
                if (n > 0) {
                    sent += n;
                    deadline = esp_timer_get_time() + 12 * kSecond;
                    if (sent < outgoing->size) break;
                    outgoing = reservation.TakeOutput();
                    sent = 0;
                } else if (n == 0 || !WouldBlock()) {
                    return;
                } else {
                    break;
                }
            }
        }
        if ((!synchronized || outgoing) && esp_timer_get_time() >= deadline)
            throw std::runtime_error("client did not finish replay");
        if (ready <= 0 || !FD_ISSET(fd, &read_set)) continue;
        const int n = recv(fd, buffer.data(), buffer.size(), MSG_DONTWAIT);
        if (n <= 0) {
            if (n == 0 || !WouldBlock()) return;
            continue;
        }
        for (int i = 0; i < n; ++i) {
            if (!reader.Feed(buffer[i])) continue;
            const Bytes packet = reader.Finish(compression);
            std::size_t offset = 0;
            const int id = ReadVarInt(packet, offset);
            if (id == 0 && !synchronized) {
                // Only the initial position replay is a proxy-generated teleport.
                if (ReadVarInt(packet, offset) == 0 && offset == packet.size())
                    synchronized = true;
                continue;
            }
            if (!synchronized || id < 0 || id > 65) continue;
            switch (id) {
            case 9:  // Chat session key belongs to the downstream account.
            case 10: // Chunk batch receipt is handled by the bot.
            case 13: // Keep the upstream render distance low.
            case 15: // Reconfiguration is handled independently.
            case 20: // The bot does not share upstream cookies.
            case 27: // KeepAlive
            case 43: // Player Loaded
                continue;
            default:
                if (!reservation.Submit(packet)) return;
            }
        }
    }
}

void HandleClient(const int fd)
{
    const auto deadline = esp_timer_get_time() + 10 * kSecond;
    const Bytes handshake = Read(fd, -1, deadline);
    std::size_t offset = 0;
    if (ReadVarInt(handshake, offset) != 0) return;
    const int version = ReadVarInt(handshake, offset);
    (void)SkipString(handshake, offset, 255);
    if (handshake.size() - offset < 3) return;
    offset += 2; // server port
    const int purpose = ReadVarInt(handshake, offset);
    if (offset != handshake.size()) return;
    if (purpose == 1) {
        Status(fd, deadline);
        return;
    }
    if (purpose != 2) return;

    const Bytes start = Read(fd, -1, deadline);
    offset = 0;
    if (ReadVarInt(start, offset) != 0 || !SkipString(start, offset, 16) ||
        start.size() - offset != 16) return;
    if (version != mc::kProtocolVersion) {
        Reject(fd, "Use Minecraft Java 1.21.11", deadline);
        return;
    }

    Reservation reservation;
    if (const char* reason = reservation.Acquire()) {
        Reject(fd, reason, deadline);
        return;
    }
    const int compression = reservation.compression;
    if (compression >= 0) {
        Bytes threshold;
        AppendVarInt(threshold, compression);
        Send(fd, kSetCompression, threshold, -1, deadline);
    }
    Write(fd, reservation.login, deadline);
    if (Read(fd, compression, deadline) != Bytes{3}) return;
    for (const auto& frame : reservation.configuration) {
        if (!reservation.Valid()) return;
        Write(fd, frame, deadline);
    }
    reservation.configuration.clear();
    reservation.login.reset();
    Send(fd, kConfigFinish, {}, compression, deadline);
    for (;;) {
        if (!reservation.Valid()) return;
        const Bytes reply = Read(fd, compression, deadline);
        if (reply == Bytes{3}) break;
    }
    if (!reservation.RequestPlay()) return;
    ESP_LOGI(kTag, "Minecraft client entered configuration replay");
    Relay(fd, compression, reservation);
    ESP_LOGI(kTag, "Minecraft client detached");
}

void Listen(void* arg)
{
    std::unique_ptr<ListenerArgs> args(static_cast<ListenerArgs*>(arg));
    const Socket listener(args->fd);
    const uint32_t allowed = args->allowed;
    args.reset();
    for (;;) {
        sockaddr_in remote{};
        socklen_t size = sizeof(remote);
        const Socket client(accept(listener.fd, reinterpret_cast<sockaddr*>(&remote), &size));
        if (client.fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (remote.sin_addr.s_addr != allowed) continue;
        int nodelay = 1;
        setsockopt(client.fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        try {
            HandleClient(client.fd);
        } catch (const std::exception& error) {
            ESP_LOGI(kTag, "Client session ended: %s", error.what());
        }
    }
}

} // namespace

void Start(const std::string& device_ip)
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(CONFIG_MC_PROXY_PORT);
    in_addr allowed{};
    if (inet_pton(AF_INET, device_ip.c_str(), &address.sin_addr) != 1 ||
        inet_pton(AF_INET, CONFIG_MC_PROXY_CLIENT_IPV4, &allowed) != 1 ||
        allowed.s_addr == INADDR_ANY || allowed.s_addr == INADDR_BROADCAST ||
        heap_caps_get_total_size(MALLOC_CAP_SPIRAM) < 2 * 1024 * 1024) {
        ESP_LOGW(kTag, "Proxy requires PSRAM and a valid allowed IPv4 address");
        return;
    }

    const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        ESP_LOGE(kTag, "Unable to create proxy socket");
        return;
    }
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        listen(fd, 1) != 0) {
        ESP_LOGE(kTag, "Unable to listen on %s:%d (errno=%d)", device_ip.c_str(), CONFIG_MC_PROXY_PORT, errno);
        close(fd);
        return;
    }
    auto* args = new (std::nothrow) ListenerArgs{fd, allowed.s_addr};
    if (!args || xTaskCreate(Listen, "mc_proxy", 8192, args, 5, nullptr) != pdPASS) {
        delete args;
        close(fd);
        ESP_LOGE(kTag, "Unable to start proxy task");
        return;
    }
    s_listening = true;
    if (!mc_proxy_latency::Start())
        ESP_LOGW(kTag, "Insufficient PSRAM for proxy latency diagnostics");
    ESP_LOGI(kTag, "Minecraft proxy listening on %s:%d, account %u",
             device_ip.c_str(), CONFIG_MC_PROXY_PORT, static_cast<unsigned>(DefaultAccount() + 1));
}

bool Available()
{
    return s_listening.load();
}

std::size_t DefaultAccount()
{
    const std::lock_guard lock(s.mutex);
    return s.default_account;
}

void SetDefaultAccount(const std::size_t account)
{
    const std::lock_guard lock(s.mutex);
    if (s.default_account == account) return;
    s.default_account = account;
    s.current_binding = false;
    s.DropClient();
    s.ClearConfig();
    s.login.reset();
}

bool ForAccount(std::size_t account)
{
    return Available() && account == DefaultAccount();
}

bool GetChunkMap(std::size_t account, ChunkMap& map)
{
    std::lock_guard lock(s.mutex);
    if (!Available() || account != s.default_account || !s.current_binding || !s.has_position)
        return false;
    map = {s.center_x, s.center_z, s.world_revision, {}};
    for (const auto& chunk : s.chunks) {
        if (s.ChunkDistance(chunk.x, chunk.z) > mc::kViewDistance) continue;
        const int x = chunk.x - map.x + mc::kViewDistance;
        const int z = chunk.z - map.z + mc::kViewDistance;
        map.cached[z * kMapDiameter + x] = true;
    }
    return true;
}

MapChunkResult ReadMapChunk(std::size_t account, uint32_t world, int32_t x,
                            int32_t z, int& y0, std::span<uint16_t> states)
{
    Frame frame;
    int compression;
    {
        std::lock_guard lock(s.mutex);
        if (!Available() || account != s.default_account || !s.current_binding ||
            world != s.world_revision || !s.has_position ||
            s.ChunkDistance(x, z) > mc::kViewDistance)
            return MapChunkResult::Missing;
        const auto chunk = std::find_if(s.chunks.begin(), s.chunks.end(), [&](const Chunk& c) {
            return c.x == x && c.z == z;
        });
        if (chunk == s.chunks.end()) return MapChunkResult::Missing;
        frame = chunk->frame;
        compression = s.compression;
    }

    // Hold only this chunk alive. Inflate outside the relay mutex, in PSRAM.
    try {
        auto body = std::span<const uint8_t>(frame->data, frame->size);
        std::size_t offset = 0;
        ReadVarInt(body, offset);  // wire length
        const int length = compression < 0 ? 0 : ReadVarInt(body, offset);
        if (length < 0 || length > CONFIG_MC_MAX_FRAME_LENGTH)
            return MapChunkResult::Invalid;
        body = body.subspan(offset);
        std::unique_ptr<uint8_t, decltype(&free)> plain(nullptr, &free);
        if (length > 0) {
            plain.reset(static_cast<uint8_t*>(
                heap_caps_malloc(length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
            if (!plain) return MapChunkResult::NoMemory;
            uLongf size = length;
            const int result = uncompress(plain.get(), &size, body.data(), body.size());
            if (result == Z_MEM_ERROR) return MapChunkResult::NoMemory;
            if (result != Z_OK || size != static_cast<uLongf>(length))
                return MapChunkResult::Invalid;
            body = {plain.get(), size};
        }
        offset = 0;
        if (ReadVarInt(body, offset) != kChunk ||
            !mc::DecodeChunkSlab(body.subspan(offset), y0, states))
            return MapChunkResult::Invalid;
        const std::lock_guard lock(s.mutex);
        return world == s.world_revision ? MapChunkResult::Ok : MapChunkResult::Missing;
    } catch (const std::exception&) {
        return MapChunkResult::Invalid;
    }
}

void UpstreamStarted(const std::size_t account)
{
    std::lock_guard lock(s.mutex);
    s.bot_connected = true;
    s.current_binding = account == s.default_account;
    s.replay_valid = true;
}

void UpstreamEnded()
{
    std::lock_guard lock(s.mutex);
    s.DropClient(false);
    s.ClearConfig();
    s.login.reset();
    s.compression = -1;
    s.bot_connected = false;
    s.current_binding = false;
}

void FrameDropped()
{
    std::lock_guard lock(s.mutex);
    s.DropClient();
    s.replay_valid = false;
}

ObservedFrame ObserveFrame(Stage stage, int32_t compression, const Bytes& frame, int64_t arrived_us)
{
    ObservedFrame observed{};
    try {
        const Header header = Peek(frame, compression);
        const int id = header.id;
        observed.packet_id = id;
        if (stage == Stage::Play && id == kChunk && header.payload_prefix.size() >= 8) {
            observed.chunk_x = ReadInt32(header.payload_prefix, 0);
            observed.chunk_z = ReadInt32(header.payload_prefix, 4);
            observed.has_chunk_coords = true;
        }
        if (stage == Stage::Play && id == kChunk)
            mc_proxy_transport::RecordChunk(frame.size(), arrived_us);
        if (stage == Stage::Play && id == kPingResult && header.payload_prefix.size() == 8)
            mc_proxy_latency::Received(mc::ReadInt64(header.payload_prefix, 0), arrived_us);
        std::lock_guard lock(s.mutex);
        if (!s.current_binding) return observed;
        s.compression = compression;
        if (stage == Stage::Login) {
            if (id == kLoginSuccess && frame.size() <= kBootstrapPacketBytes)
                s.login = SaveFrame(frame, true);
            return observed;
        }
        if (stage == Stage::Configuration) {
            if (id == kConfigFinish) {
                s.config_finished = true;
            } else if (s.replay_valid && ConfigPacket(id)) {
                if (frame.size() + 5 > kConfigBytes - s.config_bytes ||
                    s.configuration.size() >= 128) {
                    s.replay_valid = false;
                    s.configuration.clear();
                    ESP_LOGW(kTag, "Upstream configuration exceeded proxy replay budget");
                } else {
                    Frame saved = SaveFrame(frame, true);
                    s.config_bytes += saved->size;
                    s.configuration.push_back(std::move(saved));
                }
            }
            return observed;
        }

        if (id == kStartConfiguration || id == kTransfer) {
            s.DropClient(false);
            s.ClearConfig();
            s.replay_valid = id == kStartConfiguration;
            return observed;
        }
        if (id == 0) s.in_bundle = !s.in_bundle;

        if (id == kJoinGame) {
            if (s.phase != ClientPhase::None) s.DropClient(false);
            s.ClearPlay();
            if (frame.size() <= kBootstrapPacketBytes) s.join = SaveFrame(frame, true);
        } else if (id == kRespawn) {
            if (frame.size() <= kBootstrapPacketBytes) {
                s.respawn = SaveFrame(frame, true);
            } else {
                s.replay_valid = false;
            }
            s.ClearChunks();
            s.has_position = false;
        } else if (id == kForgetChunk) {
            s.ForgetChunk(ReadInt32(header.payload_prefix, 4), ReadInt32(header.payload_prefix, 0));
        }

        const int key = ReplayKey(header);
        const bool cache_chunk = id == kChunk && frame.size() + 5 <= kWorldBytes;
        if (id == kChunk && !cache_chunk)
            s.ForgetChunk(ReadInt32(header.payload_prefix, 0), ReadInt32(header.payload_prefix, 4));
        const bool cache_state = key >= 0 && frame.size() + 5 <= kStateBytes;
        int32_t x = 0, z = 0;
        if (ChunkUpdatePosition(header, x, z)) s.SaveChunkUpdate(x, z, frame);
        const bool is_live = s.phase == ClientPhase::Play && id != 21 && id != 118;
        if (is_live && frame.size() + 5 > kRelayBytes) {
            ESP_LOGW(kTag, "Client detached because a frame exceeded the relay budget");
            s.DropClient();
        }
        const bool needs_reply = id == kPing || id == kPosition;
        if (needs_reply && s.phase == ClientPhase::Play && s.pending_replies.size() >= 192) {
            ESP_LOGW(kTag, "Minecraft client has too many unanswered server packets");
            s.DropClient();
        }
        if (!cache_chunk && !cache_state && (!is_live || s.phase != ClientPhase::Play)) return observed;
        Frame saved = SaveFrame(frame, true, id == 0);
        if (cache_chunk) {
            s.SaveChunk(ReadInt32(header.payload_prefix, 0), ReadInt32(header.payload_prefix, 4), saved);
        } else if (cache_state) {
            s.SavePlayState(id, key, saved);
        }
        if (s.phase == ClientPhase::Play && is_live) {
            const bool urgent = id == kPingResult && !s.in_bundle;
            const bool pushed = urgent
                ? (saved->size <= kRelayBytes - s.output.bytes &&
                   s.priority_output.Push(saved, kRelayBytes - s.output.bytes, 64))
                : (saved->size <= kRelayBytes - s.priority_output.bytes &&
                   s.output.Push(saved, kRelayBytes - s.priority_output.bytes, 2048));
            if (!pushed) {
                ESP_LOGW(kTag, "Slow Minecraft client exceeded relay queue");
                s.DropClient();
            } else if (needs_reply) {
                std::size_t offset = 0;
                s.pending_replies.push_back(id == kPing
                    ? PendingReply{ReplyKind::Pong, ReadInt32(header.payload_prefix, 0)}
                    : PendingReply{ReplyKind::Teleport, ReadVarInt(header.payload_prefix, offset)});
                observed.proxy_reply = true;
                return observed;
            }
        }
    } catch (const std::exception& error) {
        ESP_LOGW(kTag, "Packet replay invalidated: %s", error.what());
        FrameDropped();
    }
    return observed;
}

void TrackPosition(double x, double z)
{
    std::lock_guard lock(s.mutex);
    s.has_position = std::isfinite(x) && std::isfinite(z) &&
                     std::abs(x) <= 3.0e7 && std::abs(z) <= 3.0e7;
    if (s.has_position) {
        s.center_x = static_cast<int32_t>(std::floor(x / 16.0));
        s.center_z = static_cast<int32_t>(std::floor(z / 16.0));
    }
}

bool ClientControls()
{
    return s.controls.load();
}

bool ClientActive()
{
    return s.active.load();
}

float DesiredChunksPerTick()
{
    std::lock_guard lock(s.mutex);
    if (s.output.bytes >= 256 * 1024) return 0.5F;
    if (s.output.bytes >= 96 * 1024) return 2.0F;
    return 25.0F;
}

bool ReplayRequested()
{
    std::lock_guard lock(s.mutex);
    return s.phase == ClientPhase::Replay && !s.in_bundle;
}

void BeginPlay(const Position& position)
{
    std::lock_guard lock(s.mutex);
    if (s.phase != ClientPhase::Replay || s.in_bundle) return;
    if (s.ReplayUnavailable() || !std::isfinite(position.y) ||
        !std::isfinite(position.yaw) || !std::isfinite(position.pitch)) {
        s.DropClient();
        return;
    }
    const int32_t cx = s.center_x;
    const int32_t cz = s.center_z;
    try {
        const int compression = s.compression;
        auto append = [&](int id, const Bytes& payload = {}) {
            s.replay.push_back(SaveFrame(WireBody(id, payload, compression), true));
        };
        s.replay.push_back(s.join);
        if (s.respawn) s.replay.push_back(s.respawn);
        for (const auto& entry : s.play_state) s.replay.push_back(entry.frame);
        Bytes radius;
        AppendVarInt(radius, kClientChunkRadius);
        append(kChunkRadius, radius);
        Bytes center;
        AppendVarInt(center, cx);
        AppendVarInt(center, cz);
        append(kChunkCenter, center);
        Bytes spawn;
        AppendVarInt(spawn, 0); // Synthetic teleport ID, acknowledged locally.
        AppendDouble(spawn, position.x);
        AppendDouble(spawn, position.y);
        AppendDouble(spawn, position.z);
        for (int axis = 0; axis < 3; ++axis) AppendDouble(spawn, 0.0);
        AppendFloat(spawn, position.yaw);
        AppendFloat(spawn, position.pitch);
        AppendInt32(spawn, 0); // Absolute axes.
        append(kPosition, spawn);
        Bytes loading{13}; // Begin waiting for level chunks.
        AppendFloat(loading, 0.0F);
        append(kGameEvent, loading);
        append(kChunkBatchStart);
        auto dist = [&](const Chunk& chunk) {
            return std::max(std::llabs(static_cast<int64_t>(chunk.x) - cx),
                            std::llabs(static_cast<int64_t>(chunk.z) - cz));
        };
        std::vector<const Chunk*> ordered;
        ordered.reserve(s.chunks.size());
        for (const auto& chunk : s.chunks) {
            if (dist(chunk) <= kReplayRadius)
                ordered.push_back(&chunk);
        }
        std::stable_sort(ordered.begin(), ordered.end(), [&](const Chunk* a, const Chunk* b) {
            return dist(*a) < dist(*b);
        });
        for (const Chunk* chunk : ordered)
            s.replay.push_back(chunk->frame);
        const int32_t count = static_cast<int32_t>(ordered.size());
        Bytes batch;
        AppendVarInt(batch, count);
        append(kChunkBatchFinish, batch);
        for (const Chunk* chunk : ordered) {
            s.replay.insert(s.replay.end(), chunk->updates.begin(), chunk->updates.end());
        }
        s.phase = ClientPhase::Play;
        s.controls.store(true);
        ESP_LOGI(kTag, "Replaying %" PRId32 " chunks to Minecraft client", count);
    } catch (const std::exception& error) {
        ESP_LOGW(kTag, "Unable to replay Minecraft state: %s", error.what());
        s.DropClient();
    }
}

bool NextClientPacket(Bytes& packet)
{
    std::lock_guard lock(s.mutex);
    Frame frame = s.input.Pop();
    if (!frame) return false;
    try {
        packet.assign(frame->data, frame->data + frame->size);
    } catch (const std::bad_alloc&) {
        s.DropClient();
        return false;
    }
    return true;
}

bool AcceptClientReply(ReplyKind kind, int32_t id)
{
    std::lock_guard lock(s.mutex);
    const auto found = std::find_if(s.pending_replies.begin(), s.pending_replies.end(), [&](const PendingReply& reply) {
        return reply.kind == kind && reply.id == id;
    });
    if (found == s.pending_replies.end()) return false;
    s.pending_replies.erase(found);
    return true;
}

bool ClientTeleportPending()
{
    std::lock_guard lock(s.mutex);
    return std::any_of(s.pending_replies.begin(), s.pending_replies.end(), [](const PendingReply& reply) {
        return reply.kind == ReplyKind::Teleport;
    });
}

bool NextOrphanedReply(PendingReply& reply)
{
    std::lock_guard lock(s.mutex);
    if (s.orphaned_replies.empty()) return false;
    reply = s.orphaned_replies.front();
    s.orphaned_replies.pop_front();
    return true;
}

} // namespace mc_proxy

#endif // CONFIG_MC_PROXY_ENABLE
