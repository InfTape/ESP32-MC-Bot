// chunk_palette.cpp ── Minecraft 1.21.5+ 区块调色板解码与单区块缓存实现

#include "protocol/chunk_palette.hpp"

#include <algorithm>
#include <cmath>

namespace mc {
namespace {

// 有界游标：解析 sections 缓冲（调色板容器），全程不抛异常
struct ChunkCursor {
    std::span<const std::uint8_t> b;
    std::size_t pos;

    bool U8(std::uint8_t* v)
    {
        if (pos >= b.size()) return false;
        *v = b[pos++];
        return true;
    }

    bool VarInt(std::int32_t* v)
    {
        std::uint32_t r = 0;
        for (unsigned i = 0; i < 5; ++i) {
            std::uint8_t byte = 0;
            if (!U8(&byte)) return false;
            r |= static_cast<std::uint32_t>(byte & 0x7FU) << (7U * i);
            if ((byte & 0x80U) == 0) {
                *v = static_cast<std::int32_t>(r);
                return true;
            }
        }
        return false;
    }

    bool Skip(const std::size_t n)
    {
        if (b.size() - pos < n) return false;
        pos += n;
        return true;
    }
};

// 1.21.5+：调色板容器的 data 数组无长度前缀，长度按 bpe 推算
inline std::size_t PalettedLongs(const int bpe, const int entries)
{
    const int per_long = 64 / bpe;
    return static_cast<std::size_t>((entries + per_long - 1) / per_long);
}

bool WalkPaletted(ChunkCursor& c, const int entries, const int indirect_max,
                  const int want_index, std::int32_t* out,
                  std::span<std::uint16_t> slab = {})
{
    std::uint8_t bpe = 0;
    if (!c.U8(&bpe) || bpe > 31) return false;

    if (bpe == 0) { // 单值调色板
        std::int32_t value = 0;
        if (!c.VarInt(&value)) return false;
        if (out) *out = value;
        std::ranges::fill(slab, static_cast<std::uint16_t>(value));
        return true;
    }

    std::int32_t palette[256];
    std::int32_t palette_len = -1; // -1 = 直接编码
    if (bpe <= indirect_max) {     // 间接调色板
        if (!c.VarInt(&palette_len) || palette_len < 0 || palette_len > 256) return false;
        for (std::int32_t i = 0; i < palette_len; ++i)
            if (!c.VarInt(&palette[i])) return false;
    }

    const int per_long = 64 / bpe;
    const std::size_t longs = PalettedLongs(bpe, entries);
    const std::size_t data_start = c.pos;
    if (!c.Skip(longs * 8)) return false;

    if (want_index >= 0) {
        const int end = want_index + (out ? 1 : static_cast<int>(slab.size()));
        const std::uint64_t mask = (1ULL << bpe) - 1;
        for (int index = want_index; index < end;) {
            const auto li = static_cast<std::size_t>(index / per_long);
            std::uint64_t word = 0;
            for (const std::uint8_t byte : c.b.subspan(data_start + li * 8, 8))
                word = (word << 8U) | byte;
            word >>= (index % per_long) * bpe;
            const int word_end = std::min(end, (index / per_long + 1) * per_long);
            for (; index < word_end; ++index, word >>= bpe) {
                auto value = static_cast<std::int32_t>(word & mask);
                if (palette_len >= 0) value = value < palette_len ? palette[value] : 0;
                if (out) *out = value;
                else slab[index - want_index] = static_cast<std::uint16_t>(value);
            }
        }
    }
    return true;
}

bool WalkSection(ChunkCursor& c, const int want_block, std::int32_t* out,
                 std::span<std::uint16_t> slab = {})
{
    if (!c.Skip(2)) return false; // block count (short)
    if (!WalkPaletted(c, 4096, 8, want_block, out, slab)) return false;
    return WalkPaletted(c, 64, 3, -1, nullptr); // 生物群系（仅跳过）
}

} // namespace

int ChunkBaseY(const int sections)
{
    return sections == 24 ? -64 : 0;
}

std::span<const std::uint8_t> ExtractChunkSections(std::span<const std::uint8_t> payload)
{
    ChunkCursor cursor{payload, 0};
    std::int32_t count = 0;
    if (!cursor.Skip(8) || !cursor.VarInt(&count) || count < 0) return {};
    for (int i = 0; i < count; ++i) {
        std::int32_t type = 0;
        std::int32_t longs = 0;
        if (!cursor.VarInt(&type) || !cursor.VarInt(&longs) || longs < 0 ||
            static_cast<std::size_t>(longs) > (payload.size() - cursor.pos) / 8)
            return {};
        cursor.Skip(static_cast<std::size_t>(longs) * 8);
    }
    std::int32_t size = 0;
    if (!cursor.VarInt(&size) || size <= 0 ||
        static_cast<std::size_t>(size) > payload.size() - cursor.pos)
        return {};
    return payload.subspan(cursor.pos, static_cast<std::size_t>(size));
}

int CountChunkSections(std::span<const std::uint8_t> sections_data)
{
    ChunkCursor cursor{sections_data, 0};
    int sections = 0;
    while (cursor.pos < sections_data.size()) {
        if (!WalkSection(cursor, -1, nullptr)) return 0;
        ++sections;
    }
    return sections;
}

bool DecodeChunkSlab(std::span<const std::uint8_t> payload, int& y0,
                     std::span<std::uint16_t> states)
{
    const auto data = ExtractChunkSections(payload);
    const int sections = CountChunkSections(data);
    if (states.empty() || states.size() % 256 ||
        states.size() / 256 > static_cast<std::size_t>(sections * 16))
        return false;
    const int count = static_cast<int>(states.size() / 256);
    const int base = ChunkBaseY(sections);
    y0 = std::clamp(y0, base, base + sections * 16 - count);
    const int first = y0 - base;
    const int end = first + count;
    ChunkCursor cursor{data, 0};
    for (int row = 0; row < end; row += 16) {
        const int lo = std::max(row, first);
        const int hi = std::min(row + 16, end);
        if (lo >= hi) {
            if (!WalkSection(cursor, -1, nullptr)) return false;
        } else if (!WalkSection(cursor, (lo - row) * 256, nullptr,
                                states.subspan(static_cast<std::size_t>(lo - first) * 256,
                                               static_cast<std::size_t>(hi - lo) * 256))) {
            return false;
        }
    }
    return true;
}

bool SingleChunkCache::StoreIfCurrent(std::span<const std::uint8_t> payload,
                                      const std::int32_t target_cx,
                                      const std::int32_t target_cz)
{
    if (payload.size() < 8) return false;
    const std::int32_t cx = ReadInt32(payload, 0);
    const std::int32_t cz = ReadInt32(payload, 4);
    if (cx != target_cx || cz != target_cz) return false;

    const auto data = ExtractChunkSections(payload);
    const int sections = CountChunkSections(data);
    if (sections == 0) return false;

    Bytes saved(data.begin(), data.end());
    known_ = true;
    cx_ = cx;
    cz_ = cz;
    sections_ = sections;
    data_ = std::move(saved);
    return true;
}

ChunkStatus SingleChunkCache::GetStatus(const bool has_position,
                                        const double player_x,
                                        const double player_z) const
{
    ChunkStatus st{};
    st.cached = known_;
    if (!known_) return st;
    st.cx = cx_;
    st.cz = cz_;
    st.sections = sections_;
    st.base_y = ChunkBaseY(sections_);
    st.data_bytes = data_.size();
    if (has_position) {
        const auto mx = static_cast<std::int32_t>(std::floor(player_x / 16.0));
        const auto mz = static_cast<std::int32_t>(std::floor(player_z / 16.0));
        st.current = (mx == cx_ && mz == cz_);
    }
    return st;
}

int SingleChunkCache::GetColumnStates(const bool has_position,
                                      const double player_x,
                                      const double player_z,
                                      std::uint16_t* out, const int max,
                                      std::int32_t* base_y) const
{
    if (!known_ || !has_position) return 0;
    if (static_cast<std::int32_t>(std::floor(player_x / 16.0)) != cx_ ||
        static_cast<std::int32_t>(std::floor(player_z / 16.0)) != cz_)
        return 0;

    const int lx = static_cast<std::int32_t>(std::floor(player_x)) & 15;
    const int lz = static_cast<std::int32_t>(std::floor(player_z)) & 15;
    *base_y = ChunkBaseY(sections_);

    int written = 0;
    ChunkCursor cursor{data_, 0};
    for (std::int32_t s = 0; s < sections_; ++s) {
        const std::size_t section_start = cursor.pos;
        for (int ly = 0; ly < 16 && written < max; ++ly) {
            ChunkCursor c2{data_, section_start};
            std::int32_t state = 0;
            if (!WalkSection(c2, (ly * 16 + lz) * 16 + lx, &state)) return written;
            out[written++] = static_cast<std::uint16_t>(state);
        }
        if (!WalkSection(cursor, -1, nullptr)) break;
    }
    return written;
}

bool SingleChunkCache::GetSlabLayer(const bool has_position,
                                    const double player_x,
                                    const double player_z,
                                    const std::int32_t world_y,
                                    std::uint16_t* out256) const
{
    if (!known_ || !has_position) return false;
    if (static_cast<std::int32_t>(std::floor(player_x / 16.0)) != cx_ ||
        static_cast<std::int32_t>(std::floor(player_z / 16.0)) != cz_)
        return false;

    const std::int32_t base = ChunkBaseY(sections_);
    const std::int32_t iy = world_y - base;
    if (iy < 0 || iy >= sections_ * 16) return false;
    const std::int32_t s = iy / 16;
    const int ly = iy % 16;

    ChunkCursor cursor{data_, 0};
    for (std::int32_t i = 0; i < s; ++i)
        if (!WalkSection(cursor, -1, nullptr)) return false;
    return WalkSection(cursor, ly * 256, nullptr, {out256, 256});
}

} // namespace mc
