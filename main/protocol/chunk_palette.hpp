#pragma once
// chunk_palette.hpp ── Minecraft 1.21.5+ 区块调色板解码与单区块缓存（纯 C++20，零平台依赖）

#include <cstddef>
#include <cstdint>
#include <span>

#include "protocol/mc_wire.hpp"

namespace mc {

struct ChunkStatus {
    bool         cached = false;
    std::int32_t cx = 0;
    std::int32_t cz = 0;
    std::int32_t sections = 0;     // section 数（24 = 主世界，base_y = -64）
    std::int32_t base_y = 0;
    std::size_t  data_bytes = 0;   // sections 原始缓冲大小
    bool         current = false;  // 缓存是否就是玩家当前所在区块
};

int ChunkBaseY(int sections);

/// 从 Level Chunk With Light 载荷（紧随包 ID 之后，以 chunk_x/chunk_z 开头）定位 sections 字节段
std::span<const std::uint8_t> ExtractChunkSections(std::span<const std::uint8_t> payload);

/// 统计 sections 原始缓冲中包含的 16×16×16 section 数量（格式非法返回 0）
int CountChunkSections(std::span<const std::uint8_t> sections_data);

/// 解码 Level Chunk With Light 载荷中从 y0 起的若干完整 16×16 水平层；y0 会被钳制到区块高度范围
bool DecodeChunkSlab(std::span<const std::uint8_t> payload, int& y0,
                     std::span<std::uint16_t> states);

/// 仅缓存玩家当前脚下单个区块的 sections 原始缓冲（调色板按需解码）
class SingleChunkCache {
public:
    /// 若载荷坐标命中 (target_cx, target_cz) 且格式合法，则保存其 sections 数据并返回 true
    bool StoreIfCurrent(std::span<const std::uint8_t> payload,
                        std::int32_t target_cx, std::int32_t target_cz);

    ChunkStatus GetStatus(bool has_position, double player_x, double player_z) const;

    int GetColumnStates(bool has_position, double player_x, double player_z,
                        std::uint16_t* out, int max, std::int32_t* base_y) const;

    bool GetSlabLayer(bool has_position, double player_x, double player_z,
                      std::int32_t world_y, std::uint16_t* out256) const;

    std::int32_t sections() const { return sections_; }
    std::size_t  data_bytes() const { return data_.size(); }

private:
    bool         known_ = false;
    std::int32_t cx_ = 0;
    std::int32_t cz_ = 0;
    std::int32_t sections_ = 0;
    Bytes        data_;
};

} // namespace mc
