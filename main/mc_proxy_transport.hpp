#pragma once

#include <cstdint>

namespace mc_proxy_transport {

struct Traffic {
    std::uint32_t window_us = 0;
    std::uint32_t tcp_rx_bytes = 0;
    std::uint32_t chunks = 0;
    std::uint32_t chunk_wire_bytes = 0;
    std::uint32_t max_rx_idle_us = 0;
};

struct Timing {
    // Negative results denote unavailable measurements.
    std::int64_t ack_us = -1;
    std::int64_t rx_gap_us = -1;
    Traffic post_ack;
};

bool Track(int fd, std::uint32_t& next_sequence);
void Untrack();
void RecordChunk(std::uint32_t wire_bytes, std::int64_t received_us);
Timing Read(std::uint32_t ping_end, std::int64_t sent_us, std::int64_t reply_us);

} // namespace mc_proxy_transport
