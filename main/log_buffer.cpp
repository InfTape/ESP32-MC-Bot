// log_buffer.cpp ── 网页日志环形缓冲实现
//
// 并发模型：任意任务都可能打日志（mc_afk / monitor / httpd / Wi-Fi 驱动…）。
// vsnprintf 在调用者栈上、锁外完成；进临界区只做 memcpy 入环，开销恒定且极小。
// 读侧（httpd 任务）同样只在临界区内 memcpy。

#include "log_buffer.hpp"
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
std::uint32_t  s_written = 0;   // 单调写游标（环内位置 = s_written % kBufSize）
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
    // 网页副本每条截断到 256 字节（UART 原样输出不受影响）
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
    // 优先 PSRAM（实体板 8 MB，零内部内存开销），QEMU/无 PSRAM 时退回内部堆
    s_buf = static_cast<char*>(
        heap_caps_malloc(kBufSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_buf == nullptr)
        s_buf = static_cast<char*>(std::malloc(kBufSize));
    if (s_buf == nullptr)
        return; // 内存不足：放弃网页日志，UART 日志不受影响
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
    if (start > total) start = total;                       // 游标失效（重启/回绕）→ 重同步
    if (total - start > kBufSize)
        start = total - static_cast<std::uint32_t>(kBufSize); // 落后太多 → 跳到最早可用
    const std::size_t len = std::min(static_cast<std::size_t>(total - start), out_cap);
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
