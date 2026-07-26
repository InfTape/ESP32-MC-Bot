#pragma once
// log_buffer.hpp ── 网页日志环形缓冲
//
// 挂钩 esp_log 的 vprintf：UART 输出不受影响，同时把日志复制进
// 环形缓冲，供 HTTP GET /log 增量拉取（网页版 tail -f）。
// CONFIG_MC_HTTP_ENABLE=n 时全部退化为空实现。

#include <cstddef>
#include <cstdint>

/// 分配缓冲并挂钩日志输出。尽早调用（网络初始化日志也想要）。
/// 有 PSRAM 时缓冲分配在 PSRAM，否则退回内部堆；分配失败则静默放弃。
void log_buffer_init();

/// 读取 [since, 写游标) 区间的日志到 out（容量 out_cap），返回实际字节数。
/// *next 返回下次拉取用的新游标。since 落后超过缓冲容量时自动跳到最早可用处，
/// 一次读不完可用返回的 next 继续拉。
std::size_t log_buffer_read(std::uint32_t since, char* out, std::size_t out_cap,
                            std::uint32_t* next);
