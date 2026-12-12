# P0 测试记录 — 双路径连通性与故障切换

日期：2026-12-12　状态：**通过**

## 网络信息

| 设备 | 接口 | 地址 | 备注 |
|---|---|---|---|
| Pi 5 | `eth0` | `10.77.0.1/24` | 直连 PC，无网关，1000 Mb/s 全双工 |
| Pi 5 | `wlan0` | `10.83.222.164/24` | SSID `jasonpc`，ch1，网关 `10.83.222.197` |
| PC (Windows) | 以太网 | `10.77.0.2/24` | 直连 Pi，无网关 |
| PC (Windows) | WLAN | `10.83.222.238/24` | 同一 AP，网关 `10.83.222.197` |

两个网段不重叠：`10.77.0.0/24` 与 `10.83.222.0/24`。

## 测试流程

每条链路一个独立 socket，绑定各自的物理接口；ACK 从哪个 socket 回来，
就证明该路径的去程和回程都通。

**1. Pi 启动接收端**

```bash
cd ~/airbond
python3 -u scripts/pathcheck.py --listen --port 9000 -v
```

**2. PC 发送探针**（Windows PowerShell）

```powershell
.\win_pathcheck.ps1 -Mode send -Port 9000 `
  -Links "1:eth0=10.77.0.2,2:wlan0=10.83.222.238" `
  -Peer  "eth0=10.77.0.1,wlan0=10.83.222.164"
```

`-Links` 是 PC 自己的地址，`-Peer` 是 Pi 的地址。

## 结果

| 链路 | 结果 | 丢包 | 平均 RTT |
|---|---|---|---:|
| eth0 直连 | 20/20 acked | 0% | 2.41 ms |
| wlan0 | 20/20 acked | 0% | 15.14 ms |

反向验证：Pi → PC `ping -c 20 -i 0.2 10.77.0.2` → 20/20，avg 0.9 ms。

## 故障切换

| 测试 | 操作 | 结果 |
|---|---|---|
| 断以太网 | 拔掉 PC 网线 | eth0 `no ACK`；wlan0 20/20（12.68 ms） |
| 恢复 | 插回网线 | 两条链路恢复 20/20 |
| 断 Wi-Fi | 禁用 PC WLAN 网卡 | wlan0 `cannot send`；eth0 20/20 |

结论：任一链路断开，业务自动落到另一条，符合 P0 要求。

## 过程中修复的两个问题

| 问题 | 现象 | 原因 | 修复 |
|---|---|---|---|
| eth0 约 50% 丢包 | ping 交替超时/回复 | EEE 节能以太网，空闲后丢首帧 | `ethtool --set-eee eth0 eee off` |
| VS Code 周期性断连 | SSH 长连接被重置 | Wi-Fi 省电休眠 | `iw dev wlan0 set power_save off` |

两项已持久化（链路 up 时自动生效）：

```bash
sudo ./scripts/net_setup.sh tune
```

安装 `/etc/NetworkManager/dispatcher.d/99-multipath-power`，重启后依然有效。

## 复现所需文件

- `scripts/pathcheck.py` — Pi 端收发探针（Linux）
- `scripts/win_pathcheck.ps1` — PC 端收发探针（Windows，无需 Python）
- `scripts/net_setup.sh` — 台架网络配置与 `tune`
- `docs/pc-windows-p0.md` — PC 侧详细步骤与排障
