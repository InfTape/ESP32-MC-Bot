#pragma once
// movement_physics.hpp ── Minecraft 1.21.11 平地步行与跳跃物理模型（纯 C++20，零平台依赖）

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace bot_physics {

inline constexpr double kMaxWalkDistance = 32.0;
inline constexpr double kWalkAcceleration = 0.09800000488758087;
inline constexpr double kGroundInertia = 0.546000063419342;
inline constexpr double kMovementCutoff = 0.003;

// 1.21.2+ Player Input bitset 位定义
inline constexpr std::uint8_t kInputForward = 1U << 0;
inline constexpr std::uint8_t kInputJump = 1U << 4;

// 原版无遮挡平地跳跃高度曲线（12 ticks ≈ 0.6s）
inline constexpr std::array<double, 12> kJumpArc = {
    0.4200, 0.7532, 1.0013, 1.1661, 1.2492, 1.2522,
    1.1768, 1.0244, 0.7967, 0.4952, 0.1213, 0.0,
};

/// 计算松开前进键后按地面惯性自然滑行的总距离
inline double CoastDistance(double speed)
{
    double distance = 0.0;
    for (int i = 0; i < 32; ++i) {
        if (std::abs(speed) < kMovementCutoff) break;
        distance += speed;
        speed *= kGroundInertia;
    }
    return distance;
}

/// 判断当前客户端 tick 是否应继续按住前进键，使最终滑行落点最接近目标距离
inline bool ShouldPressForward(const double remaining, const double speed)
{
    const double stop_now = CoastDistance(speed);
    const double accelerated_speed = speed + kWalkAcceleration;
    const double press_once =
        accelerated_speed + CoastDistance(accelerated_speed * kGroundInertia);
    return std::abs(remaining - press_once) < std::abs(remaining - stop_now);
}

struct WalkStepResult {
    bool   forward;
    double step;
    double next_speed;
    double next_remaining;
    bool   finished;
};

/// 推进一个 20 Hz 地面步行物理 tick
inline WalkStepResult StepWalkController(double remaining, double speed)
{
    if (std::abs(speed) < kMovementCutoff) speed = 0.0;
    const bool forward = ShouldPressForward(remaining, speed);
    if (forward) speed += kWalkAcceleration;
    const double step = speed;
    remaining -= step;
    speed *= kGroundInertia;
    const bool finished = !forward && std::abs(speed) < kMovementCutoff;
    if (finished) speed = 0.0;
    return WalkStepResult{forward, step, speed, remaining, finished};
}

} // namespace bot_physics
