// mc_wire.cpp ── Minecraft 协议底层二进制编解码原语实现

#include "protocol/mc_wire.hpp"

#include <cstring>
#include <limits>
#include <stdexcept>

namespace mc {

void AppendVarInt(Bytes& output, const std::int32_t value)
{
    std::uint32_t current = static_cast<std::uint32_t>(value);
    do {
        std::uint8_t byte = static_cast<std::uint8_t>(current & 0x7FU);
        current >>= 7U;
        if (current != 0) byte |= 0x80U;
        output.push_back(byte);
    } while (current != 0);
}

std::int32_t ReadVarInt(std::span<const std::uint8_t> input, std::size_t& offset)
{
    std::uint32_t result = 0;
    for (unsigned int i = 0; i < 5; ++i) {
        if (offset >= input.size())
            throw std::runtime_error("truncated VarInt");
        const std::uint8_t byte = input[offset++];
        result |= static_cast<std::uint32_t>(byte & 0x7FU) << (7U * i);
        if ((byte & 0x80U) == 0)
            return static_cast<std::int32_t>(result);
    }
    throw std::runtime_error("VarInt is too large");
}

void AppendString(Bytes& output, const std::string& value)
{
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
        throw std::runtime_error("string is too large");
    AppendVarInt(output, static_cast<std::int32_t>(value.size()));
    output.insert(output.end(), value.begin(), value.end());
}

void AppendInt16(Bytes& output, const std::uint16_t value)
{
    output.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    output.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void AppendInt32(Bytes& output, const std::int32_t value)
{
    const std::uint32_t bits = static_cast<std::uint32_t>(value);
    for (int shift = 24; shift >= 0; shift -= 8)
        output.push_back(static_cast<std::uint8_t>((bits >> shift) & 0xFFU));
}

void AppendInt64(Bytes& output, const std::int64_t value)
{
    const std::uint64_t bits = static_cast<std::uint64_t>(value);
    for (int shift = 56; shift >= 0; shift -= 8)
        output.push_back(static_cast<std::uint8_t>((bits >> shift) & 0xFFU));
}

void AppendFloat(Bytes& output, const float value)
{
    static_assert(sizeof(float) == sizeof(std::uint32_t), "32-bit float required");
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    AppendInt32(output, static_cast<std::int32_t>(bits));
}

void AppendDouble(Bytes& output, const double value)
{
    static_assert(sizeof(double) == sizeof(std::uint64_t), "64-bit double required");
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    AppendInt64(output, static_cast<std::int64_t>(bits));
}

std::int64_t EncodeBlockPos(const std::int32_t x, const std::int32_t y,
                            const std::int32_t z)
{
    return ((static_cast<std::int64_t>(x) & 0x3FFFFFFLL) << 38) |
           ((static_cast<std::int64_t>(z) & 0x3FFFFFFLL) << 12) |
           (static_cast<std::int64_t>(y) & 0xFFFLL);
}

std::int16_t ReadInt16(std::span<const std::uint8_t> input, const std::size_t offset)
{
    if (offset > input.size() || input.size() - offset < 2)
        throw std::runtime_error("truncated Int16");
    return static_cast<std::int16_t>(
        (static_cast<std::uint16_t>(input[offset]) << 8U) | input[offset + 1]);
}

std::int32_t ReadInt32(std::span<const std::uint8_t> input, const std::size_t offset)
{
    if (offset > input.size() || input.size() - offset < 4)
        throw std::runtime_error("truncated Int32");
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i)
        value = (value << 8U) | input[offset + i];
    return static_cast<std::int32_t>(value);
}

std::int64_t ReadInt64(std::span<const std::uint8_t> input, const std::size_t offset)
{
    if (offset > input.size() || input.size() - offset < 8)
        throw std::runtime_error("truncated Int64");
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i)
        value = (value << 8U) | input[offset + i];
    return static_cast<std::int64_t>(value);
}

float ReadFloat(std::span<const std::uint8_t> input, const std::size_t offset)
{
    const std::uint32_t bits = static_cast<std::uint32_t>(ReadInt32(input, offset));
    float value = 0.0F;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

double ReadDouble(std::span<const std::uint8_t> input, const std::size_t offset)
{
    static_assert(sizeof(double) == sizeof(std::uint64_t), "64-bit double required");
    const std::uint64_t bits = static_cast<std::uint64_t>(ReadInt64(input, offset));
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

Bytes CopyPayload(std::span<const std::uint8_t> packet, const std::size_t offset,
                  const std::size_t length)
{
    if (offset > packet.size() || packet.size() - offset < length)
        throw std::runtime_error("truncated packet payload");
    const auto sub = packet.subspan(offset, length);
    return Bytes(sub.begin(), sub.end());
}

} // namespace mc
