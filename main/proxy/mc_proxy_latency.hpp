#pragma once

#include <cstddef>
#include <cstdint>

#include "proxy/mc_proxy_transport.hpp"

namespace mc_proxy_latency {

inline constexpr std::size_t kSampleCapacity = 512;
inline constexpr std::size_t kSpikeCapacity = 16;

struct Sample {
    std::int64_t completed_us = 0;
    std::uint32_t sequence = 0;
    std::uint32_t upstream_us = 0;
    std::int32_t ping_ack_us = -1;
    std::int32_t rx_gap_us = -1;
    mc_proxy_transport::Traffic post_ack;
};

struct Snapshot {
    bool available = false;
    std::size_t samples = 0;
    std::size_t spikes = 0;
    std::uint32_t completed = 0;
    std::uint32_t expired = 0;
    std::uint32_t dropped = 0;
};

bool Start();
void ClearPending();
void Sent(std::int64_t token, std::uint32_t end_sequence, std::int64_t sent_us);
void Received(std::int64_t token, std::int64_t arrived_us);
Snapshot Read(Sample* samples, std::size_t limit, Sample* spikes);

} // namespace mc_proxy_latency
