#pragma once
// bot_control.hpp ── 运行时控制注册表
//
// 把「当前活跃的 MinecraftConnection」以线程安全的方式暴露给其他任务
// （HTTP 控制台等）。mc_afk 任务在 Connect() 成功后用 ConnRegistration
// 注册连接；控制任务通过 Say / Command / RequestReconnect 注入操作。
//
// 并发模型：
//   - 注册表互斥锁保护指针的注册/注销/使用。控制任务在整个注入调用期间
//     持锁，因此 mc_afk 任务注销时（连接对象析构前）会等待正在进行的
//     注入完成，杜绝悬空指针。
//   - 两个任务对同一 socket 的并发写入由 MinecraftConnection 内部的
//     发送互斥锁串行化（见 SendPacket）。

#include <cstdint>
#include <string>

#include "mc_protocol.hpp"

namespace bot_control {

enum class SendResult {
    Ok,
    NotConnected,   // 重连间隙
    NotInPlay,      // 未进入 Play 状态
    SendFailed,     // socket 写入失败
    Busy,           // 动作队列已满（执行中的动作之外最多再排队 1 个）
    NoPosition,     // 尚未从服务器同步到自身坐标
    NoTarget,       // 3 格内没有可攻击的活体实体
};

/// 单次步行的总距离上限（格）。上限只是防呆：移动是盲走（无碰撞检测），
/// 距离越长偏差越大，依赖服务器传送纠偏
inline constexpr double kMaxWalkDistance = 32.0;

struct Status {
    bool          connected;   // false = 正处于重连间隙
    const char*   state;       // "login" / "configuration" / "play" / "offline"
    const char*   action;      // "idle" / "jump" / "walk"
    bool          has_pos;
    double        x, y, z;
    std::size_t   entities;    // 当前追踪的附近实体数
    std::uint64_t rx_bytes;
    std::uint64_t keepalives;
    std::uint64_t pings;
};

/// 创建注册表互斥锁、动作队列与移动执行任务；
/// 必须在任何任务/HTTP 服务器启动前调用一次
void Init();

void SetActiveConn(mc::MinecraftConnection* conn);
void ClearActiveConn();

// RAII 注册器。必须声明在连接对象之后（后构造 → 先析构），
// 保证注销先于连接对象销毁，异常栈回退时也不例外。
class ConnRegistration {
public:
    explicit ConnRegistration(mc::MinecraftConnection* conn) { SetActiveConn(conn); }
    ~ConnRegistration() { ClearActiveConn(); }
    ConnRegistration(const ConnRegistration&)            = delete;
    ConnRegistration& operator=(const ConnRegistration&) = delete;
};

SendResult Say(const std::string& text);      // 发送聊天消息
SendResult Command(const std::string& text);  // 发送指令（开头的 '/' 可有可无）
bool       RequestReconnect();                // 掐断当前连接触发自动重连；false = 本来就没连上
Status     GetStatus();

// ── 移动与交互 ───────────────────────────────────────────────────────────────
// Jump/Walk 入队后由独立客户端 tick 任务按 50ms/tick 异步执行。该任务持续发送
// 1.21.11 Client Tick End；步行采用普通方块上的原版加速/惯性模型，末步不做非法截断。
// 仅保证无遮挡、无高差、默认移动属性的平地。执行期间最多再排队 1 个动作。

SendResult Jump();
SendResult Walk(double dx, double dz);        // 相对位移（+X 东 / +Z 南），总距离 ≤ kMaxWalkDistance
SendResult UseItem();                         // 右键使用手持物品
SendResult UseOnBlock(std::int32_t x, std::int32_t y, std::int32_t z,
                      std::int32_t face);     // 对方块右键。face：0下 1上 2北 3南 4西 5东
SendResult Attack(std::int32_t* entity_id,
                  double* distance);          // 左键攻击 3 格内最近活体；命中时回填目标信息

// ── 背包 ─────────────────────────────────────────────────────────────────────

/// 拷贝当前背包视图；false = 无活跃连接
bool GetInventory(mc::MinecraftConnection::InventoryView* out);

/// 切换主手快捷栏槽位（0-8）
SendResult HoldSlot(int slot);

// ── 区块 ─────────────────────────────────────────────────────────────────────

/// 区块缓存状态；false = 无活跃连接
bool GetChunk(mc::MinecraftConnection::ChunkStatus* out);

/// bot 所在方块柱的状态 ID（自 base_y 起）；返回数量，0 = 无数据
int GetChunkColumn(std::uint16_t* out, int max, std::int32_t* base_y);

/// 缓存区块某世界 Y 层的 16×16 状态 ID（三维视图用）；false = 无数据
bool GetSlabLayer(std::int32_t world_y, std::uint16_t* out256);

} // namespace bot_control
