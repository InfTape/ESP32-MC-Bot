#pragma once
// protocol_ids.hpp ── Minecraft Java 1.21.11（协议版本 774）统一封包与数据组件 ID 定义
//
// 所有协议状态机（mc_connection）、局域网接管代理（mc_proxy）与物品槽解析器（slot_reader）
// 共享此单一事实来源，避免多处硬编码协议魔数。

#include <cstdint>

namespace mc {

inline constexpr std::int32_t kProtocolVersion = 774;
inline constexpr std::int32_t kViewDistance = 4;

namespace PacketId {

namespace HandshakeServerbound {
    inline constexpr std::int32_t Intention = 0;
} // namespace HandshakeServerbound

namespace StatusServerbound {
    inline constexpr std::int32_t StatusRequest = 0;
    inline constexpr std::int32_t PingRequest   = 1;
} // namespace StatusServerbound

namespace StatusClientbound {
    inline constexpr std::int32_t StatusResponse = 0;
    inline constexpr std::int32_t PongResponse   = 1;
} // namespace StatusClientbound

namespace LoginClientbound {
    inline constexpr std::int32_t Disconnect     = 0;
    inline constexpr std::int32_t LoginFinished  = 2;
    inline constexpr std::int32_t SetCompression = 3;
} // namespace LoginClientbound

namespace LoginServerbound {
    inline constexpr std::int32_t LoginStart   = 0;
    inline constexpr std::int32_t Acknowledged = 3;
} // namespace LoginServerbound

namespace ConfigurationClientbound {
    inline constexpr std::int32_t CustomPayload         = 1;
    inline constexpr std::int32_t Disconnect            = 2;
    inline constexpr std::int32_t Finish                = 3;
    inline constexpr std::int32_t KeepAlive             = 4;
    inline constexpr std::int32_t Ping                  = 5;
    inline constexpr std::int32_t RegistryData          = 7;
    inline constexpr std::int32_t UpdateEnabledFeatures = 12;
    inline constexpr std::int32_t UpdateTags            = 13;
    inline constexpr std::int32_t SelectKnownPacks      = 14;
} // namespace ConfigurationClientbound

namespace ConfigurationServerbound {
    inline constexpr std::int32_t ClientInformation = 0;
    inline constexpr std::int32_t CustomPayload     = 2;
    inline constexpr std::int32_t Finish            = 3;
    inline constexpr std::int32_t KeepAlive         = 4;
    inline constexpr std::int32_t Pong              = 5;
    inline constexpr std::int32_t SelectKnownPacks  = 7;
} // namespace ConfigurationServerbound

namespace PlayClientbound {
    inline constexpr std::int32_t BundleDelimiter         = 0;
    inline constexpr std::int32_t AddEntity               = 1;
    inline constexpr std::int32_t BlockEntityData         = 6;
    inline constexpr std::int32_t BlockUpdate             = 8;
    inline constexpr std::int32_t ChangeDifficulty        = 10;
    inline constexpr std::int32_t ChunkBatchFinished      = 11;
    inline constexpr std::int32_t ChunkBatchStart         = 12;
    inline constexpr std::int32_t Commands                = 16;
    inline constexpr std::int32_t ContainerSetContent     = 18;
    inline constexpr std::int32_t ContainerSetSlot        = 20;
    inline constexpr std::int32_t CookieRequest           = 21;
    inline constexpr std::int32_t Disconnect              = 32;
    inline constexpr std::int32_t EntityPositionSync      = 35;
    inline constexpr std::int32_t ForgetLevelChunk        = 37;
    inline constexpr std::int32_t GameEvent               = 38;
    inline constexpr std::int32_t InitializeBorder        = 42;
    inline constexpr std::int32_t KeepAlive               = 43;
    inline constexpr std::int32_t LevelChunkWithLight     = 44;
    inline constexpr std::int32_t LightUpdate             = 47;
    inline constexpr std::int32_t Login                   = 48;
    inline constexpr std::int32_t MoveEntityPos           = 51;
    inline constexpr std::int32_t MoveEntityPosRot        = 52;
    inline constexpr std::int32_t MoveEntityRot           = 54;
    inline constexpr std::int32_t Ping                    = 59;
    inline constexpr std::int32_t PongResponse            = 60;
    inline constexpr std::int32_t PlayerAbilities         = 62;
    inline constexpr std::int32_t PlayerPosition          = 70;
    inline constexpr std::int32_t RemoveEntities          = 75;
    inline constexpr std::int32_t Respawn                 = 80;
    inline constexpr std::int32_t RotateHead              = 81;
    inline constexpr std::int32_t SectionBlocksUpdate     = 82;
    inline constexpr std::int32_t SetChunkCacheCenter     = 92;
    inline constexpr std::int32_t SetChunkCacheRadius     = 93;
    inline constexpr std::int32_t SetDefaultSpawnPosition = 95;
    inline constexpr std::int32_t SetExperience           = 101;
    inline constexpr std::int32_t SetHealth               = 102;
    inline constexpr std::int32_t SetHeldSlot             = 103;
    inline constexpr std::int32_t SetPlayerInventory      = 106;
    inline constexpr std::int32_t SetSimulationDistance   = 109;
    inline constexpr std::int32_t SetTitleSubtitle        = 110;
    inline constexpr std::int32_t SetTime                 = 111;
    inline constexpr std::int32_t SetTitleText            = 112;
    inline constexpr std::int32_t SetTitleAnimation       = 113;
    inline constexpr std::int32_t StartConfiguration      = 116;
    inline constexpr std::int32_t StoreCookie             = 118;
    inline constexpr std::int32_t TabList                 = 120;
    inline constexpr std::int32_t TeleportEntity          = 123;
    inline constexpr std::int32_t Transfer                = 127;
} // namespace PlayClientbound

namespace PlayServerbound {
    inline constexpr std::int32_t AcceptTeleportation       = 0;
    inline constexpr std::int32_t ChatCommand               = 6;
    inline constexpr std::int32_t ChatCommandSigned         = 7;
    inline constexpr std::int32_t ChatPacket                = 8;
    inline constexpr std::int32_t ChatSessionUpdate         = 9;
    inline constexpr std::int32_t ChunkBatchReceived        = 10;
    inline constexpr std::int32_t ClientTickEnd             = 12;
    inline constexpr std::int32_t ClientInformation         = 13;
    inline constexpr std::int32_t ConfigurationAcknowledged = 15;
    inline constexpr std::int32_t CookieResponse            = 20;
    inline constexpr std::int32_t Interact                  = 25;
    inline constexpr std::int32_t KeepAlive                 = 27;
    inline constexpr std::int32_t MovePlayerPos             = 29;
    inline constexpr std::int32_t MovePlayerPosRot          = 30;
    inline constexpr std::int32_t MovePlayerRot             = 31;
    inline constexpr std::int32_t MovePlayerStatusOnly      = 32;
    inline constexpr std::int32_t PingRequest               = 37;
    inline constexpr std::int32_t PlayerAction              = 40;
    inline constexpr std::int32_t PlayerInput               = 42;
    inline constexpr std::int32_t PlayerLoaded              = 43;
    inline constexpr std::int32_t Pong                      = 44;
    inline constexpr std::int32_t SetCarriedItem            = 52;
    inline constexpr std::int32_t Swing                     = 60;
    inline constexpr std::int32_t UseItemOn                 = 63;
    inline constexpr std::int32_t UseItem                   = 64;
    inline constexpr std::int32_t kMaxKnownId               = 65;
} // namespace PlayServerbound

} // namespace PacketId

namespace ComponentId {
    inline constexpr std::int32_t kRegistryCount           = 104;

    inline constexpr std::int32_t CustomData               = 0;
    inline constexpr std::int32_t MaxStackSize             = 1;
    inline constexpr std::int32_t MaxDamage                = 2;
    inline constexpr std::int32_t Damage                   = 3;
    inline constexpr std::int32_t Unbreakable              = 4;
    inline constexpr std::int32_t UseEffects               = 5;
    inline constexpr std::int32_t CustomName               = 6;
    inline constexpr std::int32_t MinimumAttackCharge      = 7;
    inline constexpr std::int32_t DamageType               = 8;
    inline constexpr std::int32_t ItemName                 = 9;
    inline constexpr std::int32_t ItemModel                = 10;
    inline constexpr std::int32_t Lore                     = 11;
    inline constexpr std::int32_t Rarity                   = 12;
    inline constexpr std::int32_t Enchantments             = 13;
    inline constexpr std::int32_t AttributeModifiers       = 16;
    inline constexpr std::int32_t TooltipDisplay           = 18;
    inline constexpr std::int32_t RepairCost               = 19;
    inline constexpr std::int32_t CreativeSlotLock         = 20;
    inline constexpr std::int32_t EnchantmentGlintOverride = 21;
    inline constexpr std::int32_t IntangibleProjectile     = 22;
    inline constexpr std::int32_t Food                     = 23;
    inline constexpr std::int32_t UseRemainder             = 25;
    inline constexpr std::int32_t DamageResistant          = 27;
    inline constexpr std::int32_t AttackRange              = 30;
    inline constexpr std::int32_t Enchantable              = 31;
    inline constexpr std::int32_t Glider                   = 34;
    inline constexpr std::int32_t TooltipStyle             = 35;
    inline constexpr std::int32_t PiercingWeapon           = 38;
    inline constexpr std::int32_t KineticWeapon            = 39;
    inline constexpr std::int32_t SwingAnimation           = 40;
    inline constexpr std::int32_t StoredEnchantments       = 41;
    inline constexpr std::int32_t DyedColor                = 42;
    inline constexpr std::int32_t MapColor                 = 43;
    inline constexpr std::int32_t MapId                    = 44;
    inline constexpr std::int32_t MapDecorations           = 45;
    inline constexpr std::int32_t MapPostProcessing        = 46;
    inline constexpr std::int32_t ChargedProjectiles       = 47;
    inline constexpr std::int32_t BundleContents           = 48;
    inline constexpr std::int32_t PotionContents           = 49;
    inline constexpr std::int32_t PotionDurationScale      = 50;
    inline constexpr std::int32_t SuspiciousStewEffects    = 51;
    inline constexpr std::int32_t DebugStickState          = 55;
    inline constexpr std::int32_t EntityData               = 56;
    inline constexpr std::int32_t BucketEntityData         = 57;
    inline constexpr std::int32_t BlockEntityData          = 58;
    inline constexpr std::int32_t OminousBottleAmplifier   = 61;
    inline constexpr std::int32_t ProvidesBannerPatterns   = 63;
    inline constexpr std::int32_t Recipes                  = 64;
    inline constexpr std::int32_t Profile                  = 68;
    inline constexpr std::int32_t NoteBlockSound           = 69;
    inline constexpr std::int32_t BaseColor                = 71;
    inline constexpr std::int32_t PotDecorations           = 72;
    inline constexpr std::int32_t Container                = 73;
    inline constexpr std::int32_t Lock                     = 76;
    inline constexpr std::int32_t ContainerLoot            = 77;
} // namespace ComponentId

} // namespace mc
