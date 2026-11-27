#pragma once
// entity_tracker.hpp ── 有界实体位置追踪与活体近战目标筛选器（纯 C++20，零平台依赖）
//
// 只将出现过「朝向证据」（MoveEntityPosRot / MoveEntityRot / RotateHead）的实体标记为活体：
// 掉落物、经验球、箭矢永远不发这类包，而原版服务器对攻击非活体实体的处理是直接踢出。

#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>

namespace mc {

struct AttackTarget {
    bool         found = false;
    std::int32_t entity_id = 0;
    double       distance = 0.0;
};

class EntityTracker {
public:
    static constexpr std::size_t kMaxTracked = 256;
    static constexpr double kMeleeReach = 3.0;

    static bool IsEntityPacket(std::int32_t pid);

    /// 解析并应用实体生成/移动/转向/移除包；非实体包返回 false
    bool HandlePacket(std::int32_t pid, std::span<const std::uint8_t> pkt,
                      std::size_t off);

    /// 在 max_reach 范围内查找最近的活体实体
    AttackTarget FindNearestLiving(double player_x, double player_y, double player_z,
                                   double max_reach = kMeleeReach) const;

    std::size_t size() const { return entities_.size(); }
    void Clear() { entities_.clear(); }

private:
    struct TrackedEntity {
        double x, y, z;
        bool   living;
    };

    std::unordered_map<std::int32_t, TrackedEntity> entities_;
};

} // namespace mc
