#pragma once
// network_init.hpp ── 网络初始化抽象层（自适应 Wi-Fi STA / QEMU OpenEth）

#include <string>

/// 初始化网络并等待 IP 地址（最多 30 秒）；成功返回 IP 字符串，超时抛出 std::runtime_error
std::string network_init_and_wait();
