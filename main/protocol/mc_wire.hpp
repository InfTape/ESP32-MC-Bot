#pragma once
// mc_wire.hpp ── Minecraft 协议底层二进制编解码原语（纯 C++20，零平台依赖）

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace mc {

using Bytes = std::vector<std::uint8_t>;

// ── 编码工具函数 ──────────────────────────────────────────────────────────────

void AppendVarInt(Bytes& output, std::int32_t value);
void AppendString(Bytes& output, const std::string& value);
void AppendInt16(Bytes& output, std::uint16_t value);
void AppendInt32(Bytes& output, std::int32_t value);
void AppendInt64(Bytes& output, std::int64_t value);
void AppendFloat(Bytes& output, float value);
void AppendDouble(Bytes& output, double value);

/// Minecraft Position 类型：x/z 各 26 位、y 12 位打包进 int64
std::int64_t EncodeBlockPos(std::int32_t x, std::int32_t y, std::int32_t z);

// ── 解码工具函数 ──────────────────────────────────────────────────────────────

std::int32_t ReadVarInt(std::span<const std::uint8_t> input, std::size_t& offset);
std::int16_t ReadInt16(std::span<const std::uint8_t> input, std::size_t offset);
std::int32_t ReadInt32(std::span<const std::uint8_t> input, std::size_t offset);
std::int64_t ReadInt64(std::span<const std::uint8_t> input, std::size_t offset);
float        ReadFloat(std::span<const std::uint8_t> input, std::size_t offset);
double       ReadDouble(std::span<const std::uint8_t> input, std::size_t offset);
Bytes        CopyPayload(std::span<const std::uint8_t> packet, std::size_t offset,
                         std::size_t length);

} // namespace mc
