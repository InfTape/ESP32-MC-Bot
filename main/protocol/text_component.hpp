#pragma once
// text_component.hpp ── Network NBT 文本组件提取器（纯 C++20，零平台依赖）

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace mc {

/// 解析协议 774 的 anonymousNbt 文本组件，并提取原版客户端会显示的
/// text / extra / with 内容（上限 160 字节可打印文本）。失败时返回 false。
bool ParseTextComponent(std::span<const std::uint8_t> data, std::size_t offset,
                        std::string* text);

} // namespace mc
