#pragma once

#include <cstddef>
#include <string>

#include "mc_protocol.hpp"

namespace mc {

// 解析协议 774 的 anonymousNbt 文本组件，并提取原版客户端会显示的
// text / extra / with 内容。失败时返回 false，绝不越过当前数据包边界。
bool ParseTextComponent(const Bytes& data, std::size_t offset,
                        std::string* text);

} // namespace mc
