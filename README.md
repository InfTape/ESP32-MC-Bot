# ESP32-MC-Bot 🤖🎮

[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v5.4%2B-blue.svg)](https://docs.espressif.com/projects/esp-idf/zh_CN/latest/esp32s3/)
[![Minecraft Protocol](https://img.shields.io/badge/Minecraft-1.21.x%20(Protocol%20772)-green.svg)](https://minecraft.wiki/w/Protocol_version)
[![Target](https://img.shields.io/badge/Target-ESP32--S3-orange.svg)]()
[![License](https://img.shields.io/badge/License-MIT-purple.svg)]()

**ESP32-MC-Bot** 是一个运行在 **ESP32-S3** 单片机上的高性能、超低功耗 Minecraft 24/7 全自动挂机机器人。它完整实现了 Minecraft Java 1.21.x (协议版本 772) 的底层网络协议与加密解密，支持全自动密码登录、跨服传送挂机、智能数据过滤以及无限断线重连，让你彻底告别开电脑挂机的电费和高资源占用！

---

## ✨ 核心特性

- 🚀 **超低功耗硬核挂机**：运行于 ESP32-S3 单片机，功耗不到 0.5W，支持连接家中 Wi-Fi STA 24小时全年无休稳定挂机。
- 🛡️ **永不退服与自动重连**：内置最外层无限守护循环（`while (g_running)`），无论遇到网络抖动、服务器突发重启还是跨服数据冲击，都能在 5 秒内全自动重连并恢复状态。
- 💡 **自动验证与防踢防 AFK**：进服即极速自动发送 `/login <密码>` 指令，并在连接成功及重定向进入主服后自动发送验证消息 `"1"`，同时持续回复 `KeepAlive` 心跳包。
- ⚡ **智能地形包过滤机制**：针对 AFK 挂机场景深度优化协议栈，当检测到传入超过 100 KB 的世界区块渲染包（Chunk Data）时直接跳过解压并静默丢弃，完美解决了 RAM 占用瓶颈。
- 🖥️ **双模式无缝兼容**：既支持真机 **ESP32-S3（利用 8MB/16MB PSRAM 扩展显存）**，也完美兼容电脑端 **QEMU 模拟器（OpenEth 虚拟网卡）**。
- 📊 **实时健康监控**：搭载独立的后台 RTOS `monitor_task`，每 5 秒实时打印 CPU 核心负载与内存 Heap 最低安全水位线。

---

## 🛠️ 硬件与软件需求

1. **硬件**：
   - 推荐使用 **ESP32-S3 N16R8** 开发板（配备 16 MB Flash + 8 MB OPI PSRAM）。
   - 一根常用的 USB-C 数据线。
2. **开发环境**：
   - [ESP-IDF v5.4](https://docs.espressif.com/projects/esp-idf/zh_CN/latest/esp32s3/get-started/)（或 v5.2+ 版本）。
   - Windows PowerShell / Linux / macOS。

---

## 🚀 快速上手与部署教程

### 方式一：烧录到真机 ESP32-S3 开发板（推荐）

#### 1. 克隆项目与进入目录
```powershell
git clone https://github.com/你的用户名/ESP32-MC-Bot.git
cd ESP32-MC-Bot
```

#### 2. 激活 ESP-IDF 环境并配置 Wi-Fi / 账号
```powershell
# Windows PowerShell 激活环境变量
. C:\Users\你的用户名\esp\v5.4\esp-idf\export.ps1

# 打开菜单配置
idf.py menuconfig
```
在菜单中选择 **`Minecraft AFK 配置`**：
- 勾选 **`使用 Wi-Fi STA 联网`**
- 填入你家里的 **`Wi-Fi SSID`** 和 **`Wi-Fi 密码`**
- 设置 **`目标服务器域名/IP`** (例如 `3c3u.org`) 与 **`端口`** (`25565`)
- 设置 **`游戏用户名`** (`aaa111`) 与 **`AuthMe 登录密码`** (`114515`)

按 `S` 保存，按 `Q` 退出。

#### 3. 一键编译、烧录并查看监控日志
将开发板通过 USB 插入电脑（假设串口号为 `COM3`）：
```powershell
idf.py -p COM3 flash monitor
```
开发板重启后即可看到自动连接 Wi-Fi、登录服务器、发送指令并持续稳如泰山地挂机！

---

### 方式二：在电脑上直接运行 QEMU 模拟挂机（免硬件）

如果你手头暂时没有开发板，项目自带了完整的 QEMU 模拟环境及虚拟以太网（OpenEth）配置，可以直接在电脑上全真模拟运行！

#### 1. 切换为 QEMU 预设配置
我们已经准备好了 `sdkconfig.defaults.qemu` 配置文件，直接在 PowerShell 运行下面一条命令即可一键启动模拟器中的 Bot：

```powershell
# 编译并启动 QEMU 无图形控制台挂机
& "$env:USERPROFILE\.espressif\tools\qemu-xtensa\esp_develop_9.0.0_20240606\qemu\bin\qemu-system-xtensa.exe" -nographic -machine esp32s3 -drive file=build/merged_flash.bin,if=mtd,format=raw -nic user,model=open_eth
```

启动后即可看到终端实时打印 Minecraft 协议登录流程与 KeepAlive 回复记录。
*(退出提示：按住键盘 `Ctrl + A` 松开，再按一下 `X` 键即可退出模拟器)*

---

## 📂 核心代码结构

```text
ESP32-MC-Bot/
├── CMakeLists.txt             # 顶层构建脚本
├── Kconfig.projbuild          # menuconfig 用户可视化配置选项
├── partitions.csv             # 16 MB Flash 分区映射表
├── sdkconfig.defaults         # 实体硬件默认配置（开启 Wi-Fi 与 PSRAM 动态托管）
├── sdkconfig.defaults.qemu    # 电脑 QEMU 仿真覆盖配置（使用 OpenEth 虚拟以太网）
└── main/
    ├── main.cpp               # 程序入口 app_main、自动断线重连外层循环与任务调度
    ├── mc_protocol.hpp / .cpp # Minecraft 1.21.x (772) 底层协议解包/打包/Zlib解压与过滤逻辑
    └── network_init.hpp / .cpp # 统一网络初始化接口（自适应切换 Wi-Fi 与 OpenEth）
```

---

## 📝 贡献与开源协议

本项目遵循 **MIT License** 开源协议。欢迎提交 PR 或 Issues 一起完善这个极客好玩的项目！
