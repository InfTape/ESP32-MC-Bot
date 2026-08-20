cmake_minimum_required(VERSION 3.20)

# ESP-IDF 顶层 CMakeLists
# 使用前请先 source $IDF_PATH/export.sh（Linux/macOS）
# 或执行 ESP-IDF PowerShell 环境初始化脚本（Windows）

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(mc_afk_esp32s3)
