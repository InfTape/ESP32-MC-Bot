idf_component_register(
    SRCS
        "main.cpp"
        "mc_protocol.cpp"
        "network_init.cpp"
    INCLUDE_DIRS
        "."
    REQUIRES
        # 网络基础
        esp_netif
        esp_event
        # Wi-Fi（实体板路径）
        esp_wifi
        # 以太网（QEMU OpenEth 路径）
        esp_eth
        driver
        # TCP/IP 栈
        lwip
        # NVS（存储系统配置）
        nvs_flash
)
