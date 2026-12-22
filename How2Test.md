# 普通构建

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build --output-on-failure
```

以下 IP 按实际环境替换，绑定网卡需要 `sudo`。
---
# 链路通信测试
# PC → Pi

**PC 发送（Linux / WSL）：**
```bash
sudo ./build/bin/udp_link_test send --port 9001 \
  --links eth0=10.77.0.2,wlan0=10.83.222.238 \
  --peers eth0=10.77.0.1,wlan0=10.83.222.164 \
  --count 5
```

**PC 发送（Windows PowerShell，两条链路分别执行）：**

```powershell
.\win_udp_link.ps1 -Mode send -BindIp 10.77.0.2 -PeerIp 10.77.0.1 -Port 9001
.\win_udp_link.ps1 -Mode send -BindIp 10.83.222.238 -PeerIp 10.83.222.164 -Port 9001
```

预期每条链路：`5/5 echoed, loss 0%`。Pi 端按 Ctrl-C 停止。

**Pi 监听（eth0 + wlan0）：**

```bash
sudo ./build/bin/udp_link_test listen --port 9001 \
  --links eth0=10.77.0.1,wlan0=10.83.222.164
```

# Pi → PC
**Pi 发送：**

```bash
sudo ./build/bin/udp_link_test send --port 9001 \
  --links eth0=10.77.0.1,wlan0=10.83.222.164 \
  --peers eth0=10.77.0.2,wlan0=10.83.222.238 \
  --count 5
```

预期每条链路：`5/5 echoed, loss 0%`。

**PC 监听（Linux / WSL）：**

```bash
sudo ./build/bin/udp_link_test listen --port 9001 \
  --links eth0=10.77.0.2,wlan0=10.83.222.238
```

**PC 监听（Windows，两个 PowerShell 窗口）：**

```powershell
.\win_udp_link.ps1 -Mode listen -BindIp 10.77.0.2 -Port 9001 -Count 5
.\win_udp_link.ps1 -Mode listen -BindIp 10.83.222.238 -Port 9001 -Count 5
```

---
# LinkManager 测试

## 1. 本地单测（无需网络）

```bash
ctest --test-dir build --output-on-failure
# 只看 LinkManager 第 8 节：
./build/bin/multipath_tests | sed -n '/8\. LinkManager/,$p'
```

预期：`ctest` 1/1 Passed，`1214/1214 checks passed`。

## 2. 本机 netem 状态验证（可选）

```bash
# 正常 -> Active
./build/bin/link_manager_demo --seconds 5 --port 9600

# 25% 丢包 -> Active -> Degraded
sudo ./scripts/netem_test.sh run lo loss:25% 7 -- \
  ./build/bin/link_manager_demo --seconds 5 --port 9602

# 50% 丢包 -> Active -> Degraded -> Down
sudo ./scripts/netem_test.sh run lo loss:50% 7 -- \
  ./build/bin/link_manager_demo --seconds 5 --port 9603
```

实测结果（2026-12-22）：`loss:25%` 下 `Active -> Degraded`（丢包继续叠加时会短暂 `Down`，
随后有 ACK 回到 `Degraded`）；`loss:50%` 下 `Active -> Degraded -> Down`；
先注入 30% 丢包 3s 再清除 netem，约 2.5s 后 loss 降到 `< 0.10` 并恢复 `Active`。

## 3. Pi ↔ WSL 通信测试

两端都编译本仓库（WSL 里同样 `cmake -S . -B build -G Ninja && cmake --build build`）。
**WSL 作为 prober、Pi 作为 responder**：WSL2 默认 NAT 下由 WSL 主动发起，无需端口映射。

**Pi 端（responder，监听 0.0.0.0:9600）：**

```bash
./build/bin/link_manager_demo --role responder --bind 0.0.0.0 --port 9600 --seconds 30
# 输出：[responder] listening on 0.0.0.0:9600 for 30s
```

**WSL 端（prober，填 Pi 的 Wi-Fi 地址，如 10.83.222.164）：**

```bash
./build/bin/link_manager_demo --role prober --bind 0.0.0.0 \
  --peer 10.83.222.164 --port 9600 --seconds 10
```

预期 WSL 输出：

```text
[prober] local=0.0.0.0 -> peer=10.83.222.164:9600 for 10s
t=0.10 STATE Down -> Active
t=0.10 state=Active   sent=1 acks=1 lost=0 loss=0.00 rtt=0.xx jitter=0.00
```

`state=Active`、`acks` 随 `sent` 增长、`loss=0.00` 即通信正常。若一直 `Down`，先在 WSL
`ping <Pi_IP>` 确认可达，并检查 Windows 防火墙/AP 是否拦住 UDP 9600。

**反向（Pi prober → WSL responder）**：WSL2 默认 NAT 下需在 Windows 管理员终端做端口转发
（`netsh interface portproxy add v4tov4 listenport=9600 connectaddress=<WSL_IP> connectport=9600`
并放行 UDP 9600），或启用 WSL mirrored networking 后直接
`./build/bin/link_manager_demo --role responder --bind 0.0.0.0 --port 9600`。

### 双链路同时探测（Pi eth0 + wlan0）

WSL 能看到两块网卡地址时（本机 WSL `ifconfig`：`eth0 = 10.83.222.238` 对应 PC Wi-Fi，
`eth1 = 10.77.0.2` 对应 PC 直连以太网），可同时走两条链路：

**Pi 端（responder 分别绑定 eth0 / wlan0 的 9600）：**

```bash
# responder 的 --links 格式：iface=本地绑定IP（Pi 自己的两个地址）
./build/bin/link_manager_demo --role responder \
  --links "eth0=10.77.0.1,wlan0=10.83.222.164" \
  --port 9600 --seconds 60
# 输出两行：[responder] link=0 iface=eth0 bind=10.77.0.1:9600
#           [responder] link=1 iface=wlan0 bind=10.83.222.164:9600
```

**WSL 端（prober 同时发两路）：**

```bash
# prober 的 --links 格式：label=对端目标IP（填 Pi 的地址；label 仅显示用）
# WSL 本地源地址不用填，由路由自动选择（eth1=10.77.0.2 / eth0=10.83.222.238）
./build/bin/link_manager_demo --role prober \
  --links "eth0=10.77.0.1,wlan0=10.83.222.164" \
  --port 9600 --seconds 10
```

预期两条链路分别进入 Active：

```text
[prober] link=0 label=eth0 -> peer=10.77.0.1:9600
[prober] link=1 label=wlan0 -> peer=10.83.222.164:9600
t=0.10 link=0(eth0) STATE Down -> Active
t=0.10 link=0(eth0) state=Active sent=1 acks=1 lost=0 loss=0.00 ...
t=0.10 link=1(wlan0) STATE Down -> Active
t=0.10 link=1(wlan0) state=Active sent=1 acks=1 lost=0 loss=0.00 ...
```

说明：

- 两端命令行里写的都是 **Pi 的两个地址**：responder 用来本地绑定（`iface=本地IP`，`iface` 用于 `SO_BINDTODEVICE`，权限不足时加 `sudo`，`-` 表示跳过绑定）；prober 用来指定探测目标（`label=对端IP`，`label` 仅用于显示）。WSL 自己的地址 `10.77.0.2` / `10.83.222.238` 不写进 `--links`，由路由自动选择源网卡。
- WSL 需要有到 `10.77.0.0/24` 的路由（本机 `eth1=10.77.0.2` 即为直连口，`ip route` 可确认）；若没有，eth0 那条会停在 Down。
- Pi 端可另开终端 `sudo tcpdump -ni any 'udp port 9600'` 确认请求/ACK 分别从 eth0 和 wlan0 收发。
- 先起 responder 再跑 prober；同一端口重复启动第二个 responder 会报
  `responder: failed to bind 0.0.0.0:9600`（可用 `ss -lunp | grep :9600` 排查）。
  prober 前几秒 `acks=0` 说明 responder 还没起来，进入 Active 后即正常。

**实测结果（2026-12-22，Pi 5 ↔ WSL）：**

| 链路 | 状态 | 结果 | RTT | Jitter |
|---|---|---|---|---|
| link 0（eth0 直连） | Active | 96/96，loss 0% | 1.25–1.33 ms | 0.14–0.19 ms |
| link 1（wlan0 Wi-Fi） | Active | 96/96，loss 0% | 10.25–14.45 ms | 2.41–8.73 ms |

RTT 差异与直连以太网 / Wi-Fi 特性一致，说明两条链路分别走 Pi 的 `eth0` 和 `wlan0`。

参数：`--role loopback|prober|responder`（默认 loopback）、`--links`、`--bind`、`--peer`、`--port`、
`--seconds`、`--interval-ms`（默认 100 ms），可选 `--iface eth0|wlan0` 按网卡绑定。


