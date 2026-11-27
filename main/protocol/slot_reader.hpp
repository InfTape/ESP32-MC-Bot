#pragma once
// slot_reader.hpp ── Minecraft 1.20.5+ 物品槽(Slot)解析器（纯 C++20，零平台依赖）
//
// 1.20.5 起 Slot 携带变长、无长度前缀的「数据组件」。
// 本解析器读出 item_id / count，并尽力跳过组件以便继续解析同包后续槽位：
//   - 全程无异常、无动态分配；越界/未知组件一律返回 false，绝不越读
//   - tail_ok=false 表示组件未能完整跳过：本槽的 id/count 仍然有效，
//     但同包后续槽位不可再解析（后续由单槽更新包自愈）

#include <cstddef>
#include <cstdint>
#include <span>

namespace mc {

struct SlotInfo {
    bool         present;   // false = 空槽
    std::int32_t item_id;
    std::int32_t count;
};

class SlotReader {
public:
    SlotReader(std::span<const std::uint8_t> data, std::size_t offset)
        : data_(data), pos_(offset) {}

    /// 解析一个 Slot。false = 头部（count/id）不完整（越界），此时 info/tail_ok 无意义
    bool ReadSlot(SlotInfo* info, bool* tail_ok);

    std::size_t offset() const { return pos_; }

private:
    bool U8(std::uint8_t* out);
    bool VarInt(std::int32_t* out);
    bool Skip(std::size_t n);
    bool SkipString();
    bool SkipNbt(int depth);
    bool SkipNbtPayload(int type, int depth);
    bool SkipComponent(std::int32_t type, int depth);
    bool SkipSlot(int depth);
    bool ReadSlotInternal(SlotInfo* info, bool* tail_ok, int depth);

    std::span<const std::uint8_t> data_;
    std::size_t                   pos_;
};

} // namespace mc
