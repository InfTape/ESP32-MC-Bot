idf_component_register(
    SRCS
        "main.cpp"
        "mc_protocol.cpp"
        "text_component.cpp"
        "network_init.cpp"
        "bot_control.cpp"
        "account_manager.cpp"
        "http_server.cpp"
        "log_buffer.cpp"
        "slot_reader.cpp"
        "mc_proxy.cpp"
        "mc_proxy_latency.cpp"
        "mc_proxy_transport.cpp"
    INCLUDE_DIRS
        "."
    # 网页控制台与方块映射表（NUL 结尾文本，经 _binary_*_start 引用）
    EMBED_TXTFILES
        "index.html"
        "block_map.js"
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
        json
)

set(dashboard_materials "${CMAKE_CURRENT_SOURCE_DIR}/dashboard_materials.local.js.gz")
if(EXISTS "${dashboard_materials}")
    target_add_binary_data(${COMPONENT_LIB} "${dashboard_materials}" BINARY)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MC_DASHBOARD_MATERIALS_EMBEDDED)
endif()
