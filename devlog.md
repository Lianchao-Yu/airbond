# Devlog

## 当前状态

阶段：**P1 进行中** — 协议编解码已实现，可编译通过；尚无单元测试。
最近提交：`21ceb2c feat:implement protocal encode & decode`

## 2026-12-12

| 内容 | 结果 |
|---|---|
| 开发环境 | Pi 5 / Debian 13，C++17 + CMake/Ninja、FFmpeg 7.1、网络工具、Python venv |
| P0 双路径验证 | 通过，详见 `Phase/p0.md` |
| eth0 直连 | Pi `10.77.0.1` ↔ PC `10.77.0.2`，20/20，2.4 ms |
| wlan0 | Pi `10.83.222.164` ↔ PC `10.83.222.238`，20/20，15 ms |
| 故障切换 | 拔网线、断 Wi-Fi 均自动切换，恢复后正常 |
| 问题修复 | EEE 导致 eth0 约 50% 丢包；Wi-Fi 省电导致 SSH 重置；已持久化 |
| 测试工具 | `net_setup.sh`、`netem_test.sh`、`pathcheck.py`、`win_pathcheck.ps1`、`win_allow_udp.ps1` |
| 协议设计 | v4 定稿：13 B 公共头 + 7 B FEC Header，无 Magic/Flags/Timestamp |
| 文档 | `SOP_v3.md` 更新为 v4 协议；`docs/Protocal.svg` |

## 2026-12-13

| 内容 | 结果 |
|---|---|
| 协议框架 | `CommonHeader`、`FecHeader`、`PacketView` + 常量（Version 1、Link 0–7、1200 B、1180 B） |
| 编解码 | 大端 uint16/uint32 读写；公共头与 FEC Header 编解码 |
| 校验 | Type、Version、Link ID、Payload Length、Packet Count(1–4) |
| Type 编号 | CTRL=1, VIDEO=2, FEC=3, PROBE=4, PROBE_ACK=5 |
| 构建 | `cmake --build` 与 `-DMULTIPATH_WERROR=ON` 均通过 |

## 下一步

- decode_packet()
- encode_packet()
- 单元测试
- UDP Socket 接入

