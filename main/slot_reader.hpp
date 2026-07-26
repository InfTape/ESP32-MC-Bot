#pragma once
// slot_reader.hpp ── Minecraft 1.20.5+ 物品槽(Slot)解析器
//
// 1.20.5 起 Slot 携带「数据组件」：变长、无长度前缀、类型繁多。
// 本解析器读出 item_id / count，并尽力跳过组件以便继续解析同包后续槽位。
//
// 设计约束：
//   - 全程无异常、无分配；越界/未知组件一律返回 false，绝不越读
//   - 包本身有长度框定，解析失败只影响「本包剩余部分」，不影响协议流
//   - tail_ok=false 表示组件未能完整跳过：本槽的 id/count 仍然有效，
//     但同一个包内它之后的数据不可再解析（调用方应就此打住）
//
// 组件跳过表覆盖 96 种组件中的 80+（线格式取自 minecraft-data 1.21.8
// 的 SlotComponent 定义）；未覆盖的复杂组件（如 trim/equippable）触发
// tail_ok=false，由单槽更新包（尾位技巧，无需跳组件）逐步自愈。

#include <cstddef>
#include <cstdint>

#include "mc_protocol.hpp"

namespace mc {

struct SlotInfo {
    bool         present;   // false = 空槽
    std::int32_t item_id;
    std::int32_t count;
};

class SlotReader {
public:
    SlotReader(const Bytes& data, std::size_t offset)
        : data_(data), pos_(offset) {}

    /// 解析一个 Slot。false = 头部（count/id）都不完整（越界），
    /// 此时 info/tail_ok 均无意义
    bool ReadSlot(SlotInfo* info, bool* tail_ok);

    std::size_t offset() const { return pos_; }

private:
    bool U8(std::uint8_t* out);
    bool VarInt(std::int32_t* out);
    bool Skip(std::size_t n);
    bool SkipString();                       // VarInt 长度 + 字节
    bool SkipNbt(int depth);                 // 网络 NBT（无根名）
    bool SkipNbtPayload(int type, int depth);
    bool SkipComponent(std::int32_t type, int depth);
    bool SkipSlot(int depth);                // 递归槽（bundle/container 等）
    bool ReadSlotInternal(SlotInfo* info, bool* tail_ok, int depth);

    const Bytes& data_;
    std::size_t  pos_;
};

} // namespace mc
