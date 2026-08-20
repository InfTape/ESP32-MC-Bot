// slot_reader.cpp ── Slot 解析与组件跳过实现
//
// 组件 ID 与线格式依据：minecraft-data data/pc/1.21.11/protocol.json
// 的 SlotComponentType 映射与 SlotComponent 定义（协议 774）。

#include "slot_reader.hpp"

namespace mc {

namespace {
constexpr int kMaxNbtDepth  = 24;
constexpr int kMaxSlotDepth = 8;    // bundle 套 shulker 套 bundle…
} // namespace

bool SlotReader::U8(std::uint8_t* out)
{
    if (pos_ >= data_.size()) return false;
    *out = data_[pos_++];
    return true;
}

bool SlotReader::VarInt(std::int32_t* out)
{
    std::uint32_t result = 0;
    for (unsigned int i = 0; i < 5; ++i) {
        std::uint8_t byte = 0;
        if (!U8(&byte)) return false;
        result |= static_cast<std::uint32_t>(byte & 0x7FU) << (7U * i);
        if ((byte & 0x80U) == 0) {
            *out = static_cast<std::int32_t>(result);
            return true;
        }
    }
    return false;
}

bool SlotReader::Skip(const std::size_t n)
{
    if (data_.size() - pos_ < n || pos_ > data_.size()) return false;
    pos_ += n;
    return true;
}

bool SlotReader::SkipString()
{
    std::int32_t len = 0;
    if (!VarInt(&len) || len < 0 || len > 131068) return false;
    return Skip(static_cast<std::size_t>(len));
}

// ── 网络 NBT（1.20.2+：根 tag 无名）─────────────────────────────────────────

bool SlotReader::SkipNbt(const int depth)
{
    std::uint8_t type = 0;
    if (!U8(&type)) return false;
    if (type == 0) return true; // TAG_End 作「空 NBT」
    return SkipNbtPayload(type, depth);
}

bool SlotReader::SkipNbtPayload(const int type, const int depth)
{
    if (depth > kMaxNbtDepth) return false;

    auto read_i32 = [this](std::int32_t* out) -> bool {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            std::uint8_t b = 0;
            if (!U8(&b)) return false;
            v = (v << 8U) | b;
        }
        *out = static_cast<std::int32_t>(v);
        return true;
    };

    switch (type) {
    case 1:  return Skip(1);              // Byte
    case 2:  return Skip(2);              // Short
    case 3:  return Skip(4);              // Int
    case 4:  return Skip(8);              // Long
    case 5:  return Skip(4);              // Float
    case 6:  return Skip(8);              // Double
    case 7: {                             // ByteArray
        std::int32_t n = 0;
        if (!read_i32(&n) || n < 0) return false;
        return Skip(static_cast<std::size_t>(n));
    }
    case 8: {                             // String（u16 长度）
        std::uint8_t hi = 0, lo = 0;
        if (!U8(&hi) || !U8(&lo)) return false;
        return Skip((static_cast<std::size_t>(hi) << 8U) | lo);
    }
    case 9: {                             // List
        std::uint8_t elem = 0;
        std::int32_t n = 0;
        if (!U8(&elem) || !read_i32(&n) || n < 0) return false;
        for (std::int32_t i = 0; i < n; ++i)
            if (!SkipNbtPayload(elem, depth + 1)) return false;
        return true;
    }
    case 10: {                            // Compound
        for (;;) {
            std::uint8_t entry = 0;
            if (!U8(&entry)) return false;
            if (entry == 0) return true;  // TAG_End
            std::uint8_t hi = 0, lo = 0;  // 条目名（u16 长度）
            if (!U8(&hi) || !U8(&lo)) return false;
            if (!Skip((static_cast<std::size_t>(hi) << 8U) | lo)) return false;
            if (!SkipNbtPayload(entry, depth + 1)) return false;
        }
    }
    case 11: {                            // IntArray
        std::int32_t n = 0;
        if (!read_i32(&n) || n < 0) return false;
        return Skip(static_cast<std::size_t>(n) * 4);
    }
    case 12: {                            // LongArray
        std::int32_t n = 0;
        if (!read_i32(&n) || n < 0) return false;
        return Skip(static_cast<std::size_t>(n) * 8);
    }
    default: return false;
    }
}

// ── 递归槽（bundle_contents / container / use_remainder）────────────────────

bool SlotReader::SkipSlot(const int depth)
{
    if (depth > kMaxSlotDepth) return false;
    SlotInfo ignored{};
    bool tail_ok = false;
    // 嵌套槽必须完整跳过，否则外层无法继续
    return ReadSlotInternal(&ignored, &tail_ok, depth) && tail_ok;
}

// ── 组件跳过表 ───────────────────────────────────────────────────────────────

bool SlotReader::SkipComponent(const std::int32_t type, const int depth)
{
    std::int32_t v = 0;

    auto skip_varint_pairs = [this]() -> bool {   // n × (VarInt, VarInt)
        std::int32_t n = 0;
        if (!VarInt(&n) || n < 0 || n > 512) return false;
        std::int32_t x = 0;
        for (std::int32_t i = 0; i < n * 2; ++i)
            if (!VarInt(&x)) return false;
        return true;
    };
    auto skip_optional_string = [this]() -> bool { // bool + string
        std::uint8_t has = 0;
        if (!U8(&has)) return false;
        return has == 0 || SkipString();
    };
    auto skip_properties = [this, &skip_optional_string]() -> bool {
        std::int32_t n = 0;
        if (!VarInt(&n) || n < 0 || n > 64) return false;
        for (std::int32_t i = 0; i < n; ++i)
            if (!SkipString() || !SkipString() || !skip_optional_string())
                return false;
        return true;
    };
    auto skip_sound_holder = [this]() -> bool {
        // registryEntryHolder: non-zero = registry id + 1; zero = inline sound event.
        std::int32_t holder = 0;
        if (!VarInt(&holder)) return false;
        if (holder != 0) return true;
        if (!SkipString()) return false;
        std::uint8_t fixed_range = 0;
        return U8(&fixed_range) && (fixed_range == 0 || Skip(4));
    };
    auto skip_optional_sound_holder = [this, &skip_sound_holder]() -> bool {
        std::uint8_t has = 0;
        return U8(&has) && (has == 0 || skip_sound_holder());
    };
    auto skip_optional_kinetic_condition = [this]() -> bool {
        std::uint8_t has = 0;
        std::int32_t ticks = 0;
        return U8(&has) &&
               (has == 0 || (VarInt(&ticks) && Skip(8)));
    };

    switch (type) {
    // VarInt：基础数值、附魔/地图参数，以及使用直接 registry id 的生物变体。
    case 1: case 2: case 3: case 12: case 19: case 31: case 44: case 46:
    case 61: case 71:
    case 79: case 80: case 81: case 82: case 83: case 84: case 85: case 86:
    case 87: case 88: case 89: case 90: case 91: case 92: case 95: case 96:
    case 98: case 99: case 100: case 101: case 102: case 103:
        return VarInt(&v);

    // 空载荷：unbreakable / creative_slot_lock / intangible_projectile / glider
    case 4: case 20: case 22: case 34:
        return true;

    case 21:                              // enchantment_glint_override：bool
        return Skip(1);

    // 4 字节：minimum_attack_charge / dyed_color / map_color / potion_duration_scale
    case 7: case 42: case 43: case 50:
        return Skip(4);

    // 字符串：item_model / damage_resistant / tooltip_style /
    //   provides_banner_patterns / note_block_sound
    case 10: case 27: case 35: case 63: case 69:
        return SkipString();

    // 直接 NBT：custom_data / custom_name / item_name / map_decorations /
    //   debug_stick_state / bucket_entity_data / recipes / lock / container_loot
    case 0: case 6: case 9: case 45: case 55: case 57: case 64: case 76:
    case 77:
        return SkipNbt(0);

    case 5:                               // use_effects：bool + bool + f32
        return Skip(6);

    case 8: {                             // damage_type
        std::uint8_t has_holder = 0;
        if (!U8(&has_holder)) return false;
        if (has_holder == 0) return SkipString();
        std::int32_t holder = 0;
        if (!VarInt(&holder)) return false;
        if (holder != 0) return true;
        // Inline DamageTypeData: msgId, scaling, exhaustion, effects, deathMessageType.
        return SkipString() && VarInt(&v) && Skip(4) && VarInt(&v) && VarInt(&v);
    }

    case 11: {                            // lore：n × NBT
        std::int32_t n = 0;
        if (!VarInt(&n) || n < 0 || n > 256) return false;
        for (std::int32_t i = 0; i < n; ++i)
            if (!SkipNbt(0)) return false;
        return true;
    }

    // n × (VarInt, VarInt)：enchantments / stored_enchantments / suspicious_stew_effects
    case 13: case 41: case 51:
        return skip_varint_pairs();

    case 16: {                            // attribute_modifiers
        std::int32_t n = 0;
        if (!VarInt(&n) || n < 0 || n > 64) return false;
        for (std::int32_t i = 0; i < n; ++i) {
            std::int32_t dtype = 0;
            if (!VarInt(&v) || !SkipString() || !Skip(8) ||   // typeId,id,value(f64)
                !VarInt(&v) || !VarInt(&v) ||                 // operation,slot
                !VarInt(&dtype)) return false;                 // display.type
            if (dtype == 2 && !SkipNbt(0)) return false;       // override 文本
        }
        return true;
    }

    case 18: {                            // tooltip_display：bool + n × VarInt
        std::uint8_t b = 0;
        std::int32_t n = 0;
        if (!U8(&b) || !VarInt(&n) || n < 0 || n > 128) return false;
        for (std::int32_t i = 0; i < n; ++i)
            if (!VarInt(&v)) return false;
        return true;
    }

    case 23:                              // food：VarInt + f32 + bool
        return VarInt(&v) && Skip(5);

    case 25:                              // use_remainder：嵌套 Slot
        return SkipSlot(depth + 1);

    case 30:                              // attack_range：6 × f32
        return Skip(24);

    case 38:                              // piercing_weapon
        return Skip(2) && skip_optional_sound_holder() &&
               skip_optional_sound_holder();

    case 39:                              // kinetic_weapon
        return VarInt(&v) && VarInt(&v) &&
               skip_optional_kinetic_condition() &&
               skip_optional_kinetic_condition() &&
               skip_optional_kinetic_condition() &&
               Skip(8) && skip_optional_sound_holder() &&
               skip_optional_sound_holder();

    case 40:                              // swing_animation：type + duration
        return VarInt(&v) && VarInt(&v);

    // n × Slot：charged_projectiles / bundle_contents / container
    case 47: case 48: case 73: {
        std::int32_t n = 0;
        if (!VarInt(&n) || n < 0 || n > 256) return false;
        for (std::int32_t i = 0; i < n; ++i)
            if (!SkipSlot(depth + 1)) return false;
        return true;
    }

    case 49: {                            // potion_contents
        std::uint8_t has = 0;
        if (!U8(&has)) return false;                     // potionId?
        if (has != 0 && !VarInt(&v)) return false;
        if (!U8(&has)) return false;                     // customColor?
        if (has != 0 && !Skip(4)) return false;
        std::int32_t n = 0;
        if (!VarInt(&n) || n != 0) return false;         // 自定义效果：复杂且罕见，放弃
        return skip_optional_string();                   // customName?
    }

    case 56: case 58:                     // entity_data / block_entity_data
        return VarInt(&v) && SkipNbt(0);

    case 68: {                            // profile（1.21.11 ResolvableProfile）
        std::int32_t profile_type = 0;
        if (!VarInt(&profile_type)) return false;
        if (profile_type == 0) {           // partial
            if (!skip_optional_string()) return false;
            std::uint8_t has_uuid = 0;
            if (!U8(&has_uuid) || (has_uuid != 0 && !Skip(16)) ||
                !skip_properties()) return false;
        } else if (profile_type == 1) {    // complete
            if (!Skip(16) || !SkipString() || !skip_properties()) return false;
        } else {
            return false;
        }

        // PlayerSkinPatch: body?, cape?, elytra?, model?
        if (!skip_optional_string() || !skip_optional_string() ||
            !skip_optional_string()) return false;
        std::uint8_t has_model = 0;
        return U8(&has_model) && (has_model == 0 || VarInt(&v));
    }

    case 72: {                            // pot_decorations：n × VarInt
        std::int32_t n = 0;
        if (!VarInt(&n) || n < 0 || n > 8) return false;
        for (std::int32_t i = 0; i < n; ++i)
            if (!VarInt(&v)) return false;
        return true;
    }

    // 其余（can_place_on/can_break/custom_model_data/consumable/equippable/
    // trim/instrument/jukebox/banner_patterns/书/烟花/蜂巢…）：
    // 结构深或含 registry-holder 内联回退，跳错的代价是包内错位，宁可放弃
    default:
        return false;
    }
}

// ── Slot 本体 ────────────────────────────────────────────────────────────────
// 线格式：count(VarInt)；count>0 时继随 itemId(VarInt)、addCount(VarInt)、
// removeCount(VarInt)、addCount 个组件、removeCount 个组件类型(VarInt)

bool SlotReader::ReadSlotInternal(SlotInfo* info, bool* tail_ok, const int depth)
{
    *tail_ok = false;
    info->present = false;
    info->item_id = 0;
    info->count   = 0;

    std::int32_t count = 0;
    if (!VarInt(&count) || count < 0 || count > 99) return false;
    if (count == 0) {
        *tail_ok = true;
        return true;
    }

    std::int32_t item_id = 0, adds = 0, removes = 0;
    if (!VarInt(&item_id) || item_id < 0 || item_id >= 65536) return false;
    if (!VarInt(&adds) || adds < 0 || adds > 104) return false;
    if (!VarInt(&removes) || removes < 0 || removes > 104) return false;

    info->present = true;
    info->item_id = item_id;
    info->count   = count;

    // 至此 id/count 已有效；组件跳不过去只影响 tail_ok
    for (std::int32_t i = 0; i < adds; ++i) {
        std::int32_t ctype = 0;
        if (!VarInt(&ctype) || !SkipComponent(ctype, depth)) return true;
    }
    std::int32_t ignored = 0;
    for (std::int32_t i = 0; i < removes; ++i)
        if (!VarInt(&ignored)) return true;

    *tail_ok = true;
    return true;
}

bool SlotReader::ReadSlot(SlotInfo* info, bool* tail_ok)
{
    return ReadSlotInternal(info, tail_ok, 0);
}

} // namespace mc
