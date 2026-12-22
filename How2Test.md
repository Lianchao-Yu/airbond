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

预期：`ctest` 1/1 Passed，`1202/1202 checks passed`。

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

参数：`--role loopback|prober|responder`（默认 loopback）、`--bind`、`--peer`、`--port`、
`--seconds`、`--interval-ms`（默认 100 ms），可选 `--iface eth0|wlan0` 按网卡绑定。


