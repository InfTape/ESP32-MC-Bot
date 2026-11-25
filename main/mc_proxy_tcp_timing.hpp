#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#include "mc_proxy_transport.hpp"

namespace mc_proxy_transport {

// Serial numbers are compared within half of the TCP sequence space.
inline bool Before(std::uint32_t a, std::uint32_t b)
{
    return (a - b) > 0x7fffffffU;
}

class TcpTiming {
public:
    void Reset(std::uint32_t last_ack)
    {
        next_ack_ = ack_count_ = next_gap_ = gap_count_ = 0;
        gap_start_us_ = last_data_us_ = evicted_gap_end_us_ = 0;
        last_ack_ = last_ack;
        traffic_.fill({});
    }

    void ObserveAck(std::uint32_t sequence, std::uint32_t next_sent, std::int64_t now_us)
    {
        if (!Before(last_ack_, sequence) || Before(next_sent, sequence)) return;
        acks_[next_ack_] = {last_ack_, sequence, now_us};
        next_ack_ = (next_ack_ + 1) % acks_.size();
        ack_count_ = std::min(ack_count_ + 1, acks_.size());
        last_ack_ = sequence;
    }

    void ObserveProgress(std::uint32_t next_received)
    {
        if (!gap_start_us_ || Before(next_received, gap_end_sequence_)) return;
        if (gap_count_ == gaps_.size()) evicted_gap_end_us_ = gaps_[next_gap_].end_us;
        gaps_[next_gap_] = {gap_start_us_, last_data_us_};
        next_gap_ = (next_gap_ + 1) % gaps_.size();
        gap_count_ = std::min(gap_count_ + 1, gaps_.size());
        gap_start_us_ = 0;
    }

    void ObserveData(std::uint32_t sequence, std::uint32_t bytes,
                     std::uint32_t next_received, std::uint32_t window, std::int64_t now_us)
    {
        if (auto* bucket = TrafficAt(now_us)) {
            const auto offset_us = static_cast<std::uint16_t>(now_us % kSlotUs);
            if (bucket->tcp_rx_bytes == 0) {
                bucket->first_rx_us = offset_us;
            } else {
                const auto quiet = static_cast<std::uint16_t>(offset_us - bucket->last_rx_us);
                bucket->max_idle_us = std::max(bucket->max_idle_us, quiet);
            }
            bucket->last_rx_us = offset_us;
            bucket->tcp_rx_bytes += bytes;
        }

        last_data_us_ = now_us;
        const std::uint32_t offset = sequence - next_received;
        if (offset == 0 || offset >= window) return;
        const auto end = sequence + std::min(bytes, window - offset);
        if (!gap_start_us_) {
            gap_start_us_ = now_us;
            gap_end_sequence_ = end;
        } else if (Before(gap_end_sequence_, end)) {
            gap_end_sequence_ = end;
        }
    }

    void ObserveChunk(std::uint32_t wire_bytes, std::int64_t received_us)
    {
        if (auto* bucket = TrafficAt(received_us)) {
            ++bucket->chunks;
            bucket->chunk_wire_bytes += wire_bytes;
        }
    }

    bool HasOpenGap() const { return gap_start_us_ != 0; }

    Timing Read(std::uint32_t ping_end, std::int64_t sent_us, std::int64_t reply_us) const
    {
        Timing result;
        for (std::size_t i = 0; i < ack_count_; ++i) {
            const auto& ack = acks_[(next_ack_ + acks_.size() - 1 - i) % acks_.size()];
            if (Before(ack.end, ping_end) || ack.at_us < sent_us) break;
            if (Before(ack.start, ping_end) && ack.at_us <= reply_us) {
                result.ack_us = ack.at_us - sent_us;
                result.post_ack = SummarizeTraffic(ack.at_us, reply_us);
                break;
            }
        }
        if (evicted_gap_end_us_ > sent_us) return result;
        result.rx_gap_us = gap_start_us_ ? Overlap(sent_us, reply_us, gap_start_us_, reply_us) : 0;
        for (std::size_t i = 0; i < gap_count_; ++i) {
            const auto& gap = gaps_[(next_gap_ + gaps_.size() - 1 - i) % gaps_.size()];
            if (gap.end_us <= sent_us) break;
            result.rx_gap_us += Overlap(sent_us, reply_us, gap.start_us, gap.end_us);
        }
        return result;
    }

private:
    static constexpr std::int64_t kSlotUs = 25000;
    struct Ack { std::uint32_t start, end; std::int64_t at_us; };
    struct Gap { std::int64_t start_us, end_us; };
    struct TrafficBucket {
        std::int64_t slot = -1;
        std::uint32_t tcp_rx_bytes = 0;
        std::uint32_t chunks = 0;
        std::uint32_t chunk_wire_bytes = 0;
        std::uint16_t first_rx_us = 0, last_rx_us = 0, max_idle_us = 0;
    };

    TrafficBucket* TrafficAt(std::int64_t at_us)
    {
        const auto slot = at_us / kSlotUs;
        auto& bucket = traffic_[slot % traffic_.size()];
        if (bucket.slot > slot) return nullptr;
        if (bucket.slot != slot) bucket = {.slot = slot};
        return &bucket;
    }

    Traffic SummarizeTraffic(std::int64_t ack_us, std::int64_t reply_us) const
    {
        // Whole buckets keep all counters inside the requested interval.
        const auto begin = (ack_us + kSlotUs - 1) / kSlotUs;
        const auto end = reply_us / kSlotUs;
        if (end <= begin || end - begin >= static_cast<std::int64_t>(traffic_.size())) return {};
        Traffic result{};
        result.window_us = static_cast<std::uint32_t>((end - begin) * kSlotUs);
        auto last_data_us = begin * kSlotUs;
        for (auto slot = begin; slot < end; ++slot) {
            const auto& bucket = traffic_[slot % traffic_.size()];
            if (bucket.slot > slot) return {}; // The bucket was overwritten before this read.
            if (bucket.slot != slot) continue;
            result.tcp_rx_bytes += bucket.tcp_rx_bytes;
            result.chunks += bucket.chunks;
            result.chunk_wire_bytes += bucket.chunk_wire_bytes;
            if (!bucket.tcp_rx_bytes) continue;
            const auto idle_us = slot * kSlotUs + bucket.first_rx_us - last_data_us;
            result.max_rx_idle_us = std::max({result.max_rx_idle_us,
                static_cast<std::uint32_t>(idle_us), static_cast<std::uint32_t>(bucket.max_idle_us)});
            last_data_us = slot * kSlotUs + bucket.last_rx_us;
        }
        const auto trailing_idle_us = static_cast<std::uint32_t>(end * kSlotUs - last_data_us);
        result.max_rx_idle_us = std::max(result.max_rx_idle_us, trailing_idle_us);
        return result;
    }

    static std::int64_t Overlap(std::int64_t from, std::int64_t to,
                                std::int64_t start, std::int64_t end)
    {
        return std::max<std::int64_t>(0, std::min(to, end) - std::max(from, start));
    }

    std::array<Ack, 128> acks_{};
    std::array<Gap, 32> gaps_{};
    std::array<TrafficBucket, 256> traffic_{}; // Covers 6.4 s. Ping traces expire at 5 s.
    std::size_t next_ack_ = 0, ack_count_ = 0;
    std::size_t next_gap_ = 0, gap_count_ = 0;
    std::uint32_t last_ack_ = 0, gap_end_sequence_ = 0;
    std::int64_t gap_start_us_ = 0, last_data_us_ = 0, evicted_gap_end_us_ = 0;
};

} // namespace mc_proxy_transport
