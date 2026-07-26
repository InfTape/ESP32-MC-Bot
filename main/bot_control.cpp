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

// 原版跳跃的逐 tick 高度表（v0=0.42，每 tick v=(v-0.08)*0.98），末 tick 落地
const double kJumpArc[] = {0.4200, 0.7532, 1.0013, 1.1661, 1.2492, 1.2522,
                           1.1768, 1.0244, 0.7967, 0.4952, 0.1213, 0.0};

// 原版步行速度 4.317 格/秒 → 每 tick(50ms) 0.21585 格
constexpr double kWalkPerTick = 0.21585;

struct Lock {
    explicit Lock(SemaphoreHandle_t mutex) : mutex_(mutex) { xSemaphoreTake(mutex_, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(mutex_); }
    Lock(const Lock&)            = delete;
    Lock& operator=(const Lock&) = delete;
    SemaphoreHandle_t mutex_;
};

/// 移动任务的单 tick：短暂持注册表锁完成一步。false = 连接没了/未就绪，中止动作
bool StepUnderLock(const double dx, const double dy, const double dz,
                   const bool on_ground, const float* yaw_deg)
{
    Lock lock(s_mutex);
    if (s_conn == nullptr || !s_conn->ReadyForChat() || !s_conn->HasPosition())
        return false;
    try {
        s_conn->StepMove(dx, dy, dz, on_ground, yaw_deg);
        return true;
    } catch (...) {
        return false;
    }
}

void RunJump()
{
    constexpr std::size_t kTicks = sizeof(kJumpArc) / sizeof(kJumpArc[0]);
    double prev = 0.0;
    for (std::size_t i = 0; i < kTicks; ++i) {
        if (!StepUnderLock(0.0, kJumpArc[i] - prev, 0.0, i + 1 == kTicks, nullptr)) {
            ESP_LOGW(TAG, "jump aborted (connection lost)");
            return;
        }
        prev = kJumpArc[i];
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGI(TAG, "jump done");
}

void RunWalk(const double dx, const double dz)
{
    const double dist = std::sqrt(dx * dx + dz * dz);
    if (dist < 1e-6) return;

    // 面朝行进方向：yaw 0=南(+Z) 90=西(-X) 180=北(-Z) -90=东(+X)
    const float yaw = static_cast<float>(std::atan2(-dx, dz) * 180.0 / M_PI);
    const double ux = dx / dist;
    const double uz = dz / dist;

    double remaining = dist;
    bool   first     = true;
    while (remaining > 1e-6) {
        const double step = remaining < kWalkPerTick ? remaining : kWalkPerTick;
        // 首 tick 带转向（PosRot），其余仅位置
        if (!StepUnderLock(ux * step, 0.0, uz * step, true, first ? &yaw : nullptr)) {
            ESP_LOGW(TAG, "walk aborted (connection lost), %.1f blocks left", remaining);
            return;
        }
        first = false;
        remaining -= step;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGI(TAG, "walk done: (%+.1f, %+.1f)", dx, dz);
}

void MovementTask(void* /*arg*/)
{
    Action action;
    for (;;) {
        xQueueReceive(s_action_queue, &action, portMAX_DELAY);
        s_action_name = (action.type == ActionType::Jump) ? "jump" : "walk";
        if (action.type == ActionType::Jump) RunJump();
        else                                 RunWalk(action.dx, action.dz);
        s_action_name = "idle";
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
