#pragma once
// app_limits.hpp ── 应用层公共容量与全局边界常量

#include <cstddef>

namespace app {

inline constexpr std::size_t kMaxAccounts = 2;
inline constexpr std::size_t kMaxHostLength = 253;

} // namespace app
