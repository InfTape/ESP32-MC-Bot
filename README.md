# ESP32-MC-Bot

[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v5.2%2B-blue.svg)](https://docs.espressif.com/projects/esp-idf/zh_CN/latest/esp32s3/)
[![Minecraft Protocol](https://img.shields.io/badge/Minecraft-1.21.11%20(Protocol%20774)-green.svg)](https://minecraft.wiki/w/Protocol_version)
[![Target](https://img.shields.io/badge/Target-ESP32--S3-orange.svg)]()

**ESP32-MC-Bot** 是一个运行在 **ESP32-S3** 上的 Minecraft Java 离线账号挂机机器人。固件直接实现 Java 1.21.11（协议版本 774）的 Login、Configuration 与 Play 状态机，支持两个离线账号、AuthMe 自动登录、同一连接内的重新配置、断线重连、平地移动、LAN 网页控制与原版客户端局域网接管。

> 当前版本仅支持 `online-mode=false` 的服务器，不实现 Minecraft 正版登录所需的加密握手。协议固定为 774，不提供多版本转换。

---

## 核心特性

- **低资源挂机**：面向 ESP32-S3 N16R8（16 MB Flash + 8 MB OPI PSRAM），通过 Wi-Fi STA 长时间维持 Minecraft TCP 会话。实际功耗取决于开发板、电源和 Wi-Fi 环境，本项目未提供统一功耗测量值。
- **双账号与自动重连**：两个账号各有独立连接任务与独立 20 Hz 移动队列；启用并要求在线的账号在连接结束后等待约 5 秒再尝试重连（重试前等待时间，不包含 DNS、TCP 和 Minecraft 登录耗时）。
- **自动验证与协议保活**：收到 Join Game 后发送 `Player Loaded`，按当前目标服务器匹配的账号凭据发送 `/login <密码>`，随后发送消息 `"1"`；持续回复 Configuration/Play 阶段的 `KeepAlive` 与 `Ping`。
- **流式包头窥探与单区块缓存**：所有已压缩协议帧都会先流式解压前 16 字节窥探包 ID（及区块坐标），仅对状态机所需数据包或 bot 当前所在区块执行全量解压，其余无关压缩包直接跳过解压。单帧硬上限由 `CONFIG_MC_MAX_FRAME_LENGTH` 配置（默认 1 MiB）；超过当前最大连续可用堆的大帧会流式读走丢弃以保护连接不断开。
- **真机与 QEMU 两种网络后端**：实体板使用 Wi-Fi STA 和外部 PSRAM；QEMU 构建关闭 PSRAM 并使用 OpenEth 虚拟网卡。仓库提供 QEMU 配置覆盖层，不包含 QEMU 本体。
- **运行状态监测**：`monitor_task` 每 5 秒打印当前可用 Heap 与历史最低值；启用 FreeRTOS runtime stats 的构建（如 QEMU 默认覆盖层）额外打印任务运行时间统计。
- **LAN 网页控制台**：内置小型 HTTP 服务器，局域网内浏览器打开 `http://<设备IP>/` 即可实时查看三维世界视图、状态与日志，管理双账号/服务器并远程控制移动、交互和聊天（详见下方 [LAN HTTP 控制接口](#lan-http-控制接口)）。
- **局域网 Minecraft 接管**：可选代理允许原版 Java 1.21.11 客户端接入指定的挂机账号，复用已有的上游连接并在 PSRAM 中重放世界状态；客户端退出后，设备平滑恢复挂机。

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
git clone https://github.com/InfTape/ESP32-MC-Bot.git
cd ESP32-MC-Bot
```

#### 2. 激活 ESP-IDF 环境并配置 Wi-Fi / 账号
```powershell
# Windows PowerShell 激活环境变量（请按你的 ESP-IDF 实际安装路径调整）
. C:\Users\你的用户名\esp\v5.4\esp-idf\export.ps1

# 打开菜单配置
idf.py menuconfig
```
在菜单中选择 **`Minecraft AFK 配置`**：
- 勾选 **`使用 Wi-Fi 联网（实体板）`**
- 填入 **`Wi-Fi SSID`** 和 **`Wi-Fi 密码`**
- 设置 **`Minecraft 服务器主机名 / IP`**（例如 `3c3u.org`）与 **`端口`**（`25565`）
- 设置首个账号的 **`离线模式用户名`** 与 **`AuthMe 登录密码`**
  - 这两项只在 NVS 尚无账号数据时用于初始化账号 1；之后可在网页中管理两个账号
- （可选）**`启用 LAN HTTP 控制接口`** 默认开启，可在此修改端口或设置访问令牌

按 `S` 保存，按 `Q` 退出。

#### 3. 一键编译、烧录并查看监控日志
将开发板通过 USB 插入电脑（假设串口号为 `COM3`）：
```powershell
idf.py -p COM3 flash monitor
```
开发板重启后，串口会依次打印网络初始化、账号连接和 Minecraft 协议阶段日志。

---

### 方式二：在电脑上直接运行 QEMU 模拟挂机（免硬件）

如果手头暂时没有开发板，可以使用仓库提供的 QEMU/OpenEth 配置覆盖层构建固件。QEMU 程序本身由 ESP-IDF 工具管理器安装。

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

QEMU 可以验证固件启动、任务调度、OpenEth 和协议连接流程，但没有 PSRAM（无法启用局域网接管代理），也不能代替实体板稳定性测试或带 Grim 的真实服务器测试。

---

## 主机侧单元测试与代理集成测试

无需开发板即可在宿主机运行测试套件：

```powershell
python -m unittest discover -s tests -v
```

测试套件包含两部分：
1. **原生 C++20 核心模块单元测试**（`tests/test_cpp_core.py` 自动调用宿主机 `g++` / `clang++` 或 WSL `g++` 编译运行 `tests/cpp_unit_tests.cpp`）：直接验证 `mc_wire` 二进制编解码、平地起步与滑行物理控制器、1.21.11 物品槽与组件跳过器、Network NBT 文本提取、实体活体筛选、区块调色板解码与单区块缓存、注册表二分查找及 TCP 序号计时器。
2. **协议表、双账号隔离与架构边界回归检查**（`test_protocol_774.py`、`test_flat_movement.py`、`test_accounts.py`、`test_rank_display.py`）：校验协议 774 封包与组件常量表、`Player Input → Move Player → Client Tick End` 发包顺序、凭据脱敏，以及 `protocol/` 与 `proxy/` 之间的单向无环依赖约束。

在 Linux 或 WSL 环境中（需安装 `g++` 与 `zlib` 开发头文件），还可运行端到端代理集成测试：

```bash
python3 tests/proxy_relay.py
```

该脚本将协议与代理核心编译为宿主机可执行程序，使用本地模拟的上下游 TCP 连接验证白名单 IP 门禁、协议版本校验、半径 4 区块地图读取、Configuration 与大区块重放、双向实时中继、接管/退出交回、慢客户端拥塞恢复及上游 `Start Configuration` 重新配置流程。

### 当前支持边界

- 仅支持 Minecraft Java 1.21.11 / protocol 774 的离线模式服务器；不支持正版加密登录和协议转换。
- 支持服务端在同一 TCP 会话中发送 `Start Configuration` 后重新进入 Configuration/Play；没有实现客户端侧 `Transfer` 新建连接流程。
- 普通聊天使用未签名 Chat Packet；开启强制安全聊天或额外聊天校验的服务器可能拒绝。命令使用独立的 Chat Command 包。
- 移动只覆盖无遮挡、无高差、默认属性的平地，详见下文“移动模型说明”。

---

## 用原版客户端接管挂机账号

1. 在 `idf.py menuconfig` 的 **Minecraft AFK 配置** 中启用 **启用 Minecraft 局域网接管代理**（依赖 `SPIRAM`），设置初始账号槽（默认 1），填写运行原版客户端的电脑的局域网 IPv4 地址，保存并烧录。代理默认使用 TCP 25565。
2. 在网页「账号与服务器」列表中选择「设为默认代理」，并登录对应账号。默认代理设置保存在 NVS 中；切换默认代理会结束当前接管，并让受影响的在线账号重新连接。等默认账号进服并收到脚下区块后，在同一局域网内的 Java 1.21.11 客户端中添加 `<设备IP>:25565`。
3. 客户端接管期间，网页状态的动作栏显示 `客户端接管`（API 返回 `"proxy"`）。退出客户端后，原有上游连接继续由设备保活，网页控制自动恢复。

代理需要 PSRAM，一次接管一个账号，同一时间允许一个客户端。所填 IPv4 地址决定哪台电脑可以接入，Minecraft 客户端连接使用离线握手，请在可信局域网内使用该端口。

设备在 PSRAM 中最多缓存 384 KiB 的配置数据和 625 个区块（重放半径 12，即 25×25 视野），区块帧与近期变化合计最多 4.5 MiB，并优先保留玩家脚下及附近的区块。接管时按由近及远顺序重放配置、玩家坐标、周围区块以及部分状态（如背包和血量），后续再实时中继游戏包。较早的区块变化和历史实体需要等上游再次同步。当前脚下区块必须在缓存中才能开始接管。实时输出队列上限为 512 KiB，慢客户端超过上限会断开并交回控制。尚不能接管时，服务器列表 MOTD 和登录拒绝提示会说明具体原因。

区块加载延迟诊断可通过 `GET /proxy/latency` 读取：设备在 PSRAM 中保留最近 512 笔游戏内 Ping 以及最近 16 笔上游耗时达到 250 毫秒的慢样本。每笔样本中，`upstream_us` 为 ESP32 发送 Ping 到收完应答的总耗时，`ping_ack_us` 为 TCP 对端累计确认这笔 Ping 末字节的耗时，`rx_gap_us` 为期间观察到的上游 TCP 接收序号缺口累计时长（缺少对应测量时为 `null`）；`post_ack` 按完整的 25 毫秒槽统计 ACK 到应答之间的上游 TCP 接收字节数、完整区块数及其线长，以及最长接收静默时长（`window_us` 给出实际统计窗口长度）。

---

## LAN HTTP 控制接口

固件内置一个小型 HTTP 服务器（默认端口 80，可在 menuconfig 中关闭或改端口）。设备联网后，串口日志会打印控制台地址，局域网内任意浏览器打开：

```text
http://<设备IP>/
```

控制台分为**实时控制**、**世界详情**、**账号与服务器**、**设备诊断**四页：
- **实时控制**：展示三维体素地图、快捷栏、背包、方向步行/跳跃/使用/攻击面板，以及底部可折叠三标签终端（**聊天 / 游戏指令**、支持 `help` 与 `↑/↓` 历史的**设备命令行**、2 秒增量拉取的**设备日志**）。
- **世界详情**：查看所在区块缓存元数据、脚下/脚/头方块名与整根方块柱连续段列表。
- **账号与服务器**：独立配置、登录、退出、删除两个离线账号，切换默认代理槽位，修改两个账号共用的目标服务器地址，或从最近成功进入的 8 个服务器连接历史中一键切回。账号密码与保存时的目标服务器绑定，换服后不会向新服务器误发旧服密码；接口和日志均不会回传或打印明文密码（`/login` 与 `/register` 参数自动脱敏），但 NVS 本身未加密，请勿公开含敏感凭据的 Flash/NVS 镜像。
- **设备诊断**：查看目标服务器、累计流量、KeepAlive/Ping 计数、可用堆与历史最低堆水位，以及排队序号 `rank`（优先取最近的 subtitle，否则取 title）。

除全局账号/服务器管理与静态资源接口外，下表中的账号相关端点均接受 `?account=0` 或 `?account=1`（省略时默认操作账号 0）：

| 端点 | 方法 | 说明 |
|---|---|---|
| `/` | GET | 网页控制台（编译期打包进固件，无外部依赖） |
| `/accounts` | GET | 两个账号槽的非敏感配置与连接状态，以及从 0 开始计数的默认代理 `proxy_slot`（代理未启动时为 `null`） |
| `/server` | GET | 读取共用的目标服务器和最近成功进入的服务器历史 `history` |
| `/server` | POST | `{"host":"example.net","port":25565}` 保存目标服务器并为在线账号换服 |
| `/account` | POST | 保存账号 JSON：`{"slot":0,"username":"bot1","password":"...","expected_server":"host:25565","enabled":true,"auto_connect":true}`；用户名不变且省略 `password` 时保留原密码 |
| `/account/connect?account=0` | POST | 立即登录指定账号 |
| `/account/disconnect?account=0` | POST | 立即退出指定账号并停止本次启动期间的自动重连；若仍启用 `auto_connect`，下次重启会再次登录 |
| `/account/delete` | POST | `{"slot":0,"expected_username":"bot1"}` 删除指定账号及其凭据 |
| `/proxy/default` | POST | `{"slot":1}` 将账号 2 设为默认代理并持久化到 NVS |
| `/proxy/latency` | GET | 读取代理模式下的游戏内 Ping 延迟与 TCP 接收窗口诊断样本（仅在启用 `CONFIG_MC_PROXY_ENABLE` 时注册） |
| `/status` | GET | JSON 状态：连接阶段、动作、坐标、附近实体数、运行时长、堆内存、流量、心跳统计与排队序号 `rank` |
| `/log` | GET | 设备日志增量拉取：`?since=<游标>`，响应头 `X-Log-Next` 返回下次游标（环形缓冲默认 16 KB，优先分配在 PSRAM） |
| `/say` | POST | 请求体 = 聊天内容（UTF-8 纯文本，≤256 字节） |
| `/cmd` | POST | 请求体 = 游戏指令，开头 `/` 可省略（如 `home` 或 `/home`，≤256 字节） |
| `/jump` | POST | 原地跳一次（原版 12-tick 跳跃曲线，约 0.6 秒） |
| `/walk` | POST | 步行：`north\|south\|east\|west [距离]`（方向可缩写首字母）或 `dx dz` 相对位移，总距离 ≤32 格 |
| `/use` | POST | 空请求体 = 右键使用手持物品；`x y z [face]` = 对指定方块右键（face：0下 1上 2北 3南 4西 5东，默认 1） |
| `/attack` | POST | 左键攻击 3 格内最近的**活体**实体，命中返回 `{"ok":true,"target":实体ID,"dist":距离}`；无目标返回 409 |
| `/inventory` | GET | 背包 JSON：`{"ok":true,"synced":...,"held":0-8,"slots":[{"s":槽位,"id":物品ID,"n":"物品名","c":数量}…]}`（窗口 0：0 合成输出，1-4 合成格，5-8 盔甲，9-35 背包，36-44 快捷栏，45 副手） |
| `/hold` | POST | 请求体 = `0`~`8`，主手切换到快捷栏对应槽位 |
| `/chunk` | GET | 所在区块缓存信息 + bot 脚下整根方块柱（连续段压缩）+ 脚下/脚/头方块名 |
| `/chunks` | GET | 代理账号返回中心区块 `cx`、`cz`、视距 `radius`（4）、世界版本 `world` 和 9×9 缓存清单 `cached`（北→南、西→东的 0/1 字符串）；非代理账号返回 `{"radius":0}` |
| `/blocks` | GET | `?y0=<起始Y>&count=<层数≤64>` 读取所在区块；代理账号可附加 `&world=<版本>&cx=<区块X>&cz=<区块Z>` 读取清单中的区块。返回 `16×16×count` 个 `uint16` 小端方块状态 ID，响应头含 `X-Chunk-X`、`X-Chunk-Z`、`X-Y0`、`X-Count` |
| `/blockmap.js` | GET | 方块状态区间→方块名映射表（编译期嵌入 Flash，浏览器长缓存） |
| `/materials.js` | GET | 可选的控制台材质图集（本地生成时以 gzip 嵌入 Flash，未生成时返回空占位脚本） |
| `/reconnect` | POST | 掐断当前连接，约 5 秒后由连接任务自动重连 |

`curl` 示例：

```bash
curl http://192.168.1.50/status
curl http://192.168.1.50/accounts
curl -X POST http://192.168.1.50/account -H 'Content-Type: application/json' \
  --data '{"slot":1,"username":"bot2","password":"change-me","expected_server":"3c3u.org:25565","enabled":true,"auto_connect":true}'
curl -X POST 'http://192.168.1.50/account/connect?account=1'
curl -X POST http://192.168.1.50/say --data '大家好'
curl -X POST http://192.168.1.50/cmd --data '/spawn'
curl -X POST http://192.168.1.50/jump
curl -X POST http://192.168.1.50/walk --data 'north 5'        # 向北走 5 格
curl -X POST http://192.168.1.50/walk --data '3 -2'           # 相对位移 +X 3 格、-Z 2 格
curl -X POST http://192.168.1.50/use                          # 右键手持物品（吃食物等）
curl -X POST http://192.168.1.50/use --data '100 64 -20 4'    # 按 (100,64,-20) 处方块的西面
curl -X POST http://192.168.1.50/attack                       # 左键攻击最近的活体
curl -X POST http://192.168.1.50/reconnect
```

聊天/指令/交互仅在进入 Play 状态且未被客户端接管时可用（否则返回 409/502）；重连间隙返回 503；跳跃与步行由每个账号独立的 20 Hz 移动任务串行执行，执行中可再排队 1 个，队列满返回 409。

### 技术实现说明

- **移动模型**：为适配 Minecraft 1.21.11 与 Grim 的客户端 tick 校验，固件按 20 Hz 发送 `Player Input → Move Player → Client Tick End`，并在 `app/movement_physics.hpp` 中模拟原版平地启动加速、地面惯性与松键滑行；末步只选择物理可达的位置而不强行截断，因此短距离命令的实际落点与请求值会有微小物理量化偏差。本项目不实现完整碰撞引擎，仅支持**无遮挡、无高差、默认移动属性的平地**；墙体、边缘、冰/灵魂沙/液体、速度效果与击退不在兼容范围。
- **背包与数据组件解析**：1.21.11 物品槽共有 104 项注册数据组件。`protocol/slot_reader.cpp` 覆盖常见组件、完整网络 NBT 跳过、嵌套容器递归及 1.21.11 的武器/使用效果与 `ResolvableProfile` 结构。遇到未覆盖的复杂组件时只放弃当前包的剩余槽位（包本身有长度框定，协议流绝不错位，且当前槽的物品 ID 与数量仍然有效），后续由服务器单槽更新包自动补全。物品名称表（1505 项，`main/generated/item_names.inc`）由 `minecraft-data` 1.21.11 `items.json` 生成。
- **三维视图与材质图集**：代理账号按机器人上报视距（半径 4，即 9×9 区块）从近到远加载缓存区块，每次在 PSRAM 中按需解压一个区块并返回所选高度层（默认 24 层 = 12 KiB）；非代理账号显示所在单区块缓存。浏览器端使用正交等角 Canvas 2D 渲染并剔除相邻遮挡面。如需嵌入原版客户端方块/物品贴图，可在安装了 Pillow 的 Python 环境中运行下列命令后再执行 `idf.py build`（生成的 `main/generated/dashboard_materials.local.js.gz` 仅保存在本地，已被 Git 忽略）：
  ```powershell
  python tools/generate_dashboard_materials.py "路径/1.21.11.jar" --folia "路径/Folia"
  ```
- **区块调色板按需解码**：命中脚下区块后仅保存 `sections` 原始字节缓冲（典型 20–80 KB），读取方块柱或水平切片时由 `protocol/chunk_palette.cpp` 按需遍历 1.21.5+ 无长度前缀调色板容器（支持单值、间接、直接三种编码）。方块状态表（1166 项，`main/generated/block_states.inc`，最大状态 ID 29670）与前端映射表（`main/generated/block_map.js`）可由 `node tools/generate_protocol_tables.mjs <minecraft-data/data/pc/1.21.11>` 重建。非代理账号仅缓存脚下单个区块且不回写增量方块更新，走出区块后需重连刷新。
- **攻击目标防踢过滤**：`protocol/entity_tracker.cpp` 追踪附近实体（`ClientInformation` 视距为 4，映射表设 256 条硬上限），`/attack` 仅攻击出现过头部转动或带转向移动包的实体。物品、经验球、箭矢不会发送朝向包——原版服务器对攻击此类非活体实体的客户端会直接踢出，该过滤机制可避免误踢。
- **HTTP 鉴权（可选）**：在 menuconfig 中设置 `HTTP 访问令牌` 后，除静态前端资源 `/`、`/blockmap.js`、`/materials.js` 外，其余所有接口都要求 `Authorization: Bearer <令牌>` 请求头（或 `?token=<令牌>` 查询参数）。HTTP 本身不加密，请仅在可信局域网使用。

---

## 项目目录与软件架构

项目采用**单向分层 + 依赖反转**的模块化结构：核心协议编解码、世界模型与运动物理均为零平台依赖的纯 C++20 模块，既嵌入 ESP32 固件，也可直接在宿主机编译运行原生单元测试；协议连接层通过抽象接口 `mc::IUpstreamBridge` 与局域网代理层解耦，消除循环依赖。

```text
ESP32-MC-Bot/
├── CMakeLists.txt                   # 顶层 ESP-IDF 构建脚本（按需挂载 lwIP TCP 钩子）
├── partitions.csv                   # 16 MB Flash 分区映射表
├── sdkconfig.defaults               # 实体硬件默认配置（开启 Wi-Fi 与 PSRAM 动态托管）
├── sdkconfig.defaults.qemu          # QEMU 仿真覆盖配置（关闭 PSRAM，使用 OpenEth）
├── main/
│   ├── CMakeLists.txt               # 主组件构建清单与静态资源嵌入配置
│   ├── Kconfig.projbuild            # menuconfig 可视化配置项定义
│   ├── idf_component.yml            # IDF 组件依赖声明（espressif/zlib）
│   ├── app/                         # 应用编排与运行时控制层
│   │   ├── main.cpp                 # 固件入口 app_main 与堆水位监控任务
│   │   ├── app_limits.hpp           # 全局账号槽位数与主机名长度边界常量
│   │   ├── account_manager.*        # 双账号 NVS 持久化、换服历史与连接任务管理
│   │   ├── bot_control.*            # 线程安全运行时控制门面与 20 Hz 移动任务队列
│   │   ├── movement_physics.hpp     # 纯 C++20 原版平地步行与跳跃物理控制器
│   │   └── network_init.*           # 统一网络初始化（自适应切换 Wi-Fi STA 与 OpenEth）
│   ├── protocol/                    # Minecraft 1.21.11 (774) 协议与世界模型层
│   │   ├── protocol_ids.hpp         # 协议 774 封包 ID 与 104 项物品组件 ID 单一事实来源
│   │   ├── mc_wire.*                # 纯 C++20 VarInt、大端数值与方块坐标编解码原语
│   │   ├── tcp_socket.*             # 带预读缓冲与发送序号回调的 POSIX/lwIP TCP 封装
│   │   ├── chunk_palette.*          # 纯 C++20 1.21.5+ 调色板容器解码与单区块缓存
│   │   ├── entity_tracker.*         # 纯 C++20 有界实体追踪与活体近战目标筛选
│   │   ├── slot_reader.*            # 纯 C++20 物品槽与数据组件有界解析器
│   │   ├── text_component.*         # 纯 C++20 Network NBT 文本组件提取器
│   │   ├── registry_tables.hpp      # 物品与方块状态注册表二分查找封装
│   │   ├── upstream_bridge.hpp      # 上游连接与局域网代理之间的抽象桥接接口
│   │   └── mc_connection.*          # Login / Configuration / Play 状态机与压缩帧收发
│   ├── proxy/                       # 局域网原版客户端接管代理层（可选，依赖 PSRAM）
│   │   ├── mc_proxy.*               # 接管握手、PSRAM 世界状态重放、实时中继与桥接实现
│   │   ├── mc_proxy_latency.*       # 游戏内 Ping 延迟与慢样本环形缓冲
│   │   ├── mc_proxy_transport.*     # lwIP TCP PCB 序号与乱序缺口观测
│   │   ├── mc_proxy_tcp_timing.hpp  # 纯 C++20 TCP ACK/缺口/25ms 窗口计时统计器
│   │   └── mc_proxy_lwip_hook.h     # lwIP TCP 输入钩子宏定义
│   ├── web/                         # 局域网 Web 控制台与日志层
│   │   ├── http_server.*            # esp_http_server REST 路由与流式区块输出
│   │   ├── log_buffer.*             # esp_log 环形缓冲镜像（供 GET /log 增量拉取）
│   │   └── index.html               # 内嵌单页控制台（含三维体素视图、背包与终端）
│   └── generated/                   # 构建期生成的协议 774 注册表与本地材质图集
│       ├── item_names.inc           # 1505 项物品名称表
│       ├── block_states.inc         # 1166 项方块状态区间表
│       └── block_map.js             # 前端方块状态区间映射脚本
├── tests/                           # 宿主机自动化测试套件
│   ├── cpp_unit_tests.cpp           # 纯 C++20 核心模块原生单元测试
│   ├── test_cpp_core.py             # 自动调用宿主机/WSL C++20 编译器执行原生测试
│   ├── test_protocol_774.py         # 协议常量表与模块无环依赖架构测试
│   ├── test_flat_movement.py        # 步行加速曲线与 tick 包序回归测试
│   ├── test_accounts.py             # 双账号隔离与密码脱敏回归测试
│   ├── test_rank_display.py         # Title/Subtitle 排队序号提取回归测试
│   ├── proxy_relay.py               # 局域网接管代理上下游全链路集成测试
│   └── proxy_host/                  # 代理集成测试的宿主机桩头文件与入口夹具
└── tools/                           # 离线资产与代码生成脚本
    ├── generate_protocol_tables.mjs # 从 minecraft-data 生成物品与方块状态表
    └── generate_dashboard_materials.py # 从原版客户端 JAR 生成可选的控制台贴图图集
```

---

## 贡献

欢迎提交 PR 或 Issue。当前仓库没有随附 `LICENSE` 文件，因此 README 不声明具体开源许可证；如需分发、再利用或二次发布，请先向仓库维护者确认授权条件。
