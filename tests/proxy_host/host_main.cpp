#include "mc_proxy.hpp"
#include "mc_proxy_latency.hpp"
#include "mc_proxy_tcp_timing.hpp"
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <thread>

int fixture_proxy_port;

static void check_tcp_timing()
{
    mc_proxy_transport::TcpTiming timing;
    timing.Reset(0xfffffff0U);
    timing.ObserveAck(0xfffffff8U, 10, 1100);
    timing.ObserveAck(8, 10, 1230);
    timing.ObserveAck(20, 10, 1240); // Beyond the bytes actually sent.
    assert(timing.Read(0xfffffff4U, 1000, 2000).ack_us == 100);
    assert(timing.Read(0, 1000, 2000).ack_us == 230);
    assert(timing.Read(10, 1000, 2000).ack_us == -1);

    timing.ObserveData(110, 10, 100, 100, 1300);
    assert(timing.Read(0, 1400, 1500).rx_gap_us == 100);
    timing.ObserveData(100, 10, 100, 100, 1550);
    timing.ObserveProgress(120);
    assert(timing.Read(0, 1000, 2000).rx_gap_us == 250);
    assert(timing.Read(0, 1400, 2000).rx_gap_us == 150);
    assert(timing.Read(0, 1600, 2000).rx_gap_us == 0);

    timing.Reset(100);
    timing.ObserveAck(110, 110, 29000);
    timing.ObserveData(100, 100, 100, 4096, 48000); // Before the first complete bucket.
    timing.ObserveData(200, 200, 200, 4096, 50001);
    timing.ObserveData(400, 400, 400, 4096, 52000);
    timing.ObserveData(800, 50, 800, 4096, 70000);
    timing.ObserveData(850, 100, 850, 4096, 125000);
    timing.ObserveData(950, 50, 950, 4096, 175500); // After the last complete bucket.
    timing.ObserveChunk(3050, 53999);
    timing.ObserveChunk(1999, 135000);
    timing.ObserveChunk(450, 175100);
    const auto activity = timing.Read(110, 26000, 176000).post_ack;
    assert(activity.window_us == 125000 && activity.tcp_rx_bytes == 750);
    assert(activity.chunks == 2 && activity.chunk_wire_bytes == 5049);
    assert(activity.max_rx_idle_us == 55000);

    timing.Reset(200);
    timing.ObserveAck(210, 210, 29000);
    const auto quiet = timing.Read(210, 26000, 200000).post_ack;
    assert(quiet.window_us == 150000 && quiet.tcp_rx_bytes == 0);
    assert(quiet.chunks == 0 && quiet.max_rx_idle_us == quiet.window_us);
}

static void check_chunk_map()
{
    mc_proxy::ChunkMap map{};
    assert(!mc_proxy::GetChunkMap(1, map));
    assert(mc_proxy::GetChunkMap(0, map));
    assert(map.x == 0 && map.z == 0 && map.cached[0]);
    assert(std::count(map.cached.begin(), map.cached.end(), true) == 3);

    std::array<std::uint16_t, 24 * 256> states{};
    int y0 = -49;
    using Result = mc_proxy::MapChunkResult;
    assert(mc_proxy::ReadMapChunk(0, map.world, 5, 0, y0, states) == Result::Missing);
    assert(mc_proxy::ReadMapChunk(0, map.world - 1, -4, -4, y0, states) == Result::Missing);
    assert(mc_proxy::ReadMapChunk(0, map.world, -4, -4, y0, states) == Result::Ok);
    assert(y0 == -49);
    for (int i = 0; i < static_cast<int>(states.size()); ++i) {
        if (i < 256) assert(states[i] == 23);
        else if (i < 17 * 256) assert(states[i] == 30 + (i - 256) % 3);
        else assert(states[i] == 8000 + (i - 17 * 256) % 37);
    }
    y0 = -500;
    assert(mc_proxy::ReadMapChunk(0, map.world, -4, -4, y0, states) == Result::Ok);
    assert(y0 == -64);
}

static void check_default_binding()
{
    assert(mc_proxy::DefaultAccount() == 0 && mc_proxy::ForAccount(0));
    mc_proxy::UpstreamStarted(0);
    mc_proxy::TrackPosition(0, 0);
    mc_proxy::ChunkMap previous{};
    assert(mc_proxy::GetChunkMap(0, previous));

    mc_proxy::SetDefaultAccount(1);
    assert(mc_proxy::ForAccount(1) && !mc_proxy::ForAccount(0));
    mc_proxy::TrackPosition(64, 32); // The previous account can still be winding down.
    mc_proxy::ChunkMap next{};
    assert(!mc_proxy::GetChunkMap(0, next) && !mc_proxy::GetChunkMap(1, next));
    mc_proxy::UpstreamEnded();

    mc_proxy::UpstreamStarted(1);
    mc_proxy::TrackPosition(-1, 32);
    assert(mc_proxy::GetChunkMap(1, next));
    assert(next.x == -1 && next.z == 2 && next.world != previous.world);
    assert(!mc_proxy::GetChunkMap(0, next));
    mc_proxy::UpstreamEnded();
    mc_proxy::SetDefaultAccount(0);
}

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    check_tcp_timing();
    fixture_proxy_port = std::atoi(argv[2]);
    mc_proxy::Start("127.0.0.1");
    check_default_binding();
    try {
        mc::MinecraftConnection upstream(mc_proxy::ForAccount(0));
        upstream.Connect("127.0.0.1", std::atoi(argv[1]), "FixtureBot");
        const volatile bool running = true;
        std::thread worker([&] {
            try {
                upstream.Run(running);
            } catch (const std::exception& error) {
                std::cerr << error.what() << '\n';
                std::_Exit(1);
            }
        });
        std::string command;
        while (std::getline(std::cin, command)) {
            if (command == "chunk-map") {
                check_chunk_map();
                std::cout << "map ok" << std::endl;
                continue;
            }
            if (command == "latency") {
                mc_proxy_latency::Sample sample;
                const auto snapshot = mc_proxy_latency::Read(&sample, 1, nullptr);
                std::cout << snapshot.completed << ' ' << sample.upstream_us << ' '
                          << sample.ping_ack_us << ' ' << sample.rx_gap_us << std::endl;
                continue;
            }
            try {
                upstream.SendChatCommand(command);
                std::cout << "sent" << std::endl;
            } catch (const std::exception&) {
                std::cout << "blocked" << std::endl;
            }
        }
        std::_Exit(0);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        std::_Exit(1);
    }
    std::_Exit(0);
}
