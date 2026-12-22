# Devlog

## Status

Phase: **P2 in progress** — P2.1–P2.5 complete (Socket RAII, UDP Transport, epoll loop, timerfd + probe/RTT/loss/link state); 575 checks pass.
Last commit: `33d6c8a fix(P2.5): harden probe timeout, ack and link state handling`

## 2026-12-12

| Item | Result |
|---|---|
| Environment | Raspberry Pi 5 / Debian 13; C++17 + CMake/Ninja, FFmpeg 7.1, network tools, Python venv |
| P0 dual-path | Passed; see `Phase/p0.md` |
| eth0 (direct) | Pi `10.77.0.1` ↔ PC `10.77.0.2`, 20/20, 2.4 ms |
| wlan0 | Pi `10.83.222.164` ↔ PC `10.83.222.238`, 20/20, 15 ms |
| Failover | Cable pull and Wi-Fi drop both switch over automatically; recovery verified |
| Fixes | EEE caused ~50% loss on eth0; Wi-Fi power save reset SSH sessions; both persisted |
| Test tools | `net_setup.sh`, `netem_test.sh`, `pathcheck.py`, `win_pathcheck.ps1`, `win_allow_udp.ps1` |
| Protocol design | v4 frozen: 13 B common header + 7 B FEC header, no Magic/Flags/Timestamp |
| Docs | `SOP_v3.md` updated to v4; `docs/Protocal.svg` |

## 2026-12-13

| Item | Result |
|---|---|
| Protocol frame | `CommonHeader`, `FecHeader`, `PacketView` + constants (version 1, links 0–7, 1200 B, 1180 B) |
| Codec | big-endian uint16/uint32 helpers; common header and FEC header encode/decode |
| Validation | type, version, link ID, payload length, packet count (1–4) |
| Type values | CTRL=1, VIDEO=2, FEC=3, PROBE=4, PROBE_ACK=5 |
| Build | `cmake --build` and `-DMULTIPATH_WERROR=ON` both pass |

## 2026-12-14

| Item | Result |
|---|---|
| Packet decode | `packet_decode()` validates lengths, common header and FEC header; fills `PacketView` |
| FEC in view | `PacketView::fec_header` as `std::optional<FecHeader>`; cleared for non-FEC packets |
| Unit tests | `tests/unit1.cpp`: header codec, validation and `packet_decode`; 225 checks pass |

## 2026-12-15

| Item | Result |
|---|---|
| Packet encode | `packet_encode()` with `PacketSend`: validates headers/lengths, writes common header, FEC header and data |
| Tests | organized as golden bytes / round-trip / negative / boundary / robustness; 395 checks pass |
| Checks | `-Werror` build clean; ASan + UBSan clean |

## 2026-12-17

| Item | Result |
|---|---|
| P2.1 Socket RAII | `SocketFd`: move-only, RAII close, `SOCK_CLOEXEC` |
| P2.2 Single-link UDP | `create_udp` / `bind_ipv4` / `send_to` / `recv_from`; loopback test passes (426 checks) |
| P2.3 Dual-link UDP | `bind_to_device()` (`SO_BINDTODEVICE`); `udp_link_test` + `win_udp_link.ps1`; Pi↔PC both links 5/5 echoed, verified by tcpdump on eth0/wlan0 |
| P2.4 epoll RAII | `EpollFd`: `epoll_create1(EPOLL_CLOEXEC)`, `add` / `mod` / `del` / `wait`; move-only, auto-retry `EINTR` |
| P2.4 Non-blocking I/O | `create_udp(..., nonblocking)` adds `SOCK_NONBLOCK`; level-triggered epoll echo loop drains socket until `EAGAIN` |
| P2.4 Event handling | check `events[i].data.u32` tag + `EPOLLIN`; handle `EPOLLERR` / `EPOLLHUP`, read `SO_ERROR` and disable failed link; add/del current link in send |
| P2.4 Tests | dual-link send/receive Pi↔PC passed; `udp_link_test` loopback echo 3/3; `ctest` 1/1, 426/426 checks |
| Docs | `studynote/0.Intro select_poll_epoll.md` + `.drawio` + `.svg`; `How2Test.md` dual-link UDP test steps |

## 2026-12-18

| Item | Result |
|---|---|
| TimerFd RAII | `TimerFd`: `CLOCK_MONOTONIC`, `TFD_CLOEXEC` / `TFD_NONBLOCK`, move-only; `set_relative` / `set_absolute` / `disarm` / `consume` |
| Architecture split | `include/linkmanager/` (`link_manager`, `epoll`, `timerfd`), `include/protocal/`, `include/transport/` |
| Transport abstraction | `Transport` abstract interface (`open` / `close` / `fd` / `send` / `recv`); `SocketFd` renamed `UdpTransport` and implements it |
| Protocol over UDP | Loopback test: encode → `send` → `recv` → decode for all 5 types + 1200 B max + truncated reject; 559 checks |
| LinkManager framework | `LinkSlot`, `ProbeConfig`, `LinkStatus`, `LinkState`; epoll/timer probes (`PROBE` / `PROBE_ACK`), pending queue, RTT/jitter EWMA, loss stats, send/receive outlets |

## 2026-12-19

| Item | Result |
|---|---|
| P2.5 complete | Implemented `LinkManager` lifecycle (`init` / `add_link` / `remove_link`), `run` / `poll_once`, event dispatch, `send_packet`, packet callback |
| Probe handling | `start_probe` / `stop_probe`, `probe_once`, timed probe send, `PROBE_ACK` reply/validation, modulo-2^32 sequence compare, timeout expiry, `disable_link` on `EPOLLERR/EPOLLHUP` |
| Verification | Build `-Werror` clean; `ctest` 1/1; UDP loopback probe/ack test (`sent=1 acks=1`, RTT recorded, link add/remove) passed |

## 2026-12-20

| Item | Result |
|---|---|
| PROBE_ACK protocol | `PROBE_ACK_PAYLOAD_SIZE = 4 B`: payload carries big-endian `echoed_session_id`; header `session_id` is responder's own, `type_seq` copied from PROBE |
| LinkManager probe ACK | `handle_probe_packet()` replies ACK; `handle_probe_ack()` matches pending, checks echoed session, updates RTT/jitter EWMA |
| Loss / link state | 20-sample loss sliding window; `consecutive_timeouts` thresholds: `>= 3` Degraded, `>= 5` Down; ACK resets timeout counter and returns to Active |
| Session ID | `generate_sessionid()` via `getrandom()`; fallback to `1` if syscall fails or returns 0 |
| Unit tests | PROBE_ACK expectations updated to 4 B payload; `575/575 checks passed` |

## 2026-12-21

| Item | Result |
|---|---|
| Self-check fixes | `session_id == 0` fallback; first-sample `jitter_ms = 0`; `handle_probe_ack` bounds guard; timeout state update once per round; drain loop until `EAGAIN`; probe seq increments only after successful send |
| Docs | `check.md`: pre-release checklist verification + 5 loopback self-test results |
| Verification | `-Werror` build clean; `ctest` 1/1; 5 self-tests passed (no-peer Down invariant, normal Active, outage Degraded→Down→recovery, peer restart reset, duplicate ACK isolation) |

## Next

- ~~decode_packet()~~
- ~~encode_packet()~~
- ~~UDP socket integration~~

- ~~P2.1	UDP Socket 封装	RAII、文件描述符	2–3h~~
- ~~P2.2	单链路协议收发	bind、sendto、recvfrom	1–2h~~
- ~~P2.3	多物理链路绑定	SO_BINDTODEVICE、Routing	2–4h~~

- ~~P2.4	非阻塞事件循环	epoll、O_NONBLOCK	2–3h~~
- ~~P2.5	链路探测	timerfd、RTT、EWMA	3–4h~~
- P2.6	链路状态机	超时、故障检测、重连	2–3h
- P2.7	批量 I/O 优化	recvmmsg、sendmmsg	2–3h
- P2.8	集成与故障测试	tc netem、Wireshark	2–4h

#	内容	说明
~~1	把 LinkManager 单测并入 tests/	回绕、对端重启、pending 匹配、duplicate_acks、EWMA 数值、20 条丢包窗口、状态阈值、EWMA 非法配置（已有临时测试逻辑可重建）；ctest 能自动跑~~

2	补完 P2.6 状态判定	接入 packet_loss_rate / RTT / jitter 阈值 + 恢复迟滞；修掉 netem 高丢包仍 Active 的问题
3	真机 P2.8 快速回归	Pi↔PC 双链路：正常 → 拔网线/tc netem 注入 → 状态变化 → 恢复；用 Sample 上报状态
4	文档收尾	check.md 标记已解决项 / 或合并进 Phase/p2.md，删掉两行注释掉的死字段等小遗留

