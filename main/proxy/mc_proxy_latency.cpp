#include "proxy/mc_proxy_latency.hpp"
#include "sdkconfig.h"

#if CONFIG_MC_PROXY_ENABLE

#include <algorithm>
#include <array>
#include <mutex>
#include <new>

#include "esp_heap_caps.h"
#include "proxy/mc_proxy_transport.hpp"

namespace mc_proxy_latency {
namespace {

constexpr std::int64_t kTimeoutUs = 5000000;
constexpr std::uint32_t kSpikeThresholdUs = 250000;

struct Pending {
    std::int64_t sent_us = 0;
    std::int64_t token = 0;
    std::uint32_t end_sequence = 0;
};

template<std::size_t Capacity>
struct Ring {
    std::array<Sample, Capacity> rows;
    std::size_t next = 0, used = 0;

    void Push(const Sample& sample)
    {
        rows[next] = sample;
        next = (next + 1) % Capacity;
        used = std::min(used + 1, Capacity);
    }

    std::size_t Copy(Sample* out, std::size_t limit) const
    {
        if (!out) return 0;
        const auto count = std::min(used, limit);
        for (std::size_t i = 0; i < count; ++i)
            out[i] = rows[(next + Capacity - count + i) % Capacity];
        return count;
    }
};

struct Storage {
    std::array<Pending, 128> pending;
    Ring<kSampleCapacity> samples;
    Ring<kSpikeCapacity> spikes;
    Snapshot stats;
};

std::mutex mutex;
Storage* storage = nullptr;

void Expire(std::int64_t now_us)
{
    for (auto& ping : storage->pending) {
        if (ping.sent_us && now_us - ping.sent_us >= kTimeoutUs) {
            ping.sent_us = 0;
            ++storage->stats.expired;
        }
    }
}

} // namespace

bool Start()
{
    std::lock_guard guard(mutex);
    if (storage) return true;
    auto* memory = heap_caps_malloc(sizeof(Storage), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!memory) return false;
    storage = new (memory) Storage{};
    storage->stats.available = true;
    return true;
}

void ClearPending()
{
    std::lock_guard guard(mutex);
    if (storage) storage->pending.fill({});
}

void Sent(std::int64_t token, std::uint32_t end_sequence, std::int64_t sent_us)
{
    std::lock_guard guard(mutex);
    if (!storage) return;
    Expire(sent_us);
    const auto free = std::find_if(storage->pending.begin(), storage->pending.end(),
                                   [](const Pending& ping) { return ping.sent_us == 0; });
    if (free == storage->pending.end()) {
        ++storage->stats.dropped;
        return;
    }
    *free = {sent_us, token, end_sequence};
}

void Received(std::int64_t token, std::int64_t arrived_us)
{
    std::lock_guard guard(mutex);
    if (!storage) return;
    Expire(arrived_us);
    Pending* match = nullptr;
    for (auto& ping : storage->pending) {
        if (ping.sent_us && ping.token == token && (!match || ping.sent_us < match->sent_us))
            match = &ping;
    }
    if (!match) return;
    const auto transport = mc_proxy_transport::Read(match->end_sequence, match->sent_us, arrived_us);
    const Sample sample{arrived_us, ++storage->stats.completed,
                        static_cast<std::uint32_t>(arrived_us - match->sent_us),
                        static_cast<std::int32_t>(transport.ack_us),
                        static_cast<std::int32_t>(transport.rx_gap_us), transport.post_ack};
    match->sent_us = 0;
    storage->samples.Push(sample);
    if (sample.upstream_us >= kSpikeThresholdUs) storage->spikes.Push(sample);
}

Snapshot Read(Sample* samples, std::size_t limit, Sample* spikes)
{
    std::lock_guard guard(mutex);
    if (!storage) return {};
    auto snapshot = storage->stats;
    snapshot.samples = storage->samples.Copy(samples, limit);
    snapshot.spikes = storage->spikes.Copy(spikes, kSpikeCapacity);
    return snapshot;
}

} // namespace mc_proxy_latency

#endif
