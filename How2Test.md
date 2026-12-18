# 普通构建

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build --output-on-failure
```

以下 IP 按实际环境替换，绑定网卡需要 `sudo`。

# Pi → PC

Pi 监听（eth0 + wlan0）：

```bash
sudo ./build/bin/udp_link_test listen --port 9001 \
  --links eth0=10.77.0.1,wlan0=10.83.222.164
```

PC 发送（Linux / WSL）：

```bash
sudo ./build/bin/udp_link_test send --port 9001 \
  --links eth0=10.77.0.2,wlan0=10.83.222.238 \
  --peers eth0=10.77.0.1,wlan0=10.83.222.164 \
  --count 5
```

PC 发送（Windows PowerShell，两条链路分别执行）：

```powershell
.\scripts\win_udp_link.ps1 -Mode send -BindIp 10.77.0.2 -PeerIp 10.77.0.1 -Port 9001
.\scripts\win_udp_link.ps1 -Mode send -BindIp 10.83.222.238 -PeerIp 10.83.222.164 -Port 9001
```

预期每条链路：`5/5 echoed, loss 0%`。Pi 端按 Ctrl-C 停止。

# PC → Pi

PC 监听（Linux / WSL）：

```bash
sudo ./build/bin/udp_link_test listen --port 9001 \
  --links eth0=10.77.0.2,wlan0=10.83.222.238
```

PC 监听（Windows，两个 PowerShell 窗口）：

```powershell
.\scripts\win_udp_link.ps1 -Mode listen -BindIp 10.77.0.2 -Port 9001 -Count 5
.\scripts\win_udp_link.ps1 -Mode listen -BindIp 10.83.222.238 -Port 9001 -Count 5
```

Pi 发送：

```bash
sudo ./build/bin/udp_link_test send --port 9001 \
  --links eth0=10.77.0.1,wlan0=10.83.222.164 \
  --peers eth0=10.77.0.2,wlan0=10.83.222.238 \
  --count 5
```

预期每条链路：`5/5 echoed, loss 0%`。
