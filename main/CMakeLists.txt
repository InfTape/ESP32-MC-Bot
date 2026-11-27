idf_component_register(
    SRCS
        # 应用与运行时控制层
        "app/main.cpp"
        "app/account_manager.cpp"
        "app/bot_control.cpp"
        "app/network_init.cpp"
        # Minecraft 1.21.11 (774) 协议与世界模型层
        "protocol/mc_wire.cpp"
        "protocol/tcp_socket.cpp"
        "protocol/chunk_palette.cpp"
        "protocol/entity_tracker.cpp"
        "protocol/slot_reader.cpp"
        "protocol/text_component.cpp"
        "protocol/mc_connection.cpp"
        # 局域网原版客户端接管代理层
        "proxy/mc_proxy.cpp"
        "proxy/mc_proxy_latency.cpp"
        "proxy/mc_proxy_transport.cpp"
        # 网页控制台与日志镜像层
        "web/http_server.cpp"
        "web/log_buffer.cpp"
    INCLUDE_DIRS
        "."
    # 网页控制台与方块映射表（NUL 结尾文本，经 _binary_*_start 引用）
    EMBED_TXTFILES
        "web/index.html"
        "generated/block_map.js"
    REQUIRES
        esp_netif
        esp_event
        esp_wifi
        esp_eth
        driver
        lwip
        nvs_flash
        esp_http_server
        esp_timer
        json
)

set(dashboard_materials "${CMAKE_CURRENT_SOURCE_DIR}/generated/dashboard_materials.local.js.gz")
if(EXISTS "${dashboard_materials}")
    target_add_binary_data(${COMPONENT_LIB} "${dashboard_materials}" BINARY)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE MC_DASHBOARD_MATERIALS_EMBEDDED)
endif()
