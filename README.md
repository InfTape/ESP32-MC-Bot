# ESP32-MC-Bot

[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v5.2%2B-blue.svg)](https://docs.espressif.com/projects/esp-idf/zh_CN/latest/esp32s3/)
[![Minecraft Protocol](https://img.shields.io/badge/Minecraft-1.21.11%20(Protocol%20774)-green.svg)](https://minecraft.wiki/w/Protocol_version)
[![Target](https://img.shields.io/badge/Target-ESP32--S3-orange.svg)]()

**ESP32-MC-Bot** 是一个运行在 **ESP32-S3** 上的 Minecraft Java 离线账号挂机机器人。固件直接实现 Java 1.21.11（协议版本 774）的 Login、Configuration 与 Play 状态机，支持两个离线账号、AuthMe 自动登录、同一连接内的重新配置、断线重连、平地移动和 LAN 网页控制。

> 当前版本仅支持 `online-mode=false` 的服务器，不实现 Minecraft 正版登录所需的加密握手。协议固定为 774，不提供多版本转换。

---

## 核心特性

- **低资源挂机**：面向 ESP32-S3 N16R8（16 MB Flash + 8 MB OPI PSRAM），通过 Wi-Fi STA 长时间维持 Minecraft TCP 会话。实际功耗取决于开发板、电源和 Wi-Fi 环境，本项目未提供统一功耗测量值。
- **双账号与自动重连**：两个账号各有独立连接任务；启用并要求在线的账号在连接结束后等待约 5 秒再尝试重连。这里的 5 秒是重试前等待时间，不包含 DNS、TCP 和 Minecraft 登录耗时。
- **自动验证与协议保活**：收到 Join Game 后发送 `Player Loaded`，按账号配置发送 `/login <密码>`，随后发送消息 `"1"`；持续回复 Configuration/Play 阶段的 `KeepAlive` 与 `Ping`。
- **有界大包处理与单区块缓存**：压缩包解压后超过 100,000 字节时先窥探包 ID 和区块坐标；只为 bot 当前区块尝试完整解压并缓存 sections，其余大包丢弃。单帧硬上限由 `MC_MAX_FRAME_LENGTH` 配置，默认 1 MiB。
- **真机与 QEMU 两种网络后端**：实体板使用 Wi-Fi STA 和外部 PSRAM；QEMU 构建关闭 PSRAM 并使用 OpenEth 虚拟网卡。仓库提供 QEMU 配置覆盖层，不包含 QEMU 本体。
- **运行状态监测**：`monitor_task` 每 5 秒打印当前可用 Heap 与历史最低值；只有启用 FreeRTOS runtime stats 的构建（QEMU 默认覆盖层已启用）才额外打印任务运行时间统计。
- **LAN 网页控制台**：内置小型 HTTP 服务器，局域网内浏览器打开 `http://<设备IP>/` 即可实时查看状态、远程发聊天/指令、一键断线重连（详见下方 [运行时控制](#lan-http-控制接口)）。
- **局域网 Minecraft 接管**：可选代理允许原版 Java 1.21.11 客户端接入指定的挂机账号，复用已有的上游连接。客户端退出后，设备恢复挂机。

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

QEMU 可以验证固件启动、任务调度、OpenEth 和协议连接流程，但没有 PSRAM，也不能代替实体板稳定性测试或带 Grim 的真实服务器测试。

### 平地移动回归测试

无需开发板即可运行主机侧静态/数学回归检查，包括协议 774 的封包 ID、双账号隔离、物品/方块表、title/subtitle 排队信息，以及平地起步加速曲线和
`Player Input → Move Player → Client Tick End` 包序：

```powershell
python -m unittest discover -s tests -v
```

这些测试读取源码并验证常量、结构和运动数学模型，不会启动固件、连接真实 Minecraft 服务器或证明 Grim 环境下的完整兼容性。

### 当前支持边界

- 仅支持 Minecraft Java 1.21.11 / protocol 774 的离线模式服务器；不支持正版加密登录和协议转换。
- 支持服务端在同一 TCP 会话中发送 `Start Configuration` 后重新进入 Configuration/Play；没有实现客户端侧 `Transfer` 新建连接流程。
- 普通聊天使用未签名 Chat Packet；开启强制安全聊天或额外聊天校验的服务器可能拒绝。命令使用独立的 Chat Command 包。
- 移动只覆盖无遮挡、无高差、默认属性的平地，详见下文“移动模型说明”。

---

## 用原版客户端接管挂机账号

1. 在 `idf.py menuconfig` 的 **Minecraft AFK 配置** 中启用 **Minecraft 局域网接管代理**。设置初始账号槽（默认 1），填写运行原版客户端的电脑的局域网 IPv4 地址，保存并烧录。代理默认使用 TCP 25565。
2. 在网页「账号与服务器」列表中选择「设为默认代理」，并登录对应账号。默认代理设置保存在设备上。切换会结束当前接管，并让受影响的在线账号重新连接。等默认账号进服并收到区块后，在同一局域网内的 Java 客户端中添加 `<设备IP>:25565`。
3. 客户端接管期间，网页状态的动作栏显示 `proxy`。退出客户端后，原有上游连接继续由设备保活，网页控制恢复。

代理需要 PSRAM，一次接管一个账号，同一时间允许一个客户端。所填 IPv4 地址决定哪台电脑可以控制账号，Minecraft 客户端连接使用离线握手。请在可信局域网使用该端口。

设备在 PSRAM 中最多缓存 384 KiB 的配置数据和 625 个区块（覆盖半径 12 的 25×25 视野），区块帧与近期变化合计最多 4.5 MiB，并优先保留玩家脚下及附近的区块。接管时按由近及远顺序重放配置、玩家坐标、周围区块以及部分状态（如背包和血量），后续再实时中继游戏包。较早的区块变化和历史实体需要等上游再次同步。当前区块必须在缓存中才能接管。实时输出队列上限为 512 KiB，慢客户端超过上限会断开并交回控制。尚不能接管时，服务器列表和加入提示会说明当前原因。

可在 Linux 或 WSL 中用 `python3 tests/proxy_relay.py` 运行代理集成测试。测试需要 G++ 和 zlib 开发头文件，使用本地模拟的上下游连接。

区块加载延迟诊断可在复测结束后通过 `GET /proxy/latency` 读取。设备在 PSRAM
中保留最近 512 笔游戏内 Ping，以及最近 16 笔上游耗时达到 250 毫秒的记录。
每笔的 `upstream_us` 是 ESP32 开始发送 Ping 到读完应答的耗时，
`ping_ack_us` 是其中到 TCP 对端累计确认这笔 Ping 最后一个字节的耗时，
`rx_gap_us` 是期间观察到的上游 TCP 接收序号缺口的累计时长。
字段为 `null` 时表示样本缺少对应测量。
每笔的 `post_ack` 统计从 ACK 到应答之间完整的 25 毫秒窗口。它包含上游 TCP
数据字节数、已完整读取的区块数及其协议帧字节数，以及窗口内最长的无数据时长。
窗口两端不足 25 毫秒的部分单独留出；`window_us` 给出实际统计范围。

---

## LAN HTTP 控制接口

固件内置一个小型 HTTP 服务器（默认端口 80，可在 menuconfig 中关闭或改端口）。设备联网后，串口日志会打印控制台地址，局域网内任意浏览器（手机连同一 Wi-Fi 即可）打开：

```
http://<设备IP>/
```

网页控制台可保存并独立运行两个离线账号；账号名、密码、启用状态和自动登录设置保存在 NVS。页面切换账号后，状态、移动、背包和交互操作都会作用于所选账号，两个账号可以同时在线。接口和日志不会回传完整登录密码，`/login` 与 `/register` 日志会隐藏参数；保存时省略密码字段会保留原密码。NVS 中的账号密码不是加密存储，不应把含生产凭据的 flash/NVS 镜像公开。

网页控制台每 3 秒自动刷新状态，支持发送聊天/指令、方向步行/跳跃/右键使用/左键攻击按钮与一键断线重连；页面有一个命令行（输入 `help` 查看用法，支持 ↑/↓ 历史），可触达全部功能——包括按钮覆盖不到的对角线步行 `walk dx dz` 与指定方块交互 `use x y z face`；底部「设备日志」面板实时镜像 esp_log 输出（2 秒增量拉取、支持暂停/清屏、贴底自动跟随滚动），不插串口线也能远程 debug。也可以直接调 REST 接口。除 `/accounts` 和账号管理接口外，下表中的账号相关端点都接受 `?account=0` 或 `?account=1`；省略时使用账号 0：

「切换服务器」可以保存两个账号槽共用的目标域名或 IP 和端口。设置保存在设备上，初次使用时取编译配置的默认地址。保存新地址会让正在连接或在线的账号重连，并结束当前接管会话。账号只向保存 AuthMe 密码时的服务器发送该密码；新服务器需要 AuthMe 时，可在切换后为相应账号保存密码。

「账号管理」列出两个槽位和默认代理标记，可单独编辑、登录、退出或删除账号。删除会退出游戏并清除该槽位的账号和密码。「连接历史」记录从本版固件开始最近成功进入的 8 个不同服务器，可直接切回。

| 端点 | 方法 | 说明 |
|---|---|---|
| `/` | GET | 网页控制台（内嵌固件，无外部依赖） |
| `/accounts` | GET | 两个账号槽的非敏感配置与连接状态，以及从 0 开始计数的默认代理 `proxy_slot`。代理未启动时该字段为 `null` |
| `/server` | GET | 读取共用的目标服务器和最近成功进入的服务器列表 `history` |
| `/server` | POST | `{"host":"example.net","port":25565}` 保存目标并为在线账号换服 |
| `/account` | POST | 保存账号 JSON：`{"slot":0,"username":"bot1","password":"...","enabled":true,"auto_connect":true}`。用户名保持一致时，省略 `password` 字段会保留原密码 |
| `/account/connect?account=0` | POST | 立即登录指定账号 |
| `/account/disconnect?account=0` | POST | 立即退出指定账号，并停止本次启动期间的自动重连；若仍启用 `auto_connect`，设备下次启动会再次登录 |
| `/account/delete` | POST | `{"slot":0,"expected_username":"bot1"}` 删除指定账号及其凭据 |
| `/proxy/default` | POST | `{"slot":1}` 将账号 2 设为默认代理，并持久化设置 |
| `/status` | GET | JSON 状态：连接状态、排队序号 `rank`、坐标、当前动作、附近实体数、设备运行时长、堆内存、流量与心跳统计；`rank` 优先取最近的 subtitle，否则取 title |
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
| `/chunks` | GET | 代理账号返回中心区块 `cx`、`cz`、视距 `radius`、世界版本 `world` 和缓存清单 `cached`。清单为从北到南逐行、每行从西到东的 0/1 字符串。其他账号返回 `radius:0` |
| `/blocks` | GET | `?y0=<起始Y>&count=<层数≤64>` 读取所在区块。代理账号可附加 `&world=<版本>&cx=<区块X>&cz=<区块Z>` 读取清单中的区块。返回 16×16×count 个 uint16 小端方块状态 ID，响应头含 `X-Chunk-X`、`X-Chunk-Z`、`X-Y0`、`X-Count` |
| `/blockmap.js` | GET | 方块状态区间→方块名映射表（构建期生成、烧进 flash，浏览器长缓存一次加载） |
| `/materials.js` | GET | 可选的控制台材质图集，构建时嵌入 flash，浏览器缓存 |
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

**三维视图**以 bot 为中心。代理账号按客户端上报的视距显示周围区块，半径 4 对应 9×9 个区块。网页先读取缓存清单，从近到远逐块加载，并用网格标出缺失区块。默认显示 24 层。视图定期补齐新缓存的区块，点击「刷新区块」会重新读取当前范围。其他账号使用所在区块的本地缓存。

ESP32 复用代理的压缩区块缓存，每次在 PSRAM 中解压一个区块，并返回所选高度的方块状态（24 层为 12 KiB）。视图显示区块载入时的快照。浏览器的 Canvas 2D 渲染会剔除相邻方块间的遮挡面，并支持拖动旋转、滚轮或双指缩放，以及调整高度窗口。

控制台分为实时控制、世界详情、账号与服务器、设备诊断四页。实时控制集中展示地图、快捷栏和移动操作。在终端标签中可切换聊天与游戏指令、设备命令行和设备日志。

如需使用已安装的 Java 客户端材质，在有 Pillow 的 Python 环境中运行下列命令，然后执行 `idf.py reconfigure build`。可选的 `--folia` 提供方块地图色。生成的图集只嵌入本地构建，并由浏览器解码。远景使用纹理采样色，近景按方块名称使用代表性的顶面和侧面贴图。

```powershell
python tools/generate_dashboard_materials.py "路径/1.21.11.jar" --folia "路径/Folia"
```

**区块读取说明**：区块包动辄数百 KB（大头是光照数据）。解压后长度超过 100,000 字节的压缩包会先**流式解压前 16 字节**窥探包 ID 与区块坐标——只有当它正是 bot 所在的区块、且内存分配得起时才完整解压；其余大包丢弃。若线上的压缩帧本身超过 `MC_MAX_FRAME_LENGTH`（默认 1 MiB），连接会报错并进入外层重连；若当前最大连续堆不足以容纳帧，则流式读走并丢弃该帧。命中后仅保留 sections 原始缓冲（典型 20-80 KB），方块按需从调色板解码（支持单值/间接/直接三种编码，1.21.5+ 无长度前缀格式）。方块状态 ID→名称表（1166 项，`block_states.inc`，最大状态 ID 29670）由 minecraft-data 1.21.11 `blocks.json` 生成；物品/方块表均可用 `node tools/generate_protocol_tables.mjs <minecraft-data/data/pc/1.21.11>` 重建。只缓存**一个**区块：走出该区块后缓存标记为非当前；由于没有主动请求重发，通常需要重连才能重新获取当前区块。方块更新包暂不回写，缓存是加载时刻的快照。网页「所在区块」卡片与命令行 `chunk` 展示方块柱连续段与脚下方块。

**攻击目标选择说明**：固件内置轻量实体追踪器（解析生成/移动/传送/移除包；视距为 2，服务器只同步附近实体，映射表仍有 256 条硬上限）。`/attack` 只攻击有「朝向证据」的实体——收到过头部转动或带转向移动包的才算活体；物品、经验球、箭矢永远不发这类包，而原版服务器对攻击它们的处理是**直接踢出**，此过滤即为防踢。副作用是完全静止不动的生物可能暂时不被识别为活体（动一下就会被标记）。触及距离按原版近战 3 格判定。

**鉴权（可选）**：在 menuconfig 中设置 `HTTP 访问令牌` 后，除网页本身和只读静态映射 `/blockmap.js` 外，其余接口都要求 `Authorization: Bearer <令牌>` 请求头（或 `?token=<令牌>` 查询参数）。网页控制台可在「访问令牌」折叠栏中填写并保存到浏览器本地。令牌留空表示控制接口完全开放；HTTP 本身不加密，请只在可信 LAN 使用，不要直接映射到公网。

---

## 核心代码结构

```text
ESP32-MC-Bot/
├── CMakeLists.txt             # 顶层构建脚本
├── partitions.csv             # 16 MB Flash 分区映射表
├── sdkconfig.defaults         # 实体硬件默认配置（开启 Wi-Fi 与 PSRAM 动态托管）
├── sdkconfig.defaults.qemu    # 电脑 QEMU 仿真覆盖配置（使用 OpenEth 虚拟以太网）
├── tests/                     # 主机侧静态、协议表与移动数学回归测试
├── tools/                     # 协议注册表生成脚本
└── main/
    ├── Kconfig.projbuild      # menuconfig 用户可视化配置选项
    ├── main.cpp               # 程序入口 app_main、网络与双账号任务调度
    ├── mc_protocol.hpp / .cpp # Minecraft 1.21.11 (774) 底层协议解包/打包/Zlib解压与过滤逻辑
    ├── text_component.hpp / .cpp # title/subtitle 的 Network NBT 文本提取
    ├── slot_reader.hpp / .cpp # 1.21.11 物品槽与数据组件的有界解析
    ├── network_init.hpp / .cpp # 统一网络初始化接口（自适应切换 Wi-Fi 与 OpenEth）
    ├── account_manager.hpp / .cpp # 双账号 NVS 配置、独立连接任务与登录/退出管理
    ├── bot_control.hpp / .cpp # 双连接运行时控制与独立移动队列
    ├── http_server.hpp / .cpp # LAN HTTP 控制接口（网页控制台 + REST）
    ├── log_buffer.hpp / .cpp  # esp_log 网页镜像环形缓冲
    ├── item_names.inc / block_states.inc / block_map.js # 构建期生成的协议 774 注册表
    └── index.html             # 网页控制台（编译期打包进固件）
```

---

## 贡献

欢迎提交 PR 或 Issue。当前仓库没有随附 `LICENSE` 文件，因此 README 不声明具体开源许可证；如需分发、再利用或二次发布，请先向仓库维护者确认授权条件。
