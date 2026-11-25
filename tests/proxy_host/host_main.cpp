#include "mc_proxy.hpp"
#include <cstdlib>
#include <exception>
#include <iostream>
#include <thread>

int fixture_proxy_port;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    fixture_proxy_port = std::atoi(argv[2]);
    mc_proxy::Start("127.0.0.1");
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
