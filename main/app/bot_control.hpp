#pragma once
// bot_control.hpp ── 多连接线程安全运行时控制门面与 20 Hz 移动队列

#include <cstddef>
#include <cstdint>
#include <string>

#include "app/app_limits.hpp"
#include "app/movement_physics.hpp"
#include "protocol/mc_connection.hpp"

namespace bot_control {

inline constexpr std::size_t kMaxAccounts = app::kMaxAccounts;
inline constexpr double kMaxWalkDistance = bot_physics::kMaxWalkDistance;

enum class SendResult {
    Ok,
    NotConnected,
    NotInPlay,
    SendFailed,
    Busy,
    NoPosition,
    NoTarget,
};

struct Status {
    bool          connected;
    const char*   state;
    const char*   action;
    bool          has_pos;
    double        x, y, z;
    std::size_t   entities;
    std::uint64_t rx_bytes;
    std::uint64_t keepalives;
    std::uint64_t pings;
    std::string   rank;
};

void Init();
void SetActiveConn(std::size_t account, mc::MinecraftConnection* conn);
void ClearActiveConn(std::size_t account);

class ConnRegistration {
public:
    ConnRegistration(std::size_t account, mc::MinecraftConnection* conn)
        : account_(account) { SetActiveConn(account_, conn); }
    ~ConnRegistration() { ClearActiveConn(account_); }
    ConnRegistration(const ConnRegistration&) = delete;
    ConnRegistration& operator=(const ConnRegistration&) = delete;
private:
    std::size_t account_;
};

SendResult Say(const std::string& text, std::size_t account = 0);
SendResult Command(const std::string& text, std::size_t account = 0);
bool RequestReconnect(std::size_t account = 0);
Status GetStatus(std::size_t account = 0);

SendResult Jump(std::size_t account = 0);
SendResult Walk(double dx, double dz, std::size_t account = 0);
SendResult UseItem(std::size_t account = 0);
SendResult UseOnBlock(std::int32_t x, std::int32_t y, std::int32_t z,
                      std::int32_t face, std::size_t account = 0);
SendResult Attack(std::int32_t* entity_id, double* distance,
                  std::size_t account = 0);

bool GetInventory(mc::MinecraftConnection::InventoryView* out,
                  std::size_t account = 0);
SendResult HoldSlot(int slot, std::size_t account = 0);
bool GetChunk(mc::MinecraftConnection::ChunkStatus* out,
              std::size_t account = 0);
int GetChunkColumn(std::uint16_t* out, int max, std::int32_t* base_y,
                   std::size_t account = 0);
bool GetSlabLayer(std::int32_t world_y, std::uint16_t* out256,
                  std::size_t account = 0);

} // namespace bot_control
