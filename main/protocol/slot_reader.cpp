// slot_reader.cpp ── Slot 解析与数据组件跳过实现（协议 774 / Minecraft 1.21.11）

#include "protocol/slot_reader.hpp"

#include "protocol/protocol_ids.hpp"

namespace mc {

namespace {
constexpr int kMaxNbtDepth  = 24;
constexpr int kMaxSlotDepth = 8; // bundle 套 shulker 套 bundle…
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
    if (pos_ > data_.size() || data_.size() - pos_ < n) return false;
    pos_ += n;
    return true;
}

bool SlotReader::SkipString()
{
    std::int32_t len = 0;
    if (!VarInt(&len) || len < 0 || len > 131068) return false;
    return Skip(static_cast<std::size_t>(len));
}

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
    case 1:  return Skip(1);  // Byte
    case 2:  return Skip(2);  // Short
    case 3:  return Skip(4);  // Int
    case 4:  return Skip(8);  // Long
    case 5:  return Skip(4);  // Float
    case 6:  return Skip(8);  // Double
    case 7: {                 // ByteArray
        std::int32_t n = 0;
        if (!read_i32(&n) || n < 0) return false;
        return Skip(static_cast<std::size_t>(n));
    }
    case 8: {                 // String（u16 长度）
        std::uint8_t hi = 0, lo = 0;
        if (!U8(&hi) || !U8(&lo)) return false;
        return Skip((static_cast<std::size_t>(hi) << 8U) | lo);
    }
    case 9: {                 // List
        std::uint8_t elem = 0;
        std::int32_t n = 0;
        if (!U8(&elem) || !read_i32(&n) || n < 0) return false;
        for (std::int32_t i = 0; i < n; ++i)
            if (!SkipNbtPayload(elem, depth + 1)) return false;
        return true;
    }
    case 10: {                // Compound
        for (;;) {
            std::uint8_t entry = 0;
            if (!U8(&entry)) return false;
            if (entry == 0) return true; // TAG_End
            std::uint8_t hi = 0, lo = 0;
            if (!U8(&hi) || !U8(&lo)) return false;
            if (!Skip((static_cast<std::size_t>(hi) << 8U) | lo)) return false;
            if (!SkipNbtPayload(entry, depth + 1)) return false;
        }
    }
    case 11: {                // IntArray
        std::int32_t n = 0;
        if (!read_i32(&n) || n < 0 ||
            static_cast<std::size_t>(n) > (data_.size() - pos_) / 4U)
            return false;
        return Skip(static_cast<std::size_t>(n) * 4U);
    }
    case 12: {                // LongArray
        std::int32_t n = 0;
        if (!read_i32(&n) || n < 0 ||
            static_cast<std::size_t>(n) > (data_.size() - pos_) / 8U)
            return false;
        return Skip(static_cast<std::size_t>(n) * 8U);
    }
    default: return false;
    }
}

bool SlotReader::SkipSlot(const int depth)
{
    if (depth > kMaxSlotDepth) return false;
    SlotInfo ignored{};
    bool tail_ok = false;
    return ReadSlotInternal(&ignored, &tail_ok, depth) && tail_ok;
}

bool SlotReader::SkipComponent(const std::int32_t type, const int depth)
{
    using namespace ComponentId;
    std::int32_t v = 0;

    auto skip_varint_pairs = [this]() -> bool {
        std::int32_t n = 0;
        if (!VarInt(&n) || n < 0 || n > 512) return false;
        std::int32_t x = 0;
        for (std::int32_t i = 0; i < n * 2; ++i)
            if (!VarInt(&x)) return false;
        return true;
    };
    auto skip_optional_string = [this]() -> bool {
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
        return U8(&has) && (has == 0 || (VarInt(&ticks) && Skip(8)));
    };

    switch (type) {
    case MaxStackSize:
    case MaxDamage:
    case Damage:
    case Rarity:
    case RepairCost:
    case Enchantable:
    case MapId:
    case MapPostProcessing:
    case OminousBottleAmplifier:
    case BaseColor:
    case 79: case 80: case 81: case 82: case 83: case 84: case 85: case 86:
    case 87: case 88: case 89: case 90: case 91: case 92: case 95: case 96:
    case 98: case 99: case 100: case 101: case 102: case 103:
        return VarInt(&v);

    case Unbreakable:
    case CreativeSlotLock:
    case IntangibleProjectile:
    case Glider:
        return true;

    case EnchantmentGlintOverride:
        return Skip(1);

    case MinimumAttackCharge:
    case DyedColor:
    case MapColor:
    case PotionDurationScale:
        return Skip(4);

    case ItemModel:
    case DamageResistant:
    case TooltipStyle:
    case ProvidesBannerPatterns:
    case NoteBlockSound:
        return SkipString();

    case CustomData:
    case CustomName:
    case ItemName:
    case MapDecorations:
    case DebugStickState:
    case BucketEntityData:
    case Recipes:
    case Lock:
    case ContainerLoot:
        return SkipNbt(0);

    case UseEffects:
        return Skip(6);

    case DamageType: {
        std::uint8_t has_holder = 0;
        if (!U8(&has_holder)) return false;
        if (has_holder == 0) return SkipString();
        std::int32_t holder = 0;
        if (!VarInt(&holder)) return false;
        if (holder != 0) return true;
        return SkipString() && VarInt(&v) && Skip(4) && VarInt(&v) && VarInt(&v);
    }

    case Lore: {
        std::int32_t n = 0;
        if (!VarInt(&n) || n < 0 || n > 256) return false;
        for (std::int32_t i = 0; i < n; ++i)
            if (!SkipNbt(0)) return false;
        return true;
    }

    case Enchantments:
    case StoredEnchantments:
    case SuspiciousStewEffects:
        return skip_varint_pairs();

    case AttributeModifiers: {
        std::int32_t n = 0;
        if (!VarInt(&n) || n < 0 || n > 64) return false;
        for (std::int32_t i = 0; i < n; ++i) {
            std::int32_t dtype = 0;
            if (!VarInt(&v) || !SkipString() || !Skip(8) ||
                !VarInt(&v) || !VarInt(&v) ||
                !VarInt(&dtype)) return false;
            if (dtype == 2 && !SkipNbt(0)) return false;
        }
        return true;
    }

    case TooltipDisplay: {
        std::uint8_t b = 0;
        std::int32_t n = 0;
        if (!U8(&b) || !VarInt(&n) || n < 0 || n > 128) return false;
        for (std::int32_t i = 0; i < n; ++i)
            if (!VarInt(&v)) return false;
        return true;
    }

    case Food:
        return VarInt(&v) && Skip(5);

    case UseRemainder:
        return SkipSlot(depth + 1);

    case AttackRange:
        return Skip(24);

    case PiercingWeapon:
        return Skip(2) && skip_optional_sound_holder() &&
               skip_optional_sound_holder();

    case KineticWeapon:
        return VarInt(&v) && VarInt(&v) &&
               skip_optional_kinetic_condition() &&
               skip_optional_kinetic_condition() &&
               skip_optional_kinetic_condition() &&
               Skip(8) && skip_optional_sound_holder() &&
               skip_optional_sound_holder();

    case SwingAnimation:
        return VarInt(&v) && VarInt(&v);

    case ChargedProjectiles:
    case BundleContents:
    case Container: {
        std::int32_t n = 0;
        if (!VarInt(&n) || n < 0 || n > 256) return false;
        for (std::int32_t i = 0; i < n; ++i)
            if (!SkipSlot(depth + 1)) return false;
        return true;
    }

    case PotionContents: {
        std::uint8_t has = 0;
        if (!U8(&has)) return false;
        if (has != 0 && !VarInt(&v)) return false;
        if (!U8(&has)) return false;
        if (has != 0 && !Skip(4)) return false;
        std::int32_t n = 0;
        if (!VarInt(&n) || n != 0) return false;
        return skip_optional_string();
    }

    case EntityData:
    case BlockEntityData:
        return VarInt(&v) && SkipNbt(0);

    case Profile: { // 1.21.11 ResolvableProfile
        std::int32_t profile_type = 0;
        if (!VarInt(&profile_type)) return false;
        if (profile_type == 0) { // partial
            if (!skip_optional_string()) return false;
            std::uint8_t has_uuid = 0;
            if (!U8(&has_uuid) || (has_uuid != 0 && !Skip(16)) ||
                !skip_properties()) return false;
        } else if (profile_type == 1) { // complete
            if (!Skip(16) || !SkipString() || !skip_properties()) return false;
        } else {
            return false;
        }

        if (!skip_optional_string() || !skip_optional_string() ||
            !skip_optional_string()) return false;
        std::uint8_t has_model = 0;
        return U8(&has_model) && (has_model == 0 || VarInt(&v));
    }

    case PotDecorations: {
        std::int32_t n = 0;
        if (!VarInt(&n) || n < 0 || n > 8) return false;
        for (std::int32_t i = 0; i < n; ++i)
            if (!VarInt(&v)) return false;
        return true;
    }

    default:
        return false;
    }
}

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
    if (!VarInt(&adds) || adds < 0 || adds > ComponentId::kRegistryCount) return false;
    if (!VarInt(&removes) || removes < 0 || removes > ComponentId::kRegistryCount) return false;

    info->present = true;
    info->item_id = item_id;
    info->count   = count;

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
