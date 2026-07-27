// bot_control.cpp ── 运行时控制注册表实现

#include "bot_control.hpp"
#include "mc_protocol.hpp"

#include <cmath>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_log.h"

static const char* TAG = "bot_ctl";

namespace bot_control {

namespace {

SemaphoreHandle_t        s_mutex = nullptr;
mc::MinecraftConnection* s_conn  = nullptr;

// ── 移动动作队列与执行任务 ───────────────────────────────────────────────────

enum class ActionType { Jump, Walk };
struct Action {
    ActionType type;
    double     dx, dz;
};

QueueHandle_t            s_action_queue = nullptr;
const char* volatile     s_action_name  = "idle";

// 原版跳跃的逐 tick 高度表（v0=0.42，每 tick v=(v-0.08)*0.98），末 tick 落地。
// 仅适用于无遮挡、起点和落点同高的平地。
const double kJumpArc[] = {0.4200, 0.7532, 1.0013, 1.1661, 1.2492, 1.2522,
                           1.1768, 1.0244, 0.7967, 0.4952, 0.1213, 0.0};

// 1.21.11 默认属性、普通方块（摩擦 0.6）的平地步行模型。
// 输入先乘 0.98；地面加速度 = 0.1 * 0.21600002 / 0.6^3；tick 末惯性
// = 0.6 * 0.91。稳态位移约 0.21586 格/tick，但静止起步首 tick 仅约 0.098。
// 下列值保留 Java/C++ float 逐步运算后的精确结果，而不是十进制公式的
// double 结果；长距离时可避免与 Grim/Botcraft 的预测缓慢漂移。
constexpr double kWalkAcceleration = 0.09800000488758087;
constexpr double kGroundInertia    = 0.546000063419342;
constexpr double kMovementCutoff   = 0.003;
constexpr std::uint8_t kInputForward = 1U << 0;
constexpr std::uint8_t kInputJump    = 1U << 4;
const TickType_t kClientTickPeriod = pdMS_TO_TICKS(50);

struct Lock {
    explicit Lock(SemaphoreHandle_t mutex) : mutex_(mutex) { xSemaphoreTake(mutex_, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(mutex_); }
    Lock(const Lock&)            = delete;
    Lock& operator=(const Lock&) = delete;
    SemaphoreHandle_t mutex_;
};

/// 发送一个完整客户端 tick。false = 连接没了/未就绪，中止当前动作。
bool TickUnderLock(const std::uint8_t input_flags, const bool send_position,
                   const double dx, const double dy, const double dz,
                   const bool on_ground, const float* yaw_deg)
{
    Lock lock(s_mutex);
    if (s_conn == nullptr || !s_conn->ReadyForChat() || !s_conn->HasPosition())
        return false;
    try {
        s_conn->SendMovementTick(input_flags, send_position, dx, dy, dz,
                                 on_ground, yaw_deg);
        return true;
    } catch (...) {
        return false;
    }
}

double CoastDistance(double speed)
{
    double distance = 0.0;
    // 32 tick 远多于 0.546 惯性衰减到 0.003 所需的 tick 数。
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

void MovementTask(void* /*arg*/)
{
    Action action{};
    bool active = false;

    double walk_ux = 0.0, walk_uz = 0.0;
    double walk_speed = 0.0, walk_remaining = 0.0, walk_moved = 0.0;
    float  walk_yaw = 0.0F;
    bool   walk_first_tick = false;

    std::size_t jump_tick = 0;
    double jump_previous_height = 0.0;

    TickType_t last_wake = xTaskGetTickCount();
    for (;;) {
        if (!active && xQueueReceive(s_action_queue, &action, 0) == pdTRUE) {
            active = true;
            s_action_name = (action.type == ActionType::Jump) ? "jump" : "walk";

            if (action.type == ActionType::Walk) {
                const double distance = std::sqrt(action.dx * action.dx +
                                                  action.dz * action.dz);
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
            // 1.21.2+ 即使无位移也必须每 tick 发送 Client Tick End。
            // 未连接/未拿到初始坐标时 false 是正常状态，不打印日志。
            (void)TickUnderLock(0, false, 0.0, 0.0, 0.0, true, nullptr);
        } else if (action.type == ActionType::Walk) {
            // 传送事务结束后的首个独立 movement tick 只同步朝向和落地状态。
            // Grim 不会把 AcceptTeleportation 之前的确认位置包当作下一 tick 的
            // 地面物理起点；若立即加速，首步会被按空中加速度 0.0196 预测。
            if (walk_first_tick) {
                tick_ok = TickUnderLock(0, true, 0.0, 0.0, 0.0,
                                        true, &walk_yaw);
                if (tick_ok)
                    walk_first_tick = false;
                else {
                    ESP_LOGW(TAG, "%s aborted (connection lost)", s_action_name);
                    active = false;
                    s_action_name = "idle";
                    walk_speed = 0.0;
                }
                vTaskDelayUntil(&last_wake, kClientTickPeriod);
                continue;
            }

            if (std::abs(walk_speed) < kMovementCutoff)
                walk_speed = 0.0;

            // 不允许像旧实现那样把末 tick 任意截短。比较当前剩余距离与自然
            // 滑行距离，选择继续按前进键或现在松键，最终位置取可达的离散点。
            const bool forward = ShouldPressForward(walk_remaining, walk_speed);
            if (forward)
                walk_speed += kWalkAcceleration;

            const double step = walk_speed;
            tick_ok = TickUnderLock(forward ? kInputForward : 0, step != 0.0,
                                    walk_ux * step, 0.0, walk_uz * step,
                                    true, nullptr);
            if (tick_ok) {
                walk_remaining -= step;
                walk_moved += step;
                walk_speed *= kGroundInertia;

                if (!forward && std::abs(walk_speed) < kMovementCutoff) {
                    ESP_LOGI(TAG, "walk done: requested %.3f, reached %.3f blocks",
                             std::sqrt(action.dx * action.dx + action.dz * action.dz),
                             walk_moved);
                    active = false;
                    s_action_name = "idle";
                    walk_speed = 0.0;
                }
            }
        } else {
            constexpr std::size_t kJumpTicks =
                sizeof(kJumpArc) / sizeof(kJumpArc[0]);
            const double height = kJumpArc[jump_tick];
            const bool landed = jump_tick + 1 == kJumpTicks;
            const std::uint8_t input = jump_tick == 0 ? kInputJump : 0;

            tick_ok = TickUnderLock(input, true, 0.0,
                                    height - jump_previous_height, 0.0,
                                    landed, nullptr);
            if (tick_ok) {
                jump_previous_height = height;
                ++jump_tick;
                if (jump_tick == kJumpTicks) {
                    ESP_LOGI(TAG, "jump done");
                    active = false;
                    s_action_name = "idle";
                }
            }
        }

        if (active && !tick_ok) {
            ESP_LOGW(TAG, "%s aborted (connection lost)", s_action_name);
            active = false;
            s_action_name = "idle";
            walk_speed = 0.0;
        }

        vTaskDelayUntil(&last_wake, kClientTickPeriod);
    }
}

SendResult EnqueueAction(const ActionType type, const double dx, const double dz)
{
    {
        Lock lock(s_mutex);
        if (s_conn == nullptr)       return SendResult::NotConnected;
        if (!s_conn->ReadyForChat()) return SendResult::NotInPlay;
        if (!s_conn->HasPosition())  return SendResult::NoPosition;
    }
    Action action{type, dx, dz};
    if (xQueueSend(s_action_queue, &action, 0) != pdTRUE)
        return SendResult::Busy;
    return SendResult::Ok;
}

SendResult SendImpl(const std::string& text, const bool as_command)
{
    Lock lock(s_mutex);
    if (s_conn == nullptr)       return SendResult::NotConnected;
    if (!s_conn->ReadyForChat()) return SendResult::NotInPlay;
    // 发送失败的异常在此吃掉：socket 已坏时 mc_afk 任务自己也会立刻
    // 因 recv/send 失败进入重连流程，控制任务只需报告结果
    try {
        if (as_command) s_conn->SendChatCommand(text);
        else            s_conn->SendChatMessage(text);
        return SendResult::Ok;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "inject send failed: %s", e.what());
        return SendResult::SendFailed;
    } catch (...) {
        ESP_LOGE(TAG, "inject send failed: unknown exception");
        return SendResult::SendFailed;
    }
}

} // namespace

void Init()
{
    s_mutex = xSemaphoreCreateMutex();
    configASSERT(s_mutex != nullptr);

    s_action_queue = xQueueCreate(1, sizeof(Action));
    configASSERT(s_action_queue != nullptr);

    // 优先级 4：低于 mc_afk(5)，高于 monitor(2)，保证 50ms 步进节拍稳定
    const BaseType_t created = xTaskCreate(
        MovementTask, "mc_move", 4096, nullptr, 4, nullptr);
    configASSERT(created == pdPASS);
}

void SetActiveConn(mc::MinecraftConnection* conn)
{
    Lock lock(s_mutex);
    s_conn = conn;
}

void ClearActiveConn()
{
    Lock lock(s_mutex);
    s_conn = nullptr;
}

SendResult Say(const std::string& text)     { return SendImpl(text, false); }
SendResult Command(const std::string& text) { return SendImpl(text, true);  }

bool RequestReconnect()
{
    Lock lock(s_mutex);
    if (s_conn == nullptr) return false;
    s_conn->RequestDisconnect();
    return true;
}

SendResult Jump()
{
    return EnqueueAction(ActionType::Jump, 0.0, 0.0);
}

SendResult Walk(const double dx, const double dz)
{
    // 输入合法性由 HTTP 层把关，这里仅做防御性钳制
    const double dist = std::sqrt(dx * dx + dz * dz);
    if (!std::isfinite(dist) || dist < 1e-6 || dist > kMaxWalkDistance)
        return SendResult::SendFailed;
    return EnqueueAction(ActionType::Walk, dx, dz);
}

SendResult UseItem()
{
    Lock lock(s_mutex);
    if (s_conn == nullptr)       return SendResult::NotConnected;
    if (!s_conn->ReadyForChat()) return SendResult::NotInPlay;
    try {
        s_conn->SendUseItem();
        return SendResult::Ok;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "use item failed: %s", e.what());
        return SendResult::SendFailed;
    } catch (...) {
        return SendResult::SendFailed;
    }
}

SendResult UseOnBlock(const std::int32_t x, const std::int32_t y,
                      const std::int32_t z, const std::int32_t face)
{
    Lock lock(s_mutex);
    if (s_conn == nullptr)       return SendResult::NotConnected;
    if (!s_conn->ReadyForChat()) return SendResult::NotInPlay;
    try {
        s_conn->SendUseItemOn(x, y, z, face);
        return SendResult::Ok;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "use on block failed: %s", e.what());
        return SendResult::SendFailed;
    } catch (...) {
        return SendResult::SendFailed;
    }
}

SendResult Attack(std::int32_t* entity_id, double* distance)
{
    Lock lock(s_mutex);
    if (s_conn == nullptr)       return SendResult::NotConnected;
    if (!s_conn->ReadyForChat()) return SendResult::NotInPlay;
    if (!s_conn->HasPosition())  return SendResult::NoPosition;
    try {
        const auto outcome = s_conn->AttackNearest();
        if (!outcome.found) return SendResult::NoTarget;
        if (entity_id != nullptr) *entity_id = outcome.entity_id;
        if (distance  != nullptr) *distance  = outcome.distance;
        return SendResult::Ok;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "attack failed: %s", e.what());
        return SendResult::SendFailed;
    } catch (...) {
        return SendResult::SendFailed;
    }
}

bool GetInventory(mc::MinecraftConnection::InventoryView* out)
{
    Lock lock(s_mutex);
    if (s_conn == nullptr) return false;
    s_conn->GetInventory(out);
    return true;
}

SendResult HoldSlot(const int slot)
{
    Lock lock(s_mutex);
    if (s_conn == nullptr)       return SendResult::NotConnected;
    if (!s_conn->ReadyForChat()) return SendResult::NotInPlay;
    try {
        s_conn->SendHoldSlot(static_cast<std::uint8_t>(slot));
        return SendResult::Ok;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "hold slot failed: %s", e.what());
        return SendResult::SendFailed;
    } catch (...) {
        return SendResult::SendFailed;
    }
}

bool GetChunk(mc::MinecraftConnection::ChunkStatus* out)
{
    Lock lock(s_mutex);
    if (s_conn == nullptr) return false;
    *out = s_conn->GetChunkStatus();
    return true;
}

int GetChunkColumn(std::uint16_t* out, const int max, std::int32_t* base_y)
{
    Lock lock(s_mutex);
    if (s_conn == nullptr) return 0;
    return s_conn->GetColumnStates(out, max, base_y);
}

bool GetSlabLayer(const std::int32_t world_y, std::uint16_t* out256)
{
    Lock lock(s_mutex);
    if (s_conn == nullptr) return false;
    return s_conn->GetSlabLayer(world_y, out256);
}

Status GetStatus()
{
    Lock lock(s_mutex);
    Status status{};
    status.action = s_action_name;
    if (s_conn == nullptr) {
        status.connected = false;
        status.state     = "offline";
        return status;
    }
    status.connected  = true;
    status.state      = s_conn->StateName();
    status.has_pos    = s_conn->GetPosition(&status.x, &status.y, &status.z);
    status.entities   = s_conn->EntityCount();
    status.rx_bytes   = s_conn->ReceivedWireBytes();
    status.keepalives = s_conn->KeepAliveCount();
    status.pings      = s_conn->PingCount();
    return status;
}

} // namespace bot_control
