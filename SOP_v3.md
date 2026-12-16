# MultiPath — 多链路弱网聚合与抗丢包网关

> Latency-Aware Multipath UDP Gateway for Embedded Linux

> v3 修订：默认直连 Ethernet + Wi-Fi 台架；固定 FEC 子头和探针 Link ID；明确接收缓冲上限；调整 Buildroot 工时。参数是初始设计值，未经过真机验证。
>
> **v4 协议定稿（2026-12-13）：** 公共头改为 **13 B**（Version / Type / Link ID / Payload Length / Session / Type Sequence），
> FEC Header 改为 **7 B**（Base Sequence / Packet Count / Len XOR）。**不设 Magic、Flags、Timestamp**；
> **删除 FEC Group ID 与 Block ID**。v3 中与此冲突的协议定义全部废弃。
> 协议以 `docs/Protocal.svg` 与本文件 3.1 节为准；本文其余章节仅作参考，实际实现按当前设计推进。

## 1. 项目定义

针对移动机器人、无人车和巡检设备在弱网环境下的视频卡顿、遥测丢包与通信中断问题，开发一个基于 C++17 的轻量级多链路 UDP 网关。

默认利用树莓派的直连 Ethernet 与局域网 Wi-Fi 实现两条物理数据路径（无需公网入口）；手机 USB 4G/5G 为可选扩展：控制测试报文采用冗余发送，视频流采用动态分流与 XOR FEC。最终通过 Buildroot 生成可独立启动的嵌入式 Linux 固件。

### 项目目标

- 双链路独立收发、链路质量监测和自动故障切换。
- 控制报文冗余发送、去重与优先级保障。
- H.264 RTP 视频流动态调度、乱序恢复与 FEC。
- 有界缓冲区、高性能批量 UDP I/O 和运行时监控。
- ARM64 真机部署、弱网对照实验和 Buildroot 固件交付。

### 开发约束

| 项目 | 约束 |
|---|---|
| 硬件 | Raspberry Pi 5、手机、PC；Jetson Nano 可选 |
| 主数据链路 | `eth0`（直连 PC）、`wlan0`（局域网 Wi-Fi） |
| 可选数据链路 | `usb0` / `enx*`（手机 USB 4G/5G），有共同可达 Receiver 时启用 |
| 管理接口 | 优先使用未施加故障的接口或本地终端；不假设有第三张独立管理网卡 |
| 语言 | C++17；Shell/Python 用于部署与测试 |
| 核心依赖 | Linux/POSIX API、CMake；FFmpeg 用于视频输入和播放 |
| 开发系统 | 先 Raspberry Pi OS 64-bit，后 Buildroot |
| 代码规模 | 1,000–1,300 行为 MVP 目标，完整实现可适当增加；不含测试和构建配置 |
| 预算 | 不新增硬件，不使用虚拟机 |
| 安全边界 | 仅用于受控实验网络与模拟控制报文，不接管真实车辆或飞控 |

## 2. 系统拓扑

### 2.1 默认物理双链路台架（P0 必做）

```text
Raspberry Pi 5                           PC / Linux Receiver
┌──────────────────────┐                 ┌──────────────────────┐
│ FFmpeg / RTP video   │                 │ FFplay / Control Test│
│ Control Test Stream  │                 │ multipathd           │
│ multipathd           │                 │ Dedup / FEC / Reorder│
├──────────┬───────────┤                 ├──────────┬───────────┤
│ eth0     │ wlan0     │                 │ Ethernet │ Wi-Fi     │
└────┬─────┴─────┬─────┘                 └────┬─────┴─────┬─────┘
     └───────────┼──── Direct Ethernet ────────┘           │
                 └──────── Local Wi-Fi / AP ──────────────┘
```

- 直连 Ethernet 示例：Pi `10.77.0.1/24`，PC `10.77.0.2/24`，不设置默认网关；确保网段与 Wi-Fi 不重叠。
- Wi-Fi 使用现有局域网分配的地址。两端必须能相互访问；若公寓 AP 启用了客户端隔离，可尝试现有 PC 热点（若支持）。
- Receiver 在两个地址上监听 UDP，按链路配置各自的目标 IP；验证回包确实沿对应路径返回。无需公网 IP、端口映射或新增云服务器。
- 若 PC 为 Windows + WSL，先确认两个物理接口的 UDP 入站及回包可用，不能假设 WSL 默认 NAT 能直接接收；必要时使用 Windows 原生接收端进行 P0 连通性检查，或使用现有 Jetson Nano 作为 Linux Receiver（需确认其网络接口条件）。
- 需要现有网线及接收端 Ethernet/Wi-Fi 能力；尚未确认硬件连接条件。若缺少其中任一条件，先使用 Linux network namespace + veth 做可重复验证，不将虚拟路径称为物理双链路。
- 拔网线测试硬断流；用 `tc netem` 在选定的发送方向模拟弱网，避免失去 SSH 管理连接。

### 2.2 可选蜂窝网络扩展（不阻塞 P0）

手机关闭 Wi-Fi 后开启移动数据与 USB 网络共享，Pi 识别 `usb0` / `enx*` 后，可用作第三路径或替换 Ethernet。只有两条路径均能访问同一 Receiver 时才开展真实双 WAN 实验。PC 位于 NAT/CGNAT 后时，可能需要已有的可达公网入口或受控中继；不要求购买服务器，也不要求家庭路由器端口转发。未实现身份认证和加密之前，仅使用可信网络或既有受保护通道，不直接暴露私有协议至不可信公网。

第一版采用专用 UDP/RTP 转发代理，不实现通用 TUN/TAP VPN。视频从 Pi 5 向 Receiver 传输；控制测试流与探针支持双向通信。

## 3. 六个核心模块

| 模块 | 核心职责 | 主要技术 | MVP 代码估算 |
|---|---|---|---:|
| `protocol` | 私有协议、编解码、数据合法性检查 | 字节序、Buffer View | 120–150 |
| `link_manager` | 多链路收发、探测、健康评估、故障切换 | Socket、epoll、timerfd、EWMA、批量 I/O | 300–400 |
| `ctrl_engine` | 控制流冗余、去重、旧报文过滤 | Sequence、64-bit Bitmap | 100–150 |
| `video_fec` | 动态分流、FEC、乱序恢复与超时 | WRR、Pacing、XOR、Bounded Buffer | 300–400 |
| `ctl_cli` | 查询指标、链路与策略管理 | Unix Domain Socket | 100–150 |
| `br2-external` | 固件构建、自启动与异常恢复 | Buildroot、BusyBox、Watchdog | 配置文件 |
| 公共组件 | main、配置、RAII、错误处理 | Modern C++ | 80–150 |
| **合计** | | | **1,000–1,400 行** |

### 3.1 `protocol` — 私有传输协议

固定 **13 字节公共头（Common Header）**，所有多字节整数采用网络字节序。不得直接发送 C++ struct 的原生内存布局。

| 字段 | 大小 | 说明 |
|---|---:|---|
| Version | 1 B | 协议版本，当前为 `1` |
| Type | 1 B | CTRL、VIDEO、FEC、PROBE、PROBE_ACK |
| Link ID | 1 B | 实际逻辑发送路径，`0–7`；`0` 是有效编号 |
| Payload Length | 2 B | 公共头之后的全部字节数（FEC 包包含 7 B FEC Header） |
| Session ID | 4 B | 区分进程重启前后的会话 |
| Type Sequence | 4 B | 同类型报文在会话内的独立递增序号 |
| **Total** | **13 B** | 不包含 Payload |

- `PayloadLength = UDPDataLength − 13`；接收端先确认 `received_size >= 13`，再校验
  `payload_length == received_size − 13`。
- 不设 Magic / Flags / Timestamp：合法性由 Version、Type、Link ID、Payload Length 和类型专用字段共同校验。
  识别误发报文的能力有所降低，这是已接受的取舍；未来通过 Version 扩展。
- 序列空间各自独立：CTRL、VIDEO、FEC、PROBE（按链路）、PROBE_ACK。
  CTRL 的冗余副本使用相同序号；PROBE_ACK 复制对应 PROBE 的序号。
- 探针 RTT 由发送端本地映射 `(Link ID, Type Sequence) → 发送时刻` 计算；进程重启后映射失效，随新 Session 重建。
- 设置保守的 UDP 数据报大小上限（初始 1200 B，含公共头与 FEC Header），调整 FFmpeg RTP 分包以避免 IP 分片。
- 采用显式编解码与边界检查，支持不同 CPU 架构。

**类型专用负载格式：**

| Type | 13 B 公共头之后的布局 |
|---|---|
| CTRL | 原始应用 UDP 数据 |
| VIDEO | 原始 RTP 数据 |
| FEC | `FEC Header`（7 B）+ XOR 冗余数据 |
| PROBE | 空；链路身份由公共头 Link ID 表示 |
| PROBE_ACK | 空；Type Sequence 复制对应 PROBE 的序号 |

**FEC Header（7 B，网络字节序）：**

| 字段 | 大小 | 说明 |
|---|---:|---|
| Base Sequence | 4 B | 组内首个 VIDEO 报文的 Type Sequence |
| Packet Count | 1 B | 保护的原生视频包数 k，合法范围 `1–4` |
| Len XOR | 2 B | 组内 k 个原始 RTP 数据长度的 16 位异或值 |

- FEC 包的 `PayloadLength = 7 + XOR数据长度`。
- 组内视频序号为 `base + i (mod 2^32)`，`i ∈ [0, k)`；接收端通过 Base Sequence 查找视频数据，
  不使用 FEC 自身的 Type Sequence。
- 单个 XOR 冗余包最多恢复一个丢失数据块。
- UDP Payload 上限 1200 B：启用 FEC 时单个原始 RTP 包上限为 **1180 B = 1200 − 13 − 7**；
  无 FEC 时上限 1187 B，但为公平对比建议统一按 1180 B 分包。
- 接收端验证长度、Version、Type、Link ID（0–7）、Packet Count（1–4）以及类型专用字段；
  不得直接将未对齐数据转换为结构体指针。

### 3.2 `link_manager` — 多链路引擎

- 每条链路维护独立 UDP Socket、源地址、接口绑定和对端地址。
- 使用 `SO_BINDTODEVICE` + 策略路由保证报文走指定接口；检查所需权限。
- 使用非阻塞 Socket、level-triggered `epoll` 和 `timerfd` 构建单线程 Reactor。
- 发送周期性探针，对端按原路径返回 ACK；统计 RTT、探针丢包率和抖动。
- 使用 EWMA 平滑链路质量；可用速率先使用配置值，后续结合实际反馈估计。
- 管理 `ACTIVE / DEGRADED / DOWN` 状态及恢复迟滞；手动禁用链路与自动状态分开。
- 每条逻辑链路配置稳定的 1 B Link ID：`eth0 = 0`、`wlan0 = 1`、`usb0 = 2`，`3–7` 保留；`0` 是有效编号。所有报文（含 CTRL / VIDEO）都填写实际发送链路的 Link ID；地址变化或重连不改变 Link ID。
- 对端按 `(Session ID, Link ID)` 保存已探测的 UDP 地址、最近探针序号和更新时间，不以 `(src_ip, src_port)` 作为链路身份。Receiver 从收到 PROBE 的本地路径回送 PROBE_ACK，目标为该探针的实际源 IP/端口。
- 只用合法且更新的 PROBE（按模 2^32 序号比较）刷新地址；重复或过旧探针不覆盖较新的映射。发起端验证 ACK 的 Link ID 和待确认探针序号，再更新 RTT 与链路状态。接口重连后继续使用原 Link ID，进程重启使用新 Session ID；过期映射按超时清理。
- 上述机制仅解决可信实验网中的路径识别与 NAT 漂移，不是身份认证；不允许未经验证的业务包直接改写路径地址。
- 后续采用 `sendmmsg` / `recvmmsg` 批量 I/O，正确处理部分发送和 `EAGAIN`。

### 3.3 `ctrl_engine` — 控制流冗余与去重

- 相同报文使用相同 Session ID 和 Type Sequence，发送至所有可用数据链路。
- 接收端以 64 位滑动窗口位图去重，支持有限乱序与序号回绕。
- 优先交付首个有效副本；状态更新类测试报文不得让旧序号覆盖新状态。
- 为控制流保留独立队列和发送预算；视频积压不能阻塞控制流。
- 控制报文不等待视频 FEC，也不无限重传过期报文。
- 双向通信以已建立的路径会话为基础，测试采用模拟控制报文或 MAVLink 测试流，不执行真实控制动作。

### 3.4 `video_fec` — 自适应视频传输

**链路调度：**

- V0：单链路；V1：Round Robin；V2：Weighted Round Robin；V3：Adaptive WRR。
- 动态权重依据平滑 RTT、丢包、抖动、配置/估计速率及发送队列占用。
- 每条链路配置发送速率上限与 Pacing，避免拥塞时无限堆积 UDP 数据。
- 视频和 FEC 的调度需遵守同样的带宽预算，控制流优先。

**4+1 XOR FEC：**

```text
D0 ─┐
D1 ─┼── XOR ── P
D2 ─┤
D3 ─┘

P = D0 XOR D1 XOR D2 XOR D3
```

- 数据包立即发送，不必等待 FEC 组填满；发送端默认每 2–4 个数据包生成 1 个冗余包，`k = 1` 合法但不默认生成。
- 最大组等待时间初始设为 5 ms（可调）；未满组超时时封闭当前组，发送实际 k 个数据包对应的冗余包（k=1 时为单包副本），下一数据包进入新组。
- 每组 VIDEO 的 Type Sequence 连续（允许 32 位回绕），组内第 i 个包为 `base + i`。VIDEO 包不携带任何 FEC 元数据；FEC 包使用独立的 FEC Type Sequence，不参与 VIDEO 去重 / 排序。
- 以组内最大 RTP 包长度对其他数据做零填充；FEC Header 包含 Base Sequence、Packet Count 和 Len XOR（见 3.1）。若仅缺少块 j，则 `sequence = base + j (mod 2^32)`，原始长度为 Len XOR 与其他已收到数据长度的异或；恢复 XOR 数据后按该长度截取，验证长度合法且不超过冗余数据大小。恢复的是原始 RTP 包，而非私有头。
- 接收端以 `(Session ID, Base Sequence)` 作为纠错组 key，限制最多 32 个活动组（默认值）；以首次收到组内任一包起算，组等待最长 25 ms。组完成或超时后释放，迟到包不能重新创建已关闭的组。
- 视频重排序采用 **25 ms / 16 个包** 的硬上限（任一先触发即跳过缺口，交付可用后续包）；计时从首次观察到序列缺口开始，不能因后续包到达而重置。重复、已交付或迟到的包直接丢弃；超限时优先释放最早阻塞的缺口并记录指标。
- FEC 与重排序共享缺口截止期，不串行叠加两次 25 ms 等待；超过该截止期的恢复数据不再交付。记录 FFplay/RTP 自身缓冲设置，避免将播放器缓冲误算为网关延迟。
- 单个 XOR 冗余包最多恢复一个丢失的数据块；满组冗余比例为 `1/k`（k=4 时 25%，k=2 时 50%），实际字节开销及部分组开销需实测。
- Reed-Solomon、自适应冗余比例留作可选扩展。

### 3.5 `ctl_cli` — 本地管理与遥测

Unix Domain Socket 提供状态快照和配置控制，限制本地管理接口访问权限。

```bash
multipathctl status
multipathctl links
multipathctl stats
multipathctl link down wlan0
multipathctl link up wlan0
multipathctl policy adaptive
multipathctl fec on
multipathctl fec off
```

CLI 至少显示每条链路的 RTT、丢包率、抖动、发送权重、链路状态、发送/接收字节数，以及控制流去重、过期丢弃、FEC 恢复和超时计数。手动 down/up 仅改变应用调度状态，不必直接关闭物理网卡。

### 3.6 `br2-external` — Buildroot 定制固件

- 基于 Pi 5 板级配置建立独立 BR2_EXTERNAL 树和固定版本构建配置。
- 将 `multipathd` 与 `multipathctl` 封装为自定义软件包。
- 保留 Ethernet、Wi-Fi 所需驱动、固件及网络配置工具（如 `brcmfmac`、对应固件、`wpa_supplicant`）；USB 网络共享作为可选扩展，按手机实际协议确认 `rndis_host`、`cdc_ether` 或其他必要驱动。
- 配置 DHCP、Wi-Fi、策略路由、BusyBox init 自启动与只读 RootFS + tmpfs。
- 配置进程重启与硬件 Watchdog；只有健康检查通过时才喂狗。
- 保留 SSH 管理通道，避免网络调试时失去设备访问。
- 备份现有系统后再烧录；不在唯一系统盘上直接做破坏性实验。

## 4. 开发 SOP

按 **真机连通 → 基础通信 → 可靠性 → 自适应策略 → 优化 → 固件部署** 的顺序开发。

### P0 — 网络环境与可行性验证（3–5h）

- [ ] 确认现有网线、PC Ethernet/Wi-Fi 能力和 Receiver 运行环境；Pi 5 启动 Raspberry Pi OS 64-bit。
- [ ] Ethernet 直连并配置独立静态子网；双方连接现有 Wi-Fi，确认无 AP 客户端隔离。
- [ ] 用 `ip -br addr`、`ip route`、`nmcli device status` 确认 Pi 网卡和地址。
- [ ] 分别向 PC 的 Ethernet 与 Wi-Fi 地址发送 UDP 并接收回包；用 tcpdump 验证每个路径的实际接口。
- [ ] 确认双路径可同时工作，实际拔网线、断开 Wi-Fi 验证另一条链路仍可通信；保留本地管理手段。
- [ ] 若物理环境不满足条件，记录原因并使用 namespace/veth 先验证协议。
- [ ] 可选：确认 USB tethering 及共同可达 Receiver；没有公网入口不阻塞主线。

**验收：** 默认台架两条物理链路分别及同时完成 UDP 往返测试，不依赖公网入口；虚拟拓扑仅作为临时替代并单独标记。P0 不通过时先解决连通性，不进入复杂协议实现。

### P1 — Protocol 与单链路传输（4–6h）

- [ ] 创建 CMake 工程、Socket FD RAII 封装、13 B 公共头、7 B FEC Header 与 1 B Link ID 编解码。
- [ ] 完成基本 UDP 转发与控制测试报文收发。
- [ ] 接入 FFmpeg H.264 RTP，接收端使用 FFplay 播放（必要时配置 SDP）。
- [ ] 完成协议边界、非法长度、序号回绕与 MTU 测试。
- [ ] 记录单链路视频吞吐量、丢包、CPU 与延迟基线。

**验收：** Pi 5 到 Receiver 的真实视频可播放；合法报文正确解析，非法报文被拒绝。

### P2 — Linux Multi-Link Transport（6–8h）

> 目标：把 P1 的单链路协议验证升级为 Linux 多链路传输层——一个 epoll Reactor 管理每条物理链路各自的 UDP Socket，完成探测、状态评估与故障切换。

| 子阶段 | 核心任务 | 技术点 | 状态 |
|---|---|---|---|
| P2.1 | 单链路 UDP 收发 | Socket、bind、sendto、recvfrom | 未开始 |
| P2.2 | Socket 资源管理 | RAII、文件描述符、Move Semantics | 未开始 |
| P2.3 | 双物理链路通信 | SO_BINDTODEVICE、Linux Routing | 未开始 |
| P2.4 | 非阻塞事件循环 | epoll、O_NONBLOCK | 未开始 |
| P2.5 | 链路探测与超时 | timerfd、单调时钟、RTT | 未开始 |
| P2.6 | 链路状态管理 | ACTIVE / DEGRADED / DOWN | 未开始 |
| P2.7 | 批量报文收发 | recvmmsg、sendmmsg | 未开始 |

**P2.1 单链路 UDP 收发**

- [ ] 创建 UDP Socket，绑定 `eth0` 地址，完成 `sendto` / `recvfrom` 回显。
- [ ] 校验单包上限 1200 B，处理截断与错误返回。

**P2.2 Socket 资源管理**

- [ ] `SocketFd` RAII 封装：禁止拷贝、支持移动、析构关闭。
- [ ] 移动后源对象不再持有 fd；错误路径不泄漏。

**P2.3 双物理链路通信**

- [ ] 每条链路独立 Socket，用 `SO_BINDTODEVICE` 绑定 `eth0` / `wlan0`。
- [ ] 用 `ip route` / `tcpdump` 验证去程与回程都走对应接口。
- [ ] 静态 Round Robin 同时承载视频/测试流。

**P2.4 非阻塞事件循环**

- [ ] `O_NONBLOCK` + level-triggered `epoll` 单线程 Reactor。
- [ ] 正确处理 `EAGAIN` / `EINTR`，空闲时不忙等。

**P2.5 链路探测与超时**

- [ ] `timerfd` 周期发送 PROBE，记录 `(Link ID, Type Sequence) → 发送时刻`。
- [ ] 校验 PROBE_ACK（Link ID + 序号）后更新 RTT / 丢包 / 抖动。
- [ ] 使用单调时钟，按模 2^32 比较探针新旧序号。
- [ ] 按 `Session ID + Link ID` 管理对端映射，模拟源端口变化与旧探针乱序。

**P2.6 链路状态管理**

- [ ] `ACTIVE / DEGRADED / DOWN` 状态机，EWMA 平滑与恢复迟滞。
- [ ] 手动 down/up 与自动状态分开；断链、弱网、恢复时状态正确切换。

**P2.7 批量报文收发**

- [ ] 用 `sendmmsg` / `recvmmsg` 替代单包收发，正确处理部分完成与 `EAGAIN`。

**验收：** 两条链路可同时收发（每接口 Socket 非阻塞 epoll）；探针 RTT/丢包/抖动统计正确；
状态随断链、弱网与恢复正确改变；一条链路断开时另一条仍正常承载业务。

### P3 — Control Engine（4–6h）

- [ ] 实现控制测试报文双发、会话隔离、64 位滑窗去重。
- [ ] 实现状态更新旧包过滤与控制流优先队列。
- [ ] 对比单链路、双发冗余在随机/突发丢包下的效果。
- [ ] 在视频负载下测试单链路断开与恢复。

**验收：** 重复报文不重复交付；一条链路断开且另一条健康时，测试控制流继续传输；记录实际丢包与延迟，不承诺零丢包。

### P4 — Video Scheduler 与 XOR FEC（10–15h）

- [ ] 实现 WRR、动态权重更新、Pacing 与有界发送队列。
- [ ] 实现 4+1 XOR FEC、5 ms 组超时、7 B FEC Header、长度恢复与部分组封闭规则。
- [ ] 实现最多 32 个活动 FEC 组、25 ms / 16 包重排上限、共享缺口截止期和资源回收。
- [ ] 测试所有单块丢失位置、不等长包、不完整组（k=1/2/3）、双块丢失、FEC 丢失、序号回绕、迟到包及重排窗口超限。
- [ ] 接入真实视频，比较调度与 FEC 的独立贡献。

**验收：** 可恢复范围内数据逐字节一致；不可恢复组超时后正确释放；系统持续运行时内存有界。

### P5 — CLI 与性能优化（5–8h）

- [ ] 实现本地管理 Socket、状态快照及 CLI 命令。
- [ ] 使用 perf/strace 定位瓶颈。
- [ ] 将单包收发升级为 sendmmsg/recvmmsg，正确处理部分完成。
- [ ] 使用固定容量 Buffer Pool，减少不必要的复制和分配。
- [ ] 回归 P1–P4 全部测试，对比批量 I/O 优化前后 CPU、吞吐量与延迟。

**验收：** 不重启守护进程即可调整策略和禁用/恢复路径；性能优化不破坏协议正确性。

### P6 — Buildroot 固件部署（12–20h）

- [ ] 固定 Buildroot 及内核版本，生成 Pi 5 基础镜像。
- [ ] 创建 br2-external 树，交叉编译并安装应用。
- [ ] 配置 Ethernet、Wi-Fi、固件、DHCP、路由和管理接口；可选联调 USB tethering 驱动。
- [ ] 配置只读根文件系统、tmpfs、服务自启动和 Watchdog。
- [ ] 完成 SD 卡镜像备份、真机启动和重启恢复验证。

**验收：** Pi 5 从定制镜像启动，自动运行 multipathd，已配置网络可用后自动建立数据路径，无需手工安装应用。

### P7 — 系统测试与交付（6–10h）

- [ ] 通过 tc netem 注入可重复的弱网条件，避免影响管理通道。
- [ ] 实际拔插 Ethernet、断开及恢复 Wi-Fi，记录链路状态和恢复过程；有条件再测试 USB 蜂窝路径。
- [ ] 完成视频流、控制流并发以及持续运行测试。
- [ ] 输出原始 CSV、实验配置、性能对比图与 Demo。
- [ ] 完成 README、协议文档、部署说明、故障排查说明和 Release。

**验收：** 在相同测试负载和网络条件下给出可复现的单路径、多路径及 FEC 对照结果；区分模拟故障与实际物理断链。

## 5. Benchmark 与验收矩阵

### 5.1 对照组

| Version | 方案 | 主要验证点 |
|---|---|---|
| V0 | Single Ethernet / Single Wi-Fi | 两种默认单路径基线；蜂窝为可选附加基线 |
| V1 | Dual-path Round Robin | 静态分流 |
| V2 | Control Duplication | 控制流冗余收益 |
| V3 | Adaptive WRR + Pacing | 动态调度收益 |
| V4 | V3 + XOR FEC | 纠错收益与额外流量 |
| V5 | V4 + Batch I/O | CPU/吞吐量优化 |

各组使用相同视频、输入码率、控制报文频率和测试时长。控制双发与 FEC 单独开关；FEC 实验同时报告额外带宽，并尽可能增加等总发送速率的对照组。

### 5.2 测试条件

| Scenario | 测试设置（初始建议） |
|---|---|
| 正常网络 | 无额外 netem 损伤 |
| 随机丢包 | 0%、5%、10%、20%、30% |
| 突发丢包 | 固定种子/模型、记录配置 |
| 异构延迟 | 一条低延迟，一条高延迟；10–200 ms 注入范围 |
| 带宽不对称 | 受限链路与高速链路，实际速率据设备测试确定 |
| 单链路故障 | Ethernet 拔线、Wi-Fi 断开、恢复；可选 USB 蜂窝断开 |
| 高负载 | 视频 + 固定频率控制测试报文 |
| 长时运行 | 建议至少 1 小时；有余力做 24 小时 |

无需全参数组合。每组建议重复至少 3 次，记录随机种子、接口、码率、系统版本与测试时长。

### 5.3 量化指标

| 指标 | 单位 / 定义 |
|---|---|
| Control Delivery Rate | 唯一有效接收报文 / 已发送逻辑报文 |
| Control RTT P50/P99 | ms，发送端同一单调时钟测量 |
| Deadline Miss Rate | 超过预设 RTT 截止期或未收到响应的比例 |
| Video Goodput | Mbps，有效 RTP 数据，不含冗余和重复 |
| Residual Packet Loss | FEC 与重排序处理后的有效丢包率 |
| FEC Recovery / Overhead | 成功恢复数、冗余字节 / 原始字节 |
| Video Freeze Duration | 播放端帧间隔超阈值的累计时长，记录阈值 |
| Failover Time | 断链至业务恢复（区分链路状态检测时间） |
| Reorder / FEC Buffer | 峰值包数、活动组数、缺口等待时间、超时及迟到丢弃计数 |
| CPU / RSS | CPU 占用率、MiB |
| System Calls | 每秒或每千个报文的系统调用次数 |
| Boot-to-Service Ready | 固件启动至网关服务就绪时间 |

未经时钟同步不报告跨设备单向绝对延迟。所有性能改善比例均由实测得出，不提前承诺零卡顿或固定提升倍数。

## 6. 项目目录

```text
MultiPath/
├── CMakeLists.txt
├── README.md
├── SOP.md
├── include/multipath/
├── src/
│   ├── protocol.cpp
│   ├── link_manager.cpp
│   ├── ctrl_engine.cpp
│   ├── video_fec.cpp
│   └── common/
├── apps/
│   ├── multipathd.cpp
│   └── multipathctl.cpp
├── config/
├── tests/
├── benchmarks/
├── scripts/
│   ├── net_setup.sh
│   ├── netem_test.sh
│   └── benchmark.py
├── docs/
│   ├── protocol.md
│   └── evaluation.md
└── br2-external/
    ├── external.desc
    ├── external.mk
    ├── Config.in
    ├── configs/multipath_rpi5_defconfig
    ├── package/multipath/
    │   ├── Config.in
    │   ├── multipath.mk
    │   └── S90multipath
    └── board/raspberrypi5/
        ├── linux.fragment
        ├── genimage.cfg
        └── rootfs-overlay/
```

## 7. 工时与里程碑

| Phase | 内容 | 工时估算 | 状态 |
|---|---|---:|---|
| P0 | 网络可行性 | 3–5h | 未开始 |
| P1 | 基础协议与视频传输 | 4–6h | 未开始 |
| P2 | 双链路管理 | 6–8h | 未开始 |
| P3 | 控制冗余与去重 | 4–6h | 未开始 |
| P4 | 调度与 XOR FEC | 10–15h | 未开始 |
| P5 | CLI 与性能优化 | 5–8h | 未开始 |
| P6 | Buildroot 部署 | 12–20h | 未开始 |
| P7 | 实验与交付 | 6–10h | 未开始 |
| **Total** | | **50–78h** | |

- **M1（P0–P3，17–25h）：** 双链路真机传输与冗余控制流 MVP。
- **M2（P0–P5，32–48h）：** 自适应调度、FEC、可管理的完整 C++ 网关。
- **M3（P0–P7，50–78h）：** 定制固件、完整实验和求职交付版本。

以上工时为规划估算，不含可能发生的网络可达性和板级固件兼容问题。若时间不足，先完成核心功能和基准测试，Buildroot 延后；不为追求代码行数削减正确性测试。

## 8. 最终交付 Checklist

- [ ] C++17 核心源码、CMake、编解码与 FEC 单元测试。
- [ ] Pi 5 + Receiver 的 Ethernet 直连与 Wi-Fi 真实双路径实验；可选手机 USB 网络共享双 WAN 实验。
- [ ] H.264 RTP 实际播放、控制测试流冗余和故障切换 Demo。
- [ ] 自动化弱网测试脚本、基线与优化后的原始数据。
- [ ] Buildroot 外部树、可重建的配置和启动镜像。
- [ ] README、架构图、协议文档、测试报告与限制说明。

## 9. 参考项目与范围限制

参考资料（作为架构和实现参考，不直接复刻）：

- [Glorytun](https://github.com/angt/glorytun) — 多路径 UDP 隧道。
- [Longhair](https://github.com/catid/longhair) — 后续 Reed-Solomon FEC 参考。
- [SRT](https://github.com/Haivision/srt) — 弱网实时视频传输参考。
- [RFC 5109](https://www.rfc-editor.org/rfc/rfc5109) — RTP XOR FEC 及长度恢复思想（本项目为私有协议，不宣称兼容该 RFC）。
- [Buildroot Manual](https://buildroot.org/downloads/manual/manual.html) — 外部树、软件包及系统构建。

第一版不实现完整 TCP/IP 协议栈、通用 VPN、复杂拥塞控制算法、视频编解码器、真实飞控接管、OTA 和公网生产级安全协议。优先保证真实通信、协议正确性、明确的资源边界及可复现性能结果。
