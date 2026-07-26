// main.cpp ── ESP32-S3 Minecraft AFK 客户端入口
//
// 职责：
//   1. 初始化 NVS
//   2. 调用 network_init_and_wait() 获取 IP
//   3. 创建 FreeRTOS 任务运行 MinecraftConnection
//
// 网络路径（由 Kconfig 编译期决定）：
//   CONFIG_MC_USE_WIFI=y  → Wi-Fi STA（实体 ESP32-S3）
//   CONFIG_MC_USE_WIFI=n  → OpenEth（QEMU 仿真）

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "esp_heap_caps.h"

#include "network_init.hpp"
#include "mc_protocol.hpp"
#include "bot_control.hpp"
#include "http_server.hpp"
#include "log_buffer.hpp"

static const char* TAG = "main";

// ── 运行标志（可由外部设为 false 优雅停止，例如按钮中断）────────────────────
static volatile bool g_running = true;

// ── 资源监控任务 ─────────────────────────────────────────────────────────────
static void monitor_task(void* /*arg*/)
{
    char stats_buffer[512];
    while (g_running) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        size_t free_heap = heap_caps_get_free_size(MALLOC_CAP_8BIT);
        size_t min_heap  = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
        ESP_LOGI("monitor", "=== 实时资源监测报告 ===");
        ESP_LOGI("monitor", "内存 (Heap): 当前可用 %zu 字节 (%.1f KB), 历史最低 %zu 字节 (%.1f KB)",
                 free_heap, free_heap / 1024.0f, min_heap, min_heap / 1024.0f);
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
        vTaskGetRunTimeStats(stats_buffer);
        ESP_LOGI("monitor", "CPU 任务统计 (Task Run Time Stats):\n%s", stats_buffer);
#endif
    }
    vTaskDelete(nullptr);
}

// ── Minecraft 连接任务 ────────────────────────────────────────────────────────

static void minecraft_task(void* /*arg*/)
{
    ESP_LOGI(TAG, "Minecraft task started");
    ESP_LOGI(TAG, "Target: %s:%d  Username: %s",
             CONFIG_MC_HOST, CONFIG_MC_PORT, CONFIG_MC_USERNAME);

    while (g_running) {
        try {
            mc::MinecraftConnection conn;
            conn.Connect(CONFIG_MC_HOST,
                         static_cast<std::uint16_t>(CONFIG_MC_PORT),
                         CONFIG_MC_USERNAME);
            // 声明顺序即注销顺序：reg 后于 conn 构造 → 先于 conn 析构注销，
            // 保证 HTTP 任务不会拿到正在销毁的连接（异常栈回退同样成立）
            bot_control::ConnRegistration reg(&conn);
            conn.Run(g_running);
            ESP_LOGI(TAG, "Run loop exited normally");
        } catch (const std::exception& e) {
            ESP_LOGE(TAG, "[fatal] %s. Reconnecting in 5s...", e.what());
            vTaskDelay(pdMS_TO_TICKS(5000));
        } catch (...) {
            ESP_LOGE(TAG, "[fatal] unknown exception. Reconnecting in 5s...");
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
    }

    ESP_LOGI(TAG, "Minecraft task finished. Deleting self.");
    vTaskDelete(nullptr);
}

// ── 程序入口 ──────────────────────────────────────────────────────────────────

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "=== Minecraft AFK ESP32-S3 ===");
    ESP_LOGI(TAG, "Protocol version: 772 (Java 1.21.7/1.21.8)");
    ESP_LOGI(TAG, "Max frame: %d bytes", CONFIG_MC_MAX_FRAME_LENGTH);
#if CONFIG_MC_USE_WIFI
    ESP_LOGI(TAG, "Network: Wi-Fi STA  SSID: %s", CONFIG_MC_WIFI_SSID);
#else
    ESP_LOGI(TAG, "Network: OpenEth (QEMU)");
#endif

    // ── 1. 初始化 NVS ────────────────────────────────────────────────────────
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erase, erasing...");
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);

#if CONFIG_MC_HTTP_ENABLE
    log_buffer_init();   // 尽早挂钩，网络初始化的日志也进网页缓冲
#endif

    bot_control::Init();

    // ── 2. 网络初始化 ────────────────────────────────────────────────────────
    std::string ip_addr;
    try {
        ip_addr = network_init_and_wait();
        ESP_LOGI(TAG, "Network ready. Local IP: %s", ip_addr.c_str());
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "Network init failed: %s", e.what());
        ESP_LOGE(TAG, "Halting.");
        return;
    }

#if CONFIG_MC_HTTP_ENABLE
    http_server_start();
    ESP_LOGI(TAG, "HTTP 控制台: http://%s:%d/", ip_addr.c_str(), CONFIG_MC_HTTP_PORT);
#endif

    // ── 3. 启动 Minecraft 任务 ───────────────────────────────────────────────
    // 栈大小：16 KB（容纳 STL + zlib + 协议状态机）
    // 优先级 5：高于 IDLE(0)，低于 lwIP TCPIP 任务(18)，可按需调整
    constexpr uint32_t kTaskStack = 16384;
    constexpr UBaseType_t kTaskPrio = 5;

    const BaseType_t created = xTaskCreate(
        minecraft_task, "mc_afk",
        kTaskStack, nullptr, kTaskPrio, nullptr);

    if (created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create minecraft_task (out of memory?)");
        return;
    }

    xTaskCreate(monitor_task, "monitor", 4096, nullptr, 2, nullptr);

    ESP_LOGI(TAG, "minecraft_task and monitor_task created. app_main returning.");
    // app_main 返回后 ESP-IDF 会删除主任务，mc_afk 任务继续运行
}
