// entity_tracker.cpp ── 有界实体位置追踪与活体近战目标筛选器实现

#include "protocol/entity_tracker.hpp"

#include <cmath>

#include "protocol/mc_wire.hpp"
#include "protocol/protocol_ids.hpp"

namespace mc {

bool EntityTracker::IsEntityPacket(const std::int32_t pid)
{
    using namespace PacketId::PlayClientbound;
    switch (pid) {
    case AddEntity:
    case EntityPositionSync:
    case TeleportEntity:
    case MoveEntityPos:
    case MoveEntityPosRot:
    case MoveEntityRot:
    case RotateHead:
    case RemoveEntities:
        return true;
    default:
        return false;
    }
}

bool EntityTracker::HandlePacket(const std::int32_t pid,
                                 std::span<const std::uint8_t> pkt,
                                 const std::size_t off)
{
    using namespace PacketId::PlayClientbound;

    if (pid == AddEntity) {
        std::size_t o = off;
        const std::int32_t eid = ReadVarInt(pkt, o);
        if (pkt.size() - o < 16) return true;
        o += 16;            // UUID
        (void)ReadVarInt(pkt, o); // entity type
        const double ex = ReadDouble(pkt, o);
        const double ey = ReadDouble(pkt, o + 8);
        const double ez = ReadDouble(pkt, o + 16);
        if (entities_.size() < kMaxTracked || entities_.count(eid) != 0)
            entities_[eid] = TrackedEntity{ex, ey, ez, false};
        return true;
    }

    if (pid == EntityPositionSync || pid == TeleportEntity) {
        std::size_t o = off;
        const std::int32_t eid = ReadVarInt(pkt, o);
        const double ex = ReadDouble(pkt, o);
        const double ey = ReadDouble(pkt, o + 8);
        const double ez = ReadDouble(pkt, o + 16);
        const auto it = entities_.find(eid);
        if (it != entities_.end()) {
            it->second.x = ex;
            it->second.y = ey;
            it->second.z = ez;
        }
        return true;
    }

    if (pid == MoveEntityPos || pid == MoveEntityPosRot) {
        std::size_t o = off;
        const std::int32_t eid = ReadVarInt(pkt, o);
        const double dx = ReadInt16(pkt, o)     / 4096.0;
        const double dy = ReadInt16(pkt, o + 2) / 4096.0;
        const double dz = ReadInt16(pkt, o + 4) / 4096.0;
        const auto it = entities_.find(eid);
        if (it != entities_.end()) {
            it->second.x += dx;
            it->second.y += dy;
            it->second.z += dz;
            if (pid == MoveEntityPosRot)
                it->second.living = true;
        }
        return true;
    }

    if (pid == MoveEntityRot || pid == RotateHead) {
        std::size_t o = off;
        const std::int32_t eid = ReadVarInt(pkt, o);
        const auto it = entities_.find(eid);
        if (it != entities_.end())
            it->second.living = true;
        return true;
    }

    if (pid == RemoveEntities) {
        std::size_t o = off;
        const std::int32_t count = ReadVarInt(pkt, o);
        for (std::int32_t i = 0; i < count; ++i)
            entities_.erase(ReadVarInt(pkt, o));
        return true;
    }

    return false;
}

AttackTarget EntityTracker::FindNearestLiving(const double player_x,
                                              const double player_y,
                                              const double player_z,
                                              const double max_reach) const
{
    AttackTarget target{};
    double best = max_reach * max_reach;
    for (const auto& [eid, e] : entities_) {
        if (!e.living) continue;
        const double dx = e.x - player_x;
        const double dy = e.y - player_y;
        const double dz = e.z - player_z;
        const double d2 = dx * dx + dy * dy + dz * dz;
        if (d2 <= best) {
            best = d2;
            target.found = true;
            target.entity_id = eid;
        }
    }
    if (target.found) target.distance = std::sqrt(best);
    return target;
}

} // namespace mc
