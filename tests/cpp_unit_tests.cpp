// cpp_unit_tests.cpp ── 纯 C++20 核心模块宿主机单元测试（零 ESP-IDF 依赖）

#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "app/app_limits.hpp"
#include "app/movement_physics.hpp"
#include "protocol/chunk_palette.hpp"
#include "protocol/entity_tracker.hpp"
#include "protocol/mc_wire.hpp"
#include "protocol/protocol_ids.hpp"
#include "protocol/registry_tables.hpp"
#include "protocol/slot_reader.hpp"
#include "protocol/text_component.hpp"
#include "proxy/mc_proxy_tcp_timing.hpp"

namespace {

void TestWirePrimitives()
{
    const std::int32_t cases[] = {
        0, 1, 127, 128, 255, 25565, 2097151, -1, -2147483648, 2147483647,
    };
    for (const std::int32_t want : cases) {
        mc::Bytes buf;
        mc::AppendVarInt(buf, want);
        std::size_t off = 0;
        const std::int32_t got = mc::ReadVarInt(buf, off);
        assert(got == want && off == buf.size());
    }

    // Truncated VarInt must throw
    bool threw = false;
    try {
        const mc::Bytes bad{0x80};
        std::size_t off = 0;
        (void)mc::ReadVarInt(bad, off);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    assert(threw);

    // 6-byte VarInt must throw
    threw = false;
    try {
        const mc::Bytes bad{0x80, 0x80, 0x80, 0x80, 0x80, 0x01};
        std::size_t off = 0;
        (void)mc::ReadVarInt(bad, off);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    assert(threw);

    mc::Bytes primitives;
    mc::AppendInt16(primitives, static_cast<std::uint16_t>(-12345));
    mc::AppendInt32(primitives, -123456789);
    mc::AppendInt64(primitives, -123456789012345LL);
    mc::AppendFloat(primitives, -3.5F);
    mc::AppendDouble(primitives, 1234.5625);
    assert(mc::ReadInt16(primitives, 0) == -12345);
    assert(mc::ReadInt32(primitives, 2) == -123456789);
    assert(mc::ReadInt64(primitives, 6) == -123456789012345LL);
    assert(mc::ReadFloat(primitives, 14) == -3.5F);
    assert(mc::ReadDouble(primitives, 18) == 1234.5625);

    // BlockPos bit-packing check (including negative coordinates)
    const std::int64_t pos = mc::EncodeBlockPos(-100, -64, 250);
    const auto ux = static_cast<std::uint64_t>(pos) >> 38;
    const auto uz = (static_cast<std::uint64_t>(pos) >> 12) & 0x3FFFFFFULL;
    const auto uy = static_cast<std::uint64_t>(pos) & 0xFFFULL;
    const auto sx = static_cast<std::int32_t>(ux) - ((ux & (1ULL << 25)) ? (1 << 26) : 0);
    const auto sz = static_cast<std::int32_t>(uz) - ((uz & (1ULL << 25)) ? (1 << 26) : 0);
    const auto sy = static_cast<std::int32_t>(uy) - ((uy & (1ULL << 11)) ? (1 << 12) : 0);
    assert(sx == -100 && sy == -64 && sz == 250);
}

void TestMovementPhysics()
{
    const double expected_curve[] = {
        0.098000004887581,
        0.151508013771296,
        0.180723390015247,
        0.196674987297264,
        0.205384560424885,
        0.210139987904922,
    };
    double speed = 0.0;
    for (const double want : expected_curve) {
        speed += bot_physics::kWalkAcceleration;
        assert(std::abs(speed - want) < 1e-12);
        speed *= bot_physics::kGroundInertia;
    }

    for (const double target : {0.25, 0.5, 1.0, 2.0, 5.0, 10.0, 32.0}) {
        double remaining = target;
        double cur_speed = 0.0;
        double moved = 0.0;
        int ticks = 0;
        bool settled = false;
        for (int t = 1; t <= 1000; ++t) {
            const auto step = bot_physics::StepWalkController(remaining, cur_speed);
            moved += step.step;
            remaining = step.next_remaining;
            cur_speed = step.next_speed;
            if (step.finished) {
                ticks = t;
                settled = true;
                break;
            }
        }
        assert(settled);
        assert(std::abs(moved - target) < 0.11);
        assert(ticks < 200);
    }

    assert(bot_physics::kJumpArc.size() == 12);
    assert(bot_physics::kJumpArc.back() == 0.0);
}

void TestSlotReader()
{
    // 1. Empty slot (count = 0)
    {
        const mc::Bytes empty{0x00};
        mc::SlotReader reader(empty, 0);
        mc::SlotInfo info{};
        bool tail_ok = false;
        assert(reader.ReadSlot(&info, &tail_ok));
        assert(!info.present && tail_ok && reader.offset() == 1);
    }

    // 2. Populated slot with Damage + Unbreakable + Enchantments + ResolvableProfile (complete)
    {
        mc::Bytes data;
        mc::AppendVarInt(data, 16); // count
        mc::AppendVarInt(data, 812); // item_id
        mc::AppendVarInt(data, 4);   // 4 added components
        mc::AppendVarInt(data, 1);   // 1 removed component

        // Component 1: Damage = 42
        mc::AppendVarInt(data, mc::ComponentId::Damage);
        mc::AppendVarInt(data, 42);

        // Component 2: Unbreakable (empty)
        mc::AppendVarInt(data, mc::ComponentId::Unbreakable);

        // Component 3: Enchantments (1 pair: id=10, level=3)
        mc::AppendVarInt(data, mc::ComponentId::Enchantments);
        mc::AppendVarInt(data, 1);
        mc::AppendVarInt(data, 10);
        mc::AppendVarInt(data, 3);

        // Component 4: 1.21.11 Profile (type=1 complete: UUID + name + 0 props + skin patch)
        mc::AppendVarInt(data, mc::ComponentId::Profile);
        mc::AppendVarInt(data, 1);
        data.insert(data.end(), 16, 0xAA); // UUID
        mc::AppendString(data, "Steve");
        mc::AppendVarInt(data, 0);         // 0 properties
        data.insert(data.end(), {0, 0, 0, 0}); // body?, cape?, elytra?, model? = none

        // Removed component: Lore
        mc::AppendVarInt(data, mc::ComponentId::Lore);

        // Trailing empty slot in same packet
        mc::AppendVarInt(data, 0);

        mc::SlotReader reader(data, 0);
        mc::SlotInfo first{}, second{};
        bool tail_ok = false;
        assert(reader.ReadSlot(&first, &tail_ok));
        assert(first.present && first.item_id == 812 && first.count == 16 && tail_ok);
        assert(reader.ReadSlot(&second, &tail_ok));
        assert(!second.present && tail_ok && reader.offset() == data.size());
    }

    // 3. Unsupported component preserves item_id/count but sets tail_ok = false
    {
        mc::Bytes data;
        mc::AppendVarInt(data, 1);
        mc::AppendVarInt(data, 500);
        mc::AppendVarInt(data, 1); // 1 component
        mc::AppendVarInt(data, 0);
        mc::AppendVarInt(data, 75); // unhandled complex component ID (e.g. trim/book)
        data.insert(data.end(), {0xDE, 0xAD, 0xBE, 0xEF});

        mc::SlotReader reader(data, 0);
        mc::SlotInfo info{};
        bool tail_ok = true;
        assert(reader.ReadSlot(&info, &tail_ok));
        assert(info.present && info.item_id == 500 && info.count == 1);
        assert(!tail_ok);
    }
}

void AppendNbtString(mc::Bytes& out, const std::string& s)
{
    mc::AppendInt16(out, static_cast<std::uint16_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

void TestTextComponent()
{
    // Root unnamed TAG_Compound (10): { "text": "Queue: ", "extra": [ TAG_String "#12\n" ], "color": "gold" }
    mc::Bytes nbt;
    nbt.push_back(10); // Root compound

    nbt.push_back(8); // TAG_String
    AppendNbtString(nbt, "color");
    AppendNbtString(nbt, "gold"); // Should NOT be captured!

    nbt.push_back(8); // TAG_String
    AppendNbtString(nbt, "text");
    AppendNbtString(nbt, "  Queue: ");

    nbt.push_back(9); // TAG_List
    AppendNbtString(nbt, "extra");
    nbt.push_back(8); // List of TAG_String
    mc::AppendInt32(nbt, 1);
    AppendNbtString(nbt, "#12\n");

    nbt.push_back(0); // TAG_End

    std::string text;
    assert(mc::ParseTextComponent(nbt, 0, &text));
    assert(text == "Queue: #12");
}

void TestEntityTracker()
{
    using namespace mc::PacketId::PlayClientbound;
    mc::EntityTracker tracker;

    auto add_entity = [&](std::int32_t id, double x, double y, double z) {
        mc::Bytes pkt;
        mc::AppendVarInt(pkt, AddEntity);
        const std::size_t off = pkt.size();
        mc::AppendVarInt(pkt, id);
        pkt.insert(pkt.end(), 16, 0); // UUID
        mc::AppendVarInt(pkt, 1);     // entity type
        mc::AppendDouble(pkt, x);
        mc::AppendDouble(pkt, y);
        mc::AppendDouble(pkt, z);
        assert(mc::EntityTracker::IsEntityPacket(AddEntity));
        assert(tracker.HandlePacket(AddEntity, pkt, off));
    };

    // Entity 10: item drop at 1.0m (never rotates -> non-living -> MUST NOT be attacked)
    add_entity(10, 1.0, 64.0, 0.0);
    // Entity 20: zombie at 2.5m (rotates head -> living)
    add_entity(20, 2.5, 64.0, 0.0);
    // Entity 30: skeleton at 4.0m (rotates head -> living, but out of 3m reach)
    add_entity(30, 4.0, 64.0, 0.0);

    assert(tracker.size() == 3);
    assert(!tracker.FindNearestLiving(0.0, 64.0, 0.0).found);

    // Mark 20 and 30 as living via RotateHead
    for (const std::int32_t id : {20, 30}) {
        mc::Bytes rot;
        mc::AppendVarInt(rot, id);
        rot.push_back(64);
        assert(tracker.HandlePacket(RotateHead, rot, 0));
    }

    const auto hit = tracker.FindNearestLiving(0.0, 64.0, 0.0);
    assert(hit.found && hit.entity_id == 20 && std::abs(hit.distance - 2.5) < 1e-9);

    // Remove entity 20
    mc::Bytes rem;
    mc::AppendVarInt(rem, 1);
    mc::AppendVarInt(rem, 20);
    assert(tracker.HandlePacket(RemoveEntities, rem, 0));
    assert(tracker.size() == 2);
    assert(!tracker.FindNearestLiving(0.0, 64.0, 0.0).found);
}

mc::Bytes BuildTestChunkPayload(std::int32_t cx, std::int32_t cz)
{
    auto make_section_uniform = [](std::int32_t state) {
        mc::Bytes s{0, 0}; // block count = 0
        s.push_back(0);    // bpe = 0 (single-value block palette)
        mc::AppendVarInt(s, state);
        s.push_back(0);    // bpe = 0 (uniform biome)
        s.push_back(0);
        return s;
    };

    mc::Bytes sections;
    // Section 0 (Y -64..-49): bedrock/stone state 23
    const auto s0 = make_section_uniform(23);
    sections.insert(sections.end(), s0.begin(), s0.end());
    // Sections 1..23: air (0)
    const auto s_air = make_section_uniform(0);
    for (int i = 1; i < 24; ++i)
        sections.insert(sections.end(), s_air.begin(), s_air.end());

    mc::Bytes payload;
    mc::AppendInt32(payload, cx);
    mc::AppendInt32(payload, cz);
    mc::AppendVarInt(payload, 0); // 0 heightmaps
    mc::AppendVarInt(payload, static_cast<std::int32_t>(sections.size()));
    payload.insert(payload.end(), sections.begin(), sections.end());
    return payload;
}

void TestChunkPaletteAndRegistry()
{
    const mc::Bytes payload = BuildTestChunkPayload(2, -3);

    std::array<std::uint16_t, 256> layer{};
    int y0 = -64;
    assert(mc::DecodeChunkSlab(payload, y0, layer));
    assert(y0 == -64 && layer[0] == 23 && layer[255] == 23);

    mc::SingleChunkCache cache;
    // Mismatched chunk coordinates should be ignored
    assert(!cache.StoreIfCurrent(payload, 0, 0));
    assert(!cache.GetStatus(true, 32.5, -47.5).cached);

    // Matching chunk (2, -3) covers X in [32, 48), Z in [-48, -32)
    assert(cache.StoreIfCurrent(payload, 2, -3));
    const auto st_in = cache.GetStatus(true, 33.0, -47.0);
    assert(st_in.cached && st_in.current && st_in.sections == 24 && st_in.base_y == -64);

    std::array<std::uint16_t, 384> col{};
    std::int32_t base_y = 0;
    const int n = cache.GetColumnStates(true, 33.0, -47.0, col.data(), 384, &base_y);
    assert(n == 384 && base_y == -64 && col[0] == 23 && col[15] == 23 && col[16] == 0);

    // Walking outside chunk marks current = false and stops column reads
    const auto st_out = cache.GetStatus(true, 49.0, -47.0);
    assert(st_out.cached && !st_out.current);
    assert(cache.GetColumnStates(true, 49.0, -47.0, col.data(), 384, &base_y) == 0);

    // Registry table boundary checks
    assert(std::strcmp(mc::registry::BlockName(0), "air") == 0);
    assert(std::strcmp(mc::registry::BlockName(29670), "firefly_bush") == 0);
    assert(std::strcmp(mc::registry::BlockName(29671), "unknown") == 0);
    assert(std::strcmp(mc::registry::ItemName(0), "unknown") == 0);
    assert(std::strcmp(mc::registry::ItemName(1), "stone") == 0);
}

void TestTcpTiming()
{
    mc_proxy_transport::TcpTiming timing;
    timing.Reset(0xfffffff0U);
    timing.ObserveAck(0xfffffff8U, 10, 1100);
    timing.ObserveAck(8, 10, 1230);
    assert(timing.Read(0xfffffff4U, 1000, 2000).ack_us == 100);
    assert(timing.Read(0, 1000, 2000).ack_us == 230);
}

} // namespace

int main()
{
    TestWirePrimitives();
    TestMovementPhysics();
    TestSlotReader();
    TestTextComponent();
    TestEntityTracker();
    TestChunkPaletteAndRegistry();
    TestTcpTiming();
    std::cout << "PASS: all C++20 core unit tests passed\n";
    return 0;
}
