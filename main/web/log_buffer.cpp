// log_buffer.cpp ── 网页日志环形缓冲实现

#include "web/log_buffer.hpp"
#include "sdkconfig.h"

#if CONFIG_MC_HTTP_ENABLE

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

namespace {

constexpr std::size_t kBufSize = CONFIG_MC_LOG_BUFFER_SIZE;

char*          s_buf     = nullptr;
std::uint32_t  s_written = 0;
portMUX_TYPE   s_lock    = portMUX_INITIALIZER_UNLOCKED;
vprintf_like_t s_orig    = nullptr;

void ring_write(const char* data, std::size_t len)
{
    if (len == 0) return;
    if (len > kBufSize) {
        data += len - kBufSize;
        len   = kBufSize;
    }
    portENTER_CRITICAL(&s_lock);
    const std::size_t pos   = s_written % kBufSize;
    const std::size_t first = std::min(len, kBufSize - pos);
    std::memcpy(s_buf + pos, data, first);
    if (len > first)
        std::memcpy(s_buf, data + first, len - first);
    s_written += static_cast<std::uint32_t>(len);
    portEXIT_CRITICAL(&s_lock);
}

int log_vprintf(const char* fmt, va_list args)
{
    char line[256];
    va_list copy;
    va_copy(copy, args);
    const int len = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);
    if (len > 0)
        ring_write(line, std::min(static_cast<std::size_t>(len), sizeof(line) - 1));
    return s_orig != nullptr ? s_orig(fmt, args) : len;
}

} // namespace

void log_buffer_init()
{
    if (s_buf != nullptr) return;
    s_buf = static_cast<char*>(
        heap_caps_malloc(kBufSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_buf == nullptr)
        s_buf = static_cast<char*>(std::malloc(kBufSize));
    if (s_buf == nullptr)
        return;
    s_orig = esp_log_set_vprintf(&log_vprintf);
}

std::size_t log_buffer_read(const std::uint32_t since, char* out,
                            const std::size_t out_cap, std::uint32_t* next)
{
    if (s_buf == nullptr) {
        *next = 0;
        return 0;
    }
    portENTER_CRITICAL(&s_lock);
    const std::uint32_t total = s_written;
    std::uint32_t start = since;
    if (start > total) start = total;
    if (total - start > kBufSize)
        start = total - static_cast<std::uint32_t>(kBufSize);
    const std::size_t len   = std::min(static_cast<std::size_t>(total - start), out_cap);
    const std::size_t pos   = start % kBufSize;
    const std::size_t first = std::min(len, kBufSize - pos);
    std::memcpy(out, s_buf + pos, first);
    if (len > first)
        std::memcpy(out + first, s_buf, len - first);
    portEXIT_CRITICAL(&s_lock);
    *next = start + static_cast<std::uint32_t>(len);
    return len;
}

#else // !CONFIG_MC_HTTP_ENABLE

void log_buffer_init() {}
std::size_t log_buffer_read(std::uint32_t, char*, std::size_t, std::uint32_t* next)
{
    *next = 0;
    return 0;
}

#endif // CONFIG_MC_HTTP_ENABLE
