idf_component_register(
    SRCS
        "main.cpp"
        "mc_protocol.cpp"
        "network_init.cpp"
        "bot_control.cpp"
        "http_server.cpp"
        "log_buffer.cpp"
        "slot_reader.cpp"
    INCLUDE_DIRS
        "."
    # 网页控制台（NUL 结尾文本，经 _binary_index_html_start 引用）
    EMBED_TXTFILES
        "index.html"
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
        # LAN HTTP 控制接口
        esp_http_server
        esp_timer
)
