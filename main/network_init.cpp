// network_init.cpp ── 网络初始化实现
//
// 编译时由 Kconfig 选择路径：
//   CONFIG_MC_USE_WIFI=y  → Wi-Fi STA（实体板）
//   CONFIG_MC_USE_WIFI=n  → OpenEth（QEMU）

#include "network_init.hpp"
#include "sdkconfig.h"

#include <stdexcept>
#include <cstring>

#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "lwip/ip4_addr.h"

static const char* TAG = "net_init";

// 事件组位定义
static constexpr EventBits_t kGotIpBit  = BIT0;
static constexpr EventBits_t kFailBit   = BIT1;

static EventGroupHandle_t s_event_group = nullptr;
static char s_ip_str[16] = {};

// ── 公共 IP 事件处理器 ────────────────────────────────────────────────────────

static void on_got_ip(void* /*arg*/, esp_event_base_t event_base,
                      int32_t event_id, void* event_data)
{
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        auto* ev = static_cast<ip_event_got_ip_t*>(event_data);
        esp_ip4addr_ntoa(&ev->ip_info.ip, s_ip_str, sizeof(s_ip_str));
        ESP_LOGI(TAG, "Wi-Fi got IP: %s", s_ip_str);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_ETH_GOT_IP) {
        auto* ev = static_cast<ip_event_got_ip_t*>(event_data);
        esp_ip4addr_ntoa(&ev->ip_info.ip, s_ip_str, sizeof(s_ip_str));
        ESP_LOGI(TAG, "Ethernet got IP: %s", s_ip_str);
    }
    xEventGroupSetBits(s_event_group, kGotIpBit);
}

// ════════════════════════════════════════════════════════════════════════════
// Wi-Fi STA 路径（CONFIG_MC_USE_WIFI=y，实体 ESP32-S3）
// ════════════════════════════════════════════════════════════════════════════
#if CONFIG_MC_USE_WIFI

#include "esp_wifi.h"

static void on_wifi_event(void* /*arg*/, esp_event_base_t /*base*/,
                          int32_t event_id, void* /*data*/)
{
    if (event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "Wi-Fi STA started, connecting...");
        esp_wifi_connect();
    } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi disconnected, retrying...");
        esp_wifi_connect();
    } else if (event_id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(TAG, "Wi-Fi connected, waiting for IP...");
    }
}

static void wifi_start()
{
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &on_wifi_event, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &on_got_ip, nullptr));

    wifi_config_t wifi_cfg{};
    strncpy(reinterpret_cast<char*>(wifi_cfg.sta.ssid),
            CONFIG_MC_WIFI_SSID, sizeof(wifi_cfg.sta.ssid) - 1);
    strncpy(reinterpret_cast<char*>(wifi_cfg.sta.password),
            CONFIG_MC_WIFI_PASSWORD, sizeof(wifi_cfg.sta.password) - 1);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_LOGI(TAG, "Wi-Fi STA init done. SSID: %s", CONFIG_MC_WIFI_SSID);
}

// ════════════════════════════════════════════════════════════════════════════
// OpenEth 路径（CONFIG_MC_USE_WIFI=n，QEMU 仿真）
// ════════════════════════════════════════════════════════════════════════════
#else // !CONFIG_MC_USE_WIFI

#include "esp_eth.h"
#include "esp_eth_mac.h"
#include "esp_eth_phy.h"

static esp_eth_handle_t          s_eth_handle = nullptr;
static esp_eth_netif_glue_handle_t s_eth_glue = nullptr;

static void on_eth_event(void* /*arg*/, esp_event_base_t /*base*/,
                         int32_t event_id, void* /*data*/)
{
    switch (event_id) {
    case ETHERNET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "OpenEth: link up");
        break;
    case ETHERNET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "OpenEth: link down");
        break;
    case ETHERNET_EVENT_START:
        ESP_LOGI(TAG, "OpenEth: driver started");
        break;
    default:
        break;
    }
}

static void openeth_start()
{
    // 创建默认以太网网络接口
    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t* eth_netif = esp_netif_new(&netif_cfg);
    if (!eth_netif)
        throw std::runtime_error("esp_netif_new failed for Ethernet");

    // OpenEth MAC（QEMU 虚拟以太网设备）
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();

    // DP83848 PHY 与 OpenEth 配对；重置 GPIO 设为 -1（QEMU 中无 GPIO）
    eth_phy_config_t phy_cfg    = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr             = 1;
    phy_cfg.reset_gpio_num       = -1;

    esp_eth_mac_t* mac = esp_eth_mac_new_openeth(&mac_cfg);
    esp_eth_phy_t* phy = esp_eth_phy_new_dp83848(&phy_cfg);
    if (!mac || !phy)
        throw std::runtime_error("OpenEth MAC/PHY creation failed");

    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_cfg, &s_eth_handle));

    // 注册事件处理器
    ESP_ERROR_CHECK(esp_event_handler_register(
        ETH_EVENT, ESP_EVENT_ANY_ID, &on_eth_event, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(
        IP_EVENT, IP_EVENT_ETH_GOT_IP, &on_got_ip, nullptr));

    // 将 Ethernet 驱动挂载到 TCP/IP 栈
    s_eth_glue = esp_eth_new_netif_glue(s_eth_handle);
    ESP_ERROR_CHECK(esp_netif_attach(eth_netif, s_eth_glue));

    // 启动 Ethernet
    ESP_ERROR_CHECK(esp_eth_start(s_eth_handle));
    ESP_LOGI(TAG, "OpenEth (QEMU virtual Ethernet) started");
}

#endif // CONFIG_MC_USE_WIFI

// ════════════════════════════════════════════════════════════════════════════
// 公共 API
// ════════════════════════════════════════════════════════════════════════════

std::string network_init_and_wait()
{
    s_event_group = xEventGroupCreate();
    if (!s_event_group)
        throw std::runtime_error("xEventGroupCreate failed");

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

#if CONFIG_MC_USE_WIFI
    wifi_start();
    const char* iface = "Wi-Fi STA";
#else
    openeth_start();
    const char* iface = "OpenEth (QEMU)";
#endif

    ESP_LOGI(TAG, "Waiting for IP via %s (timeout 30 s)...", iface);

    // 等待 IP 事件，最多 30 秒
    const EventBits_t bits = xEventGroupWaitBits(
        s_event_group, kGotIpBit,
        pdFALSE /*不自动清除*/, pdTRUE /*全部满足*/,
        pdMS_TO_TICKS(30000));

    if (!(bits & kGotIpBit))
        throw std::runtime_error("network: timed out waiting for IP address (30 s)");

    return std::string(s_ip_str);
}
