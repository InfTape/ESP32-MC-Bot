#include "bot_control.hpp"

#include <cmath>
#include <cstdint>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char* TAG = "bot_ctl";

namespace bot_control {
namespace {

SemaphoreHandle_t s_mutex = nullptr;
mc::MinecraftConnection* s_conn[kMaxAccounts] = {};
QueueHandle_t s_action_queue[kMaxAccounts] = {};
const char* volatile s_action_name[kMaxAccounts] = {"idle", "idle"};

enum class ActionType { Jump, Walk };
struct Action {
    ActionType type;
    double dx;
    double dz;
};

const double kJumpArc[] = {0.4200, 0.7532, 1.0013, 1.1661, 1.2492, 1.2522,
                           1.1768, 1.0244, 0.7967, 0.4952, 0.1213, 0.0};
constexpr double kWalkAcceleration = 0.09800000488758087;
constexpr double kGroundInertia = 0.546000063419342;
constexpr double kMovementCutoff = 0.003;
constexpr std::uint8_t kInputForward = 1U << 0;
constexpr std::uint8_t kInputJump = 1U << 4;
const TickType_t kClientTickPeriod = pdMS_TO_TICKS(50);

bool Valid(const std::size_t account)
{
    return account < kMaxAccounts;
}

struct Lock {
    explicit Lock(SemaphoreHandle_t mutex) : mutex_(mutex)
    {
        xSemaphoreTake(mutex_, portMAX_DELAY);
    }
    ~Lock() { xSemaphoreGive(mutex_); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    SemaphoreHandle_t mutex_;
};

bool TickUnderLock(const std::size_t account, const std::uint8_t input_flags,
                   const bool send_position, const double dx, const double dy,
                   const double dz, const bool on_ground, const float* yaw_deg)
{
    Lock lock(s_mutex);
    mc::MinecraftConnection* conn = Valid(account) ? s_conn[account] : nullptr;
    if (conn == nullptr || !conn->ReadyForChat() || !conn->HasPosition())
        return false;
    try {
        conn->SendMovementTick(input_flags, send_position, dx, dy, dz,
                               on_ground, yaw_deg);
        return true;
    } catch (...) {
        return false;
    }
}

double CoastDistance(double speed)
{
    double distance = 0.0;
    for (int i = 0; i < 32; ++i) {
        if (std::abs(speed) < kMovementCutoff) break;
        distance += speed;
        speed *= kGroundInertia;
    }
    return distance;
}

bool ShouldPressForward(const double remaining, const double speed)
{
    const double stop_now = CoastDistance(speed);
    const double accelerated_speed = speed + kWalkAcceleration;
    const double press_once = accelerated_speed +
                              CoastDistance(accelerated_speed * kGroundInertia);
    return std::abs(remaining - press_once) < std::abs(remaining - stop_now);
}

void MovementTask(void* arg)
{
    const std::size_t account = reinterpret_cast<std::uintptr_t>(arg);
    Action action{};
    bool active = false;
    double walk_ux = 0.0, walk_uz = 0.0;
    double walk_speed = 0.0, walk_remaining = 0.0, walk_moved = 0.0;
    float walk_yaw = 0.0F;
    bool walk_first_tick = false;
    std::size_t jump_tick = 0;
    double jump_previous_height = 0.0;
    TickType_t last_wake = xTaskGetTickCount();

    for (;;) {
        if (!active &&
            xQueueReceive(s_action_queue[account], &action, 0) == pdTRUE) {
            active = true;
            s_action_name[account] =
                action.type == ActionType::Jump ? "jump" : "walk";
            if (action.type == ActionType::Walk) {
                const double distance =
                    std::sqrt(action.dx * action.dx + action.dz * action.dz);
                walk_ux = action.dx / distance;
                walk_uz = action.dz / distance;
                walk_yaw = static_cast<float>(
                    std::atan2(-action.dx, action.dz) * 180.0 / M_PI);
                walk_speed = 0.0;
                walk_remaining = distance;
                walk_moved = 0.0;
                walk_first_tick = true;
            } else {
                jump_tick = 0;
                jump_previous_height = 0.0;
            }
        }

        bool tick_ok = true;
        if (!active) {
            (void)TickUnderLock(account, 0, false, 0.0, 0.0, 0.0,
                                true, nullptr);
        } else if (action.type == ActionType::Walk) {
            if (walk_first_tick) {
                tick_ok = TickUnderLock(account, 0, true, 0.0, 0.0, 0.0,
                                        true, &walk_yaw);
                if (tick_ok) {
                    walk_first_tick = false;
                } else {
                    active = false;
                    s_action_name[account] = "idle";
                    walk_speed = 0.0;
                }
                vTaskDelayUntil(&last_wake, kClientTickPeriod);
                continue;
            }

            if (std::abs(walk_speed) < kMovementCutoff) walk_speed = 0.0;
            const bool forward =
                ShouldPressForward(walk_remaining, walk_speed);
            if (forward) walk_speed += kWalkAcceleration;
            const double step = walk_speed;
            tick_ok = TickUnderLock(
                account, forward ? kInputForward : 0, step != 0.0,
                walk_ux * step, 0.0, walk_uz * step, true, nullptr);
            if (tick_ok) {
                walk_remaining -= step;
                walk_moved += step;
                walk_speed *= kGroundInertia;
                if (!forward && std::abs(walk_speed) < kMovementCutoff) {
                    ESP_LOGI(TAG,
                             "[account %u] walk done: requested %.3f, reached %.3f",
                             static_cast<unsigned>(account),
                             std::sqrt(action.dx * action.dx +
                                       action.dz * action.dz),
                             walk_moved);
                    active = false;
                    s_action_name[account] = "idle";
                    walk_speed = 0.0;
                }
            }
        } else {
            constexpr std::size_t kJumpTicks =
                sizeof(kJumpArc) / sizeof(kJumpArc[0]);
            const double height = kJumpArc[jump_tick];
            const bool landed = jump_tick + 1 == kJumpTicks;
            const std::uint8_t input = jump_tick == 0 ? kInputJump : 0;
            tick_ok = TickUnderLock(account, input, true, 0.0,
                                    height - jump_previous_height, 0.0,
                                    landed, nullptr);
            if (tick_ok) {
                jump_previous_height = height;
                ++jump_tick;
                if (jump_tick == kJumpTicks) {
                    active = false;
                    s_action_name[account] = "idle";
                }
            }
        }

        if (active && !tick_ok) {
            ESP_LOGW(TAG, "[account %u] %s aborted (connection lost)",
                     static_cast<unsigned>(account),
                     s_action_name[account]);
            active = false;
            s_action_name[account] = "idle";
            walk_speed = 0.0;
        }
        vTaskDelayUntil(&last_wake, kClientTickPeriod);
    }
}

SendResult EnqueueAction(const std::size_t account, const ActionType type,
                         const double dx, const double dz)
{
    if (!Valid(account)) return SendResult::NotConnected;
    {
        Lock lock(s_mutex);
        if (s_conn[account] == nullptr) return SendResult::NotConnected;
        if (!s_conn[account]->ReadyForChat()) return SendResult::NotInPlay;
        if (!s_conn[account]->HasPosition()) return SendResult::NoPosition;
    }
    const Action action{type, dx, dz};
    if (xQueueSend(s_action_queue[account], &action, 0) != pdTRUE)
        return SendResult::Busy;
    return SendResult::Ok;
}

SendResult SendImpl(const std::size_t account, const std::string& text,
                    const bool as_command)
{
    if (!Valid(account)) return SendResult::NotConnected;
    Lock lock(s_mutex);
    mc::MinecraftConnection* conn = s_conn[account];
    if (conn == nullptr) return SendResult::NotConnected;
    if (!conn->ReadyForChat()) return SendResult::NotInPlay;
    try {
        if (as_command) conn->SendChatCommand(text);
        else conn->SendChatMessage(text);
        return SendResult::Ok;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "[account %u] inject send failed: %s",
                 static_cast<unsigned>(account), e.what());
        return SendResult::SendFailed;
    } catch (...) {
        return SendResult::SendFailed;
    }
}

} // namespace

void Init()
{
    s_mutex = xSemaphoreCreateMutex();
    configASSERT(s_mutex != nullptr);
    static const char* kTaskNames[kMaxAccounts] = {"mc_move0", "mc_move1"};
    for (std::size_t i = 0; i < kMaxAccounts; ++i) {
        s_action_queue[i] = xQueueCreate(1, sizeof(Action));
        configASSERT(s_action_queue[i] != nullptr);
        const BaseType_t created = xTaskCreate(
            MovementTask, kTaskNames[i], 4096,
            reinterpret_cast<void*>(static_cast<std::uintptr_t>(i)),
            4, nullptr);
        configASSERT(created == pdPASS);
    }
}

void SetActiveConn(const std::size_t account, mc::MinecraftConnection* conn)
{
    if (!Valid(account)) return;
    Lock lock(s_mutex);
    s_conn[account] = conn;
}

void ClearActiveConn(const std::size_t account)
{
    if (!Valid(account)) return;
    Lock lock(s_mutex);
    s_conn[account] = nullptr;
    s_action_name[account] = "idle";
    xQueueReset(s_action_queue[account]);
}

SendResult Say(const std::string& text, const std::size_t account)
{
    return SendImpl(account, text, false);
}

SendResult Command(const std::string& text, const std::size_t account)
{
    return SendImpl(account, text, true);
}

bool RequestReconnect(const std::size_t account)
{
    if (!Valid(account)) return false;
    Lock lock(s_mutex);
    if (s_conn[account] == nullptr) return false;
    s_conn[account]->RequestDisconnect();
    return true;
}

SendResult Jump(const std::size_t account)
{
    return EnqueueAction(account, ActionType::Jump, 0.0, 0.0);
}

SendResult Walk(const double dx, const double dz, const std::size_t account)
{
    const double dist = std::sqrt(dx * dx + dz * dz);
    if (!std::isfinite(dist) || dist < 1e-6 || dist > kMaxWalkDistance)
        return SendResult::SendFailed;
    return EnqueueAction(account, ActionType::Walk, dx, dz);
}

SendResult UseItem(const std::size_t account)
{
    if (!Valid(account)) return SendResult::NotConnected;
    Lock lock(s_mutex);
    mc::MinecraftConnection* conn = s_conn[account];
    if (conn == nullptr) return SendResult::NotConnected;
    if (!conn->ReadyForChat()) return SendResult::NotInPlay;
    try {
        conn->SendUseItem();
        return SendResult::Ok;
    } catch (...) {
        return SendResult::SendFailed;
    }
}

SendResult UseOnBlock(const std::int32_t x, const std::int32_t y,
                      const std::int32_t z, const std::int32_t face,
                      const std::size_t account)
{
    if (!Valid(account)) return SendResult::NotConnected;
    Lock lock(s_mutex);
    mc::MinecraftConnection* conn = s_conn[account];
    if (conn == nullptr) return SendResult::NotConnected;
    if (!conn->ReadyForChat()) return SendResult::NotInPlay;
    try {
        conn->SendUseItemOn(x, y, z, face);
        return SendResult::Ok;
    } catch (...) {
        return SendResult::SendFailed;
    }
}

SendResult Attack(std::int32_t* entity_id, double* distance,
                  const std::size_t account)
{
    if (!Valid(account)) return SendResult::NotConnected;
    Lock lock(s_mutex);
    mc::MinecraftConnection* conn = s_conn[account];
    if (conn == nullptr) return SendResult::NotConnected;
    if (!conn->ReadyForChat()) return SendResult::NotInPlay;
    if (!conn->HasPosition()) return SendResult::NoPosition;
    try {
        const auto outcome = conn->AttackNearest();
        if (!outcome.found) return SendResult::NoTarget;
        if (entity_id != nullptr) *entity_id = outcome.entity_id;
        if (distance != nullptr) *distance = outcome.distance;
        return SendResult::Ok;
    } catch (...) {
        return SendResult::SendFailed;
    }
}

bool GetInventory(mc::MinecraftConnection::InventoryView* out,
                  const std::size_t account)
{
    if (!Valid(account)) return false;
    Lock lock(s_mutex);
    if (s_conn[account] == nullptr) return false;
    s_conn[account]->GetInventory(out);
    return true;
}

SendResult HoldSlot(const int slot, const std::size_t account)
{
    if (!Valid(account)) return SendResult::NotConnected;
    Lock lock(s_mutex);
    mc::MinecraftConnection* conn = s_conn[account];
    if (conn == nullptr) return SendResult::NotConnected;
    if (!conn->ReadyForChat()) return SendResult::NotInPlay;
    try {
        conn->SendHoldSlot(static_cast<std::uint8_t>(slot));
        return SendResult::Ok;
    } catch (...) {
        return SendResult::SendFailed;
    }
}

bool GetChunk(mc::MinecraftConnection::ChunkStatus* out,
              const std::size_t account)
{
    if (!Valid(account)) return false;
    Lock lock(s_mutex);
    if (s_conn[account] == nullptr) return false;
    *out = s_conn[account]->GetChunkStatus();
    return true;
}

int GetChunkColumn(std::uint16_t* out, const int max, std::int32_t* base_y,
                   const std::size_t account)
{
    if (!Valid(account)) return 0;
    Lock lock(s_mutex);
    if (s_conn[account] == nullptr) return 0;
    return s_conn[account]->GetColumnStates(out, max, base_y);
}

bool GetSlabLayer(const std::int32_t world_y, std::uint16_t* out256,
                  const std::size_t account)
{
    if (!Valid(account)) return false;
    Lock lock(s_mutex);
    if (s_conn[account] == nullptr) return false;
    return s_conn[account]->GetSlabLayer(world_y, out256);
}

Status GetStatus(const std::size_t account)
{
    Status status{};
    status.action = "idle";
    status.state = "offline";
    if (!Valid(account)) return status;
    Lock lock(s_mutex);
    status.action = s_action_name[account];
    mc::MinecraftConnection* conn = s_conn[account];
    if (conn == nullptr) return status;
    status.connected = true;
    if (conn->UnderPlayerControl()) status.action = "proxy";
    status.state = conn->StateName();
    status.has_pos = conn->GetPosition(&status.x, &status.y, &status.z);
    status.entities = conn->EntityCount();
    status.rx_bytes = conn->ReceivedWireBytes();
    status.keepalives = conn->KeepAliveCount();
    status.pings = conn->PingCount();
    status.rank = conn->GetRankText();
    return status;
}

} // namespace bot_control
