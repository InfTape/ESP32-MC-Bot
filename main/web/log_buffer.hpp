#pragma once
// log_buffer.hpp ── 网页日志环形缓冲（镜像 esp_log 供 GET /log 增量拉取）

#include <cstddef>
#include <cstdint>

void log_buffer_init();

std::size_t log_buffer_read(std::uint32_t since, char* out, std::size_t out_cap,
                            std::uint32_t* next);
