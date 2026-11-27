#pragma once
// mc_proxy.hpp ── 局域网原版客户端接管代理管理接口与区块地图缓存查询

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "protocol/protocol_ids.hpp"
#include "protocol/upstream_bridge.hpp"
#include "sdkconfig.h"

namespace mc_proxy {

inline constexpr int kMapDiameter = 2 * mc::kViewDistance + 1;

struct ChunkMap {
    std::int32_t x, z;
    std::uint32_t world;
    // Rows run from north to south, columns from west to east.
    std::array<bool, kMapDiameter * kMapDiameter> cached;
};

enum class MapChunkResult { Ok, Missing, NoMemory, Invalid };

#if CONFIG_MC_PROXY_ENABLE
void Start(const std::string& device_ip);
bool Available();
std::size_t DefaultAccount();
void SetDefaultAccount(std::size_t account);
bool ForAccount(std::size_t account);

/// 为指定账号获取上游代理桥接实例（未绑定代理时返回 nullptr）
mc::IUpstreamBridge* BridgeForAccount(std::size_t account);

bool GetChunkMap(std::size_t account, ChunkMap& map);
MapChunkResult ReadMapChunk(std::size_t account, std::uint32_t world,
                            std::int32_t x, std::int32_t z, int& y0,
                            std::span<std::uint16_t> states);

// 供代理桥接与宿主机集成测试驱动上游生命周期
void UpstreamStarted(std::size_t account);
void UpstreamEnded();
void TrackPosition(double x, double z);
#else
inline bool Available() { return false; }
inline bool ForAccount(std::size_t) { return false; }
inline mc::IUpstreamBridge* BridgeForAccount(std::size_t) { return nullptr; }
#endif

} // namespace mc_proxy
