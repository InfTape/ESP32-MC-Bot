# ESP32-MC-Bot

[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v5.4%2B-blue.svg)](https://docs.espressif.com/projects/esp-idf/zh_CN/latest/esp32s3/)
[![Minecraft Protocol](https://img.shields.io/badge/Minecraft-1.21.11%20(Protocol%20774)-green.svg)](https://minecraft.wiki/w/Protocol_version)
[![Target](https://img.shields.io/badge/Target-ESP32--S3-orange.svg)]()
[![License](https://img.shields.io/badge/License-MIT-purple.svg)]()

**ESP32-MC-Bot** 是一个运行在 **ESP32-S3** 单片机上的高性能、超低功耗 Minecraft 24/7 全自动挂机机器人。它实现了 Minecraft Java 1.21.11（协议版本 774）所需的底层网络协议与加密解密，支持全自动密码登录、跨服传送挂机、智能数据过滤以及无限断线重连，让你彻底告别开电脑挂机的电费和高资源占用！

---

## 核心特性

- **超低功耗硬核挂机**：运行于 ESP32-S3 单片机，功耗不到 0.5W，支持连接家中 Wi-Fi STA 24小时全年无休稳定挂机。
- **永不退服与自动重连**：内置最外层无限守护循环（`while (g_running)`），无论遇到网络抖动、服务器突发重启还是跨服数据冲击，都能在 5 秒内全自动重连并恢复状态。
- **自动验证与防踢防 AFK**：进服即极速自动发送 `/login <密码>` 指令，并在连接成功及重定向进入主服后自动发送验证消息 `"1"`，同时持续回复 `KeepAlive` 心跳包。
- **智能地形包过滤机制**：针对 AFK 挂机场景深度优化协议栈，当检测到传入超过 100 KB 的世界区块渲染包（Chunk Data）时直接跳过解压并静默丢弃，完美解决了 RAM 占用瓶颈。
- **双模式无缝兼容**：既支持真机 **ESP32-S3（利用 8MB/16MB PSRAM 扩展显存）**，也完美兼容电脑端 **QEMU 模拟器（OpenEth 虚拟网卡）**。
- **实时健康监控**：搭载独立的后台 RTOS `monitor_task`，每 5 秒实时打印 CPU 核心负载与内存 Heap 最低安全水位线。
- **LAN 网页控制台**：内置小型 HTTP 服务器，局域网内浏览器打开 `http://<设备IP>/` 即可实时查看状态、远程发聊天/指令、一键断线重连（详见下方 [运行时控制](#lan-http-控制接口)）。

---

## 硬件与软件需求

1. **硬件**：
   - 推荐使用 **ESP32-S3 N16R8** 开发板（配备 16 MB Flash + 8 MB OPI PSRAM）。
   - 一根常用的 USB-C 数据线。
2. **开发环境**：
   - [ESP-IDF v5.4](https://docs.espressif.com/projects/esp-idf/zh_CN/latest/esp32s3/get-started/)（或 v5.2+ 版本）。
   - Windows PowerShell / Linux / macOS。

---

## 快速上手与部署教程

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
- 设置首个账号的 **`游戏用户名`** 与 **`AuthMe 登录密码`**
  - 这两项只在 NVS 尚无账号数据时用于初始化账号 1；之后可在网页中管理两个账号
- （可选）**`启用 LAN HTTP 控制接口`** 默认开启，可在此修改端口或设置访问令牌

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

#### 1. 安装 ESP-IDF 推荐的 Xtensa QEMU

```powershell
python "$env:IDF_PATH/tools/idf_tools.py" install qemu-xtensa
# 安装后重新导入环境，让 qemu-system-xtensa 进入 PATH
. "$env:IDF_PATH/export.ps1"
```

#### 2. 使用独立配置构建 QEMU 固件

`build-qemu` 与真机的 `build` / `sdkconfig` 隔离，不会覆盖 Wi-Fi 和 PSRAM 配置：

```powershell
idf.py -B build-qemu `
  -DSDKCONFIG=build-qemu/sdkconfig `
  '-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.qemu' `
  set-target esp32s3 build

idf.py -B build-qemu qemu
```

启动后即可看到终端实时打印 Minecraft 协议登录流程与 KeepAlive 回复记录。
*(退出提示：按住键盘 `Ctrl + A` 松开，再按一下 `X` 键即可退出模拟器)*

QEMU 可以验证固件启动、任务调度、OpenEth 和协议连接流程，但不能代替带 Grim 的测试服务器验证反作弊判定。

### 平地移动回归测试

无需开发板即可检查原版起步加速曲线、停止位置误差，以及协议 774 的
`Player Input → Move Player → Client Tick End` 包序：

```powershell
python -m unittest discover -s tests -v
```

---

## 真人接管代理（实验性）

固件可在局域网内把**账号 1（槽位 0）已经登录的上游连接**临时交给一个 Minecraft
1.21.11 客户端控制。客户端连接：

```text
<设备 IP>:25566
```

代理使用协议 774 和离线用户名登录，不会再创建一条到目标服务器的连接。它会把账号 1
进入 Configuration/Play 后保存的必要状态、最近 81 个压缩区块和位置快照重放给客户端，
随后双向转发游戏包。接管开始后固件暂停该账号的自动移动、聊天和交互；客户端退出或由网页
强制断开后，固件发送中立输入并自动恢复 bot 控制。网页的「真人接管代理」卡片会显示地址、
缓存就绪状态、接管玩家和缓存占用。

接管位置不再直接重放可能过期的服务端坐标包：固件在连接发送锁内暂停 Bot 写入，并从移动
状态机读取同一时刻的实时坐标、朝向与落地状态，再用一个仅存在于本地代理和真人客户端之间
的传送 ID 初始化画面。固件只吞掉这个本地传送确认；接管后的真实服务端纠偏会转发给真人，
并只由真人回送移动与传送确认，从而保证上游任一时刻只有一个 movement writer。真人移动
也会持续回写状态机，退出后 Bot 从真人最后的位置继续运行。接管后的实时世界包由独立的
有界发送队列交给客户端；新区块突发不会再占住上游收包任务，因此 KeepAlive、视距中心更新
和网页状态接口不会被慢客户端的 socket 发送一起卡住。重新接管时会先重放状态与区块，最后
才发送本地传送作为 movement 转发门闩；客户端在缓存阶段产生的 tick 会被丢弃，不会在重放
结束后成批冲向 Grim。退出交接只归零输入，不额外插入异步 TickEnd。

当前边界：

- 只接管账号 1；账号 2 仍可独立挂机。
- 同时只允许一名接管玩家，且只支持 Minecraft Java 1.21.11（协议 774）。
- 为适配 ESP32-S3 N16R8，默认请求视距为 4，缓存上限为 3 MiB、区块上限为 81，不是完整世界镜像。
- 代理登录本身没有密码验证，只应在可信 LAN 使用；不要把 25566 直接映射到公网。
- 目前验证范围是无障碍、无高差、默认移动属性的平地移动。客户端本身会发送原版 20 Hz
  移动序列，固件原样转发，已在本地 Paper 1.21.11 + Grim 环境通过接管/移动/恢复测试。

可在 menuconfig 中通过 `MC_TAKEOVER_ENABLE` 关闭，或修改
`MC_TAKEOVER_PORT`、`MC_TAKEOVER_CACHE_BYTES` 和 `MC_TAKEOVER_MAX_CHUNKS`。

## LAN HTTP 控制接口

固件内置一个小型 HTTP 服务器（默认端口 80，可在 menuconfig 中关闭或改端口）。设备联网后，串口日志会打印控制台地址，局域网内任意浏览器（手机连同一 Wi-Fi 即可）打开：

```
http://<设备IP>/
```

网页控制台可保存并独立运行两个离线账号；账号名、密码、启用状态和自动登录设置保存在 NVS。页面切换账号后，状态、移动、背包和交互操作都会作用于所选账号，两个账号可以同时在线。接口和日志不会回传登录密码，保存时密码留空会保留原密码。

网页控制台每 3 秒自动刷新状态，支持发送聊天/指令、方向步行/跳跃/右键使用/左键攻击按钮与一键断线重连；页面有一个命令行（输入 `help` 查看用法，支持 ↑/↓ 历史），可触达全部功能——包括按钮覆盖不到的对角线步行 `walk dx dz` 与指定方块交互 `use x y z face`；底部「设备日志」面板实时镜像 esp_log 输出（2 秒增量拉取、支持暂停/清屏、贴底自动跟随滚动），不插串口线也能远程 debug。也可以直接调 REST 接口。除 `/accounts` 和账号管理接口外，下表中的账号相关端点都接受 `?account=0` 或 `?account=1`；省略时使用账号 0：

| 端点 | 方法 | 说明 |
|---|---|---|
| `/` | GET | 网页控制台（内嵌固件，无外部依赖） |
| `/accounts` | GET | 两个账号槽的公开配置与连接状态；仅返回 `password_set`，绝不返回密码 |
| `/account` | POST | 保存账号 JSON：`{"slot":0,"username":"bot1","password":"...","enabled":true,"auto_connect":true}`；省略 `password` 字段会保留原密码 |
| `/account/connect?account=0` | POST | 立即登录指定账号 |
| `/account/disconnect?account=0` | POST | 立即退出指定账号，并停止自动重连 |
| `/takeover` | GET | 接管代理监听、缓存、玩家、控制状态，以及当前客户端的 `peer`、`stage`、`last_error_stage`、`last_error` |
| `/takeover/disconnect` | POST | 强制断开当前代理连接（包括握手、状态查询、登录、配置或 Play 阶段）并恢复 bot 控制 |
| `/status` | GET | JSON 状态：连接状态、排队序号 `rank`、坐标、当前动作、附近实体数、在线时长、堆内存、流量与心跳统计；`rank` 与参考 Mineflayer 一致，优先取最近的 subtitle，否则取 title |
| `/log` | GET | 设备日志增量拉取：`?since=<游标>` 起始位置，响应头 `X-Log-Next` 带回新游标（首次用 `since=0`）。esp_log 全量镜像（含 Wi-Fi/协议栈日志），环形缓冲默认 16 KB（menuconfig 可调，有 PSRAM 时零内部内存开销） |
| `/say` | POST | 请求体 = 聊天内容（UTF-8 纯文本，≤256 字节） |
| `/cmd` | POST | 请求体 = 指令，开头 `/` 可省略（如 `home` 或 `/home`） |
| `/jump` | POST | 原地跳一次（原版跳跃曲线，约 0.6 秒） |
| `/walk` | POST | 步行：`north\|south\|east\|west [距离]`（方向可缩写首字母）或 `dx dz` 相对位移，总距离 ≤32 格 |
| `/use` | POST | 空请求体 = 右键使用手持物品；`x y z [face]` = 对指定方块右键（按钮/拉杆/门），face：0下 1上 2北 3南 4西 5东，默认 1 |
| `/attack` | POST | 左键攻击 3 格内最近的**活体**实体，命中返回 `{"target":实体ID,"dist":距离}`；无目标返回 409 |
| `/inventory` | GET | 背包 JSON：`{"synced":,"held":0-8,"slots":[{"s":槽位,"id":物品ID,"n":"物品名","c":数量}…]}`（窗口 0 布局：0 合成输出，1-4 合成格，5-8 盔甲，9-35 背包，36-44 快捷栏，45 副手） |
| `/hold` | POST | 请求体 = `0`~`8`，主手切换到快捷栏对应槽位 |
| `/chunk` | GET | 所在区块缓存信息 + bot 脚下整根方块柱（连续段压缩）+ 脚下/脚/头方块名 |
| `/blocks` | GET | `?y0=<起始Y>&count=<层数≤64>`：所在区块 16×16×count 方块状态 ID，uint16 小端二进制流（512 B/层流式发送），响应头 `X-Chunk-X/Z`、`X-Y0`、`X-Count`；三维视图数据源 |
| `/blockmap.js` | GET | 方块状态区间→方块名映射表（构建期生成、烧进 flash，浏览器长缓存一次加载） |
| `/reconnect` | POST | 掐断当前连接，约 5 秒后自动重连 |

`curl` 示例：

```bash
curl http://192.168.1.50/status
curl http://192.168.1.50/accounts
curl -X POST http://192.168.1.50/account -H 'Content-Type: application/json' \
  --data '{"slot":1,"username":"bot2","password":"change-me","enabled":true,"auto_connect":true}'
curl -X POST 'http://192.168.1.50/account/connect?account=1'
curl -X POST http://192.168.1.50/say --data '大家好'
curl -X POST http://192.168.1.50/cmd --data '/spawn'
curl -X POST http://192.168.1.50/jump
curl -X POST http://192.168.1.50/walk --data 'north 5'   # 向北走 5 格
curl -X POST http://192.168.1.50/walk --data '3 -2'      # 相对位移 +X 3 格、-Z 2 格
curl -X POST http://192.168.1.50/use                     # 右键手持物品（吃食物等）
curl -X POST http://192.168.1.50/use --data '100 64 -20 4'  # 按 (100,64,-20) 处方块的西面
curl -X POST http://192.168.1.50/attack                  # 左键攻击最近的活体
curl -X POST http://192.168.1.50/reconnect
```

聊天/指令仅在进入 Play 状态后可用（否则返回 409）；重连间隙返回 503；移动类动作（跳跃/步行）由独立任务串行执行，执行中可再排队 1 个，队列满返回 409。

**移动模型说明**：为适配 Minecraft 1.21.11 与 Grim 的客户端 tick 校验，固件按 20 Hz 发送 `Player Input → Move Player → Client Tick End`，并在普通方块上模拟原版启动加速、地面惯性与松键滑行；末步只选择物理可达的位置，不再强行截断到任意坐标。因此短距离命令的实际落点可能与请求值有少量偏差。为节省单片机内存，本项目仍不实现完整碰撞引擎，只保证**无遮挡、无高差、默认移动属性的平地**；墙体、边缘、冰/灵魂沙/液体、速度效果与击退不在兼容范围。跳跃使用无遮挡且同高落地的原版曲线。`/use` 指定方块时注意服务器有约 4.5 格的触及距离校验。

**背包解析说明**：1.20.5 起物品槽携带变长无前缀的「数据组件」；1.21.11 的注册表共有 104 项。固件的组件跳过器已按协议 774 重排并覆盖常见组件，包含完整网络 NBT 跳过、嵌套容器递归，以及 1.21.11 新增的武器/使用效果和可解析玩家资料结构。遇到未覆盖的复杂组件时**只放弃当前包的剩余槽位**——包有长度框定，协议流永不错位，且该槽的物品 ID/数量仍然有效；之后服务器发来的单槽更新包（物品在包尾，无需跳组件）会逐步补全。物品名称表（1505 项，`item_names.inc`）由 PrismarineJS/minecraft-data `data/pc/1.21.11/items.json` 生成。网页背包每 3 秒刷新，快捷栏点击即切主手；命令行对应 `inv` 与 `hold <0-8>`。

**三维视图说明**：网页控制台内置一个**零依赖**的自由视角体素渲染器（约 200 行 canvas 2D，未引入 three.js 之类外部库），展示 bot 所在区块的一段 Y 窗口（默认以 bot 为中心 24 层）。正交投影带连续 yaw / 俯仰两个自由度：鼠标或单指拖动旋转俯仰（水平拖 = 绕竖轴转，竖直拖 = 俯仰 8.6°–77°），滚轮或双指捏合缩放，「转 90°」按钮吸附到最近正方向（兼作摆正）；画家算法按 `进深 + y·tan(俯仰)` 排序，每块只画顶面与两个朝向相机的侧面，侧面亮度随法线屏幕朝向连续变化，底层四周标注罗盘方位（与 walk 命令方向一致），红色线框标记 bot 位置。渲染完全发生在浏览器：ESP32 只通过 `/blocks` 流式吐出方块状态 ID（512 字节层缓冲循环发送，**固件零新增常驻内存**），24 层数据仅 12 KB 传输量；配色由方块名按族启发式生成（草绿/石灰/木棕/矿石特配等，未知方块名称哈希兜底）。空气与六面被包裹的方块在浏览器侧剔除后再绘制。

**区块读取说明**：区块包动辄数百 KB（大头是光照数据），历史版本为省内存一律丢弃。现在改为：超大压缩帧先**流式解压前 16 字节**窥探包 ID 与区块坐标——只有当它正是 bot 所在的区块、且内存分配得起时才完整解压（实体板经 PSRAM 无压力；无 PSRAM 时超出可用堆则放弃并记日志），其余照旧丢弃。命中后仅保留 sections 原始缓冲（典型 20-80 KB），方块按需从调色板解码（支持单值/间接/直接三种编码，1.21.5+ 无长度前缀格式）。方块状态 ID→名称表（1166 项，`block_states.inc`，最大状态 ID 29670）由 minecraft-data 1.21.11 `blocks.json` 生成；物品/方块表均可用 `node tools/generate_protocol_tables.mjs <minecraft-data/data/pc/1.21.11>` 重建。只缓存**一个**区块：走出该区块后数据失效（协议无重发机制），重连即可重新获取；方块更新包暂不回写，缓存是加载时刻的快照。网页「所在区块」卡片与命令行 `chunk` 展示方块柱连续段与脚下方块。

**攻击目标选择说明**：固件内置轻量实体追踪器（解析生成/移动/传送/移除包；视距为 4，服务器只同步附近实体，映射表仍有 256 条硬上限）。`/attack` 只攻击有「朝向证据」的实体——收到过头部转动或带转向移动包的才算活体；物品、经验球、箭矢永远不发这类包，而原版服务器对攻击它们的处理是**直接踢出**，此过滤即为防踢。副作用是完全静止不动的生物可能暂时不被识别为活体（动一下就会被标记）。触及距离按原版近战 3 格判定。

**鉴权（可选）**：在 menuconfig 中设置 `HTTP 访问令牌` 后，除网页本身外的所有接口都要求 `Authorization: Bearer <令牌>` 请求头（或 `?token=<令牌>` 查询参数），网页控制台可在「访问令牌」折叠栏中填写并保存到浏览器本地。令牌留空 = 局域网内完全开放，请勿在设了端口映射的网络上裸奔。

---

## 核心代码结构

```text
ESP32-MC-Bot/
├── CMakeLists.txt             # 顶层构建脚本
├── Kconfig.projbuild          # menuconfig 用户可视化配置选项
├── partitions.csv             # 16 MB Flash 分区映射表
├── sdkconfig.defaults         # 实体硬件默认配置（开启 Wi-Fi 与 PSRAM 动态托管）
├── sdkconfig.defaults.qemu    # 电脑 QEMU 仿真覆盖配置（使用 OpenEth 虚拟以太网）
└── main/
    ├── main.cpp               # 程序入口 app_main、网络与双账号任务调度
    ├── mc_protocol.hpp / .cpp # Minecraft 1.21.11 (774) 底层协议解包/打包/Zlib解压与过滤逻辑
    ├── text_component.hpp / .cpp # title/subtitle 的 Network NBT 文本提取
    ├── network_init.hpp / .cpp # 统一网络初始化接口（自适应切换 Wi-Fi 与 OpenEth）
    ├── account_manager.hpp / .cpp # 双账号 NVS 配置、独立连接任务与登录/退出管理
    ├── bot_control.hpp / .cpp # 双连接运行时控制与独立移动队列
    ├── takeover_proxy.hpp / .cpp # 协议 774 单客户端接管、状态重放与双向转发
    ├── http_server.hpp / .cpp # LAN HTTP 控制接口（网页控制台 + REST）
    └── index.html             # 网页控制台（编译期打包进固件）
```

---

## 贡献与开源协议

本项目遵循 **MIT License** 开源协议。欢迎提交 PR 或 Issues 一起完善这个极客好玩的项目！
