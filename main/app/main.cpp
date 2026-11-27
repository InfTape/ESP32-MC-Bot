#include <exception>
#include <string>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "app/account_manager.hpp"
#include "app/bot_control.hpp"
#include "app/network_init.hpp"
#include "proxy/mc_proxy.hpp"
#include "web/http_server.hpp"
#include "web/log_buffer.hpp"

static const char* TAG = "main";
static volatile bool g_running = true;

static void monitor_task(void*)
{
    while (g_running) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        const size_t free_heap =
            heap_caps_get_free_size(MALLOC_CAP_8BIT);
        const size_t min_heap =
            heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
        ESP_LOGI("monitor", "Heap free %zu bytes, minimum %zu bytes",
                 free_heap, min_heap);
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
        char stats_buffer[512];
        vTaskGetRunTimeStats(stats_buffer);
        ESP_LOGI("monitor", "Task run time:\n%s", stats_buffer);
#endif
    }
    vTaskDelete(nullptr);
}

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "=== Minecraft AFK ESP32-S3 ===");
    ESP_LOGI(TAG, "Protocol version: %d (Java 1.21.11)",
             static_cast<int>(mc::kProtocolVersion));
    ESP_LOGI(TAG, "Account slots: %u",
             static_cast<unsigned>(account_manager::kMaxAccounts));
#if CONFIG_MC_USE_WIFI
    ESP_LOGI(TAG, "Network: Wi-Fi STA");
#else
    ESP_LOGI(TAG, "Network: OpenEth (QEMU)");
#endif

    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erase, erasing...");
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);

#if CONFIG_MC_HTTP_ENABLE
    log_buffer_init();
#endif

    bot_control::Init();
    account_manager::Init();

    std::string ip_addr;
    try {
        ip_addr = network_init_and_wait();
        ESP_LOGI(TAG, "Network ready. Local IP: %s", ip_addr.c_str());
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "Network init failed: %s", e.what());
        return;
    }

#if CONFIG_MC_HTTP_ENABLE
    http_server_start();
    ESP_LOGI(TAG, "HTTP control: http://%s:%d/",
             ip_addr.c_str(), CONFIG_MC_HTTP_PORT);
#endif

#if CONFIG_MC_PROXY_ENABLE
    mc_proxy::Start(ip_addr);
#endif
    account_manager::StartTasks();
    xTaskCreate(monitor_task, "monitor", 4096, nullptr, 2, nullptr);
    ESP_LOGI(TAG, "Account tasks started");
}
