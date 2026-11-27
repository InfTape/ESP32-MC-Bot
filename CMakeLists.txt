cmake_minimum_required(VERSION 3.20)

# ESP-IDF 顶层 CMakeLists
# 使用前请先 source $IDF_PATH/export.sh（Linux/macOS）
# 或执行 ESP-IDF PowerShell 环境初始化脚本（Windows）

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(mc_afk_esp32s3)

if(CONFIG_MC_PROXY_ENABLE)
    idf_component_get_property(lwip_lib lwip COMPONENT_LIB)
    target_compile_definitions(${lwip_lib} PRIVATE
        "ESP_IDF_LWIP_HOOK_FILENAME=\"${CMAKE_CURRENT_SOURCE_DIR}/main/proxy/mc_proxy_lwip_hook.h\"")
endif()
