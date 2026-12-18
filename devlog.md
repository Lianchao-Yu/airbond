# Devlog

## Status

Phase: **P2 in progress** — P2.1–P2.4 done (Socket RAII, single-link UDP, dual-link SO_BINDTODEVICE, non-blocking epoll loop); 426 checks pass.
Last commit: `854b38b feat:pass dual rx/tx`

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

## Next

- ~~decode_packet()~~
- ~~encode_packet()~~
- ~~UDP socket integration~~

- ~~P2.1	UDP Socket 封装	RAII、文件描述符	2–3h~~
- ~~P2.2	单链路协议收发	bind、sendto、recvfrom	1–2h~~
- ~~P2.3	多物理链路绑定	SO_BINDTODEVICE、Routing	2–4h~~

- ~~P2.4	非阻塞事件循环	epoll、O_NONBLOCK	2–3h~~
- P2.5	链路探测	timerfd、RTT、EWMA	3–4h
- P2.6	链路状态机	超时、故障检测、重连	2–3h
- P2.7	批量 I/O 优化	recvmmsg、sendmmsg	2–3h
- P2.8	集成与故障测试	tc netem、Wireshark	2–4h