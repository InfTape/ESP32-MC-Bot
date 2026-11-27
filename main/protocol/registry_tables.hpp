#pragma once
// registry_tables.hpp ── 协议 774 物品与方块状态注册表查询封装（纯 C++20）

#include <cstdint>

namespace mc::registry {

#include "generated/item_names.inc"
#include "generated/block_states.inc"

inline const char* ItemName(const int item_id)
{
    return (item_id > 0 && item_id < kItemNameCount) ? kItemNames[item_id] : "unknown";
}

inline const char* BlockName(const std::uint16_t state)
{
    if (state > kBlockStateMax) return "unknown";
    int lo = 0;
    int hi = kBlockCount - 1;
    while (lo < hi) {
        const int mid = (lo + hi + 1) / 2;
        if (kBlockStateMin[mid] <= state) lo = mid;
        else                              hi = mid - 1;
    }
    return kBlockNames[lo];
}

} // namespace mc::registry
