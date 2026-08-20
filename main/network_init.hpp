#pragma once
// network_init.hpp ── 网络初始化抽象层
//
// 根据 Kconfig 选项 CONFIG_MC_USE_WIFI 自动选择实现：
//   CONFIG_MC_USE_WIFI=y  → Wi-Fi STA（实体 ESP32-S3）
//   CONFIG_MC_USE_WIFI=n  → OpenEth 虚拟以太网（QEMU 仿真）
//
// 调用此函数后会阻塞，直到获得 IP 地址或超时抛出异常。
// 调用前无需手动初始化 esp_netif 和 esp_event_loop；此函数内部完成。

#include <string>

/// 初始化网络并等待 IP 地址（最多 30 秒）
/// 成功时返回获取到的 IP 地址字符串；超时则抛出 std::runtime_error
std::string network_init_and_wait();
