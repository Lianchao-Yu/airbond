# Devlog

## Status

Phase: **P3 core complete; P4 in progress** — P3 ControlEngine/DedupWindow/link selection and P4 TrafficRouter + TX FEC + integration tests are in place; 9890 checks pass.
Last commit: `5f53204 feat(P4): implement TrafficRouter and integration tests`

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

## 2026-12-22

| Item | Result |
|---|---|
| P2.6 state quality | Loss-rate/RTT/jitter thresholds + `kMinLossSamples(10)` + recovery hysteresis; `Down -> Degraded -> Active` verified |
| LinkManager tests | `tests/unit1.cpp` section 8 (11 cases incl. EWMA/threshold config validation, ACK rejections, peer restart, loss window, state thresholds, RTT/jitter) → 1214/1214 checks, ctest 1/1, ASan/UBSan clean |
| Local netem | lo `loss:25%` → Degraded, `loss:50%` → Down; temporary 30% loss recovers to Active ~2.5 s after clearing |
| Pi ↔ WSL dual-link | eth0 96/96 (1.25–1.33 ms), wlan0 96/96 (10.25–14.45 ms), both Active 0% loss |
| P2.8 failover | Active disconnect PC Wi-Fi ~10s: eth0 stayed Active 188/188 loss 0%; wlan0 Degraded → Down → after reconnect Degraded → Active once loss/jitter thresholds met |
| Tooling/Docs | `link_manager_demo` roles prober/responder + `--links` multi-link; `How2Test.md`, `Phase/p2.md` updated |

## 2026-12-23

| Item | Result |
|---|---|
| P3 Control Engine | `DedupWindow`: 64-entry sliding window with 32-bit wrap comparison, duplicate/old rejection, O(1) `accept()`/`reset()` |
| ControlEngine | `on_recv_ctrl()` validates CTRL session/length/payload, syncs `peer_session_id`, resets dedup on peer restart, delivers via `on_deliver_`; `send_ctrl()` fans out non-Down links and increments `ctrl_seq_` once per send |
| Handler ownership switch | `ControlEngine` constructor gains `auto_register_handler = true`; integration with `TrafficRouter` constructs it with `false` so `TrafficRouter` owns the single `LinkManager` handler |
| Link selection | `LinkStateInfo` / `SelectedLinks` / `LinkSnapShot`; `select_non_down_links()` accepts snapshot or `LinkManager` and returns Active/Degraded links |
| P3 Tests | sections 9–11: DedupWindow wrap/offset/reference model, ControlEngine receive/dedup/session restart, send_ctrl fan-out/state filter/failure/validation/end-to-end; 9686/9686 checks passed, `-Werror` clean, ctest 1/1 |
| Docs | `DedupWindow` algorithm documented in English; `Phase/p3.md` added |

## 2026-12-24

| Item | Result |
|---|---|
| P4 framework | `include/traffic/tx_fec.hpp`, `tx_fec.cpp`, `video_queue.hpp`, `video_queue.cpp`, `TrafficRouter.hpp`, `TrafficRouter.cpp` |
| FEC TX | 4+1 XOR group assembly with 5 ms default timeout; validates payload length/group size; tracks group metadata (`base_seq`, `packet_count`, `xor_len`, `parity_len`, `xor_data`); outputs `FEC_Pkt` on group completion |
| VideoQueue | Fixed 64-slot ring queue; constructor clamps active capacity to `[1, 64]`, initialises head/tail/count to 0; push/pop/reset/reset state ownership fixed |
| TrafficRouter | Thin glue owning `LinkManager` handler; refs `lm_`/`ctrl_`/`fec_`; RX `route_rx(PacketView)` dispatches CTRL to `ControlEngine`, VIDEO/FEC reserved; TX `route_ctrl_tx` fan-outs to non-Down links, `route_video_tx` round-robins video, feeds FEC TX, sends parity avoiding last video link with single-link fallback |
| TxResult | `TrafficRouter::TxResult { kFailed, kOk, kVideoOkFecFailed }` distinguishes VIDEO sent + FEC failure from VIDEO failure |
| Protocol constant | `MAX_FEC_GROUP_SIZE = 4` added to `include/protocal/protocal.hpp`, restoring full rebuild |
| P4 Tests | section 12: CTRL RX dispatch, dual-link FEC avoidance, single-link FEC fallback, empty link guard, VIDEO OK / FEC failed result, reset state; total 9890/9890 checks passed, ctest 1/1, `-Werror` clean |
| Docs | `Phase/p4.md` added |

## 2026-12-25

| Item | Result |
|---|---|
| 5-minute real UDP test | WSL2 loopback `127.0.0.1:19001/19002` with real `UdpTransport` + `TrafficRouter`; 300 s, 11996 VIDEO packets sent/ok, 2999 FEC packets, 0 failures |
| Capture | tcpdump on `lo` captured 20997 UDP packets (11996 VIDEO, 2999 FEC, 6002 PROBE), 0 kernel drops; responder received identical counts |
| Protocol audit | 119960 per-packet field/length checks, 0 errors: big-endian `session_id`, `payload_length` 8/15, `link_id`↔port mapping, FEC `base_seq`, `packet_count=4`, `length_xor`, XOR parity data |
| FEC avoidance | 2999/2999 full groups sent FEC on a port different from the group's last VIDEO packet |
| VIDEO scheduling finding | Within each 4-packet group VIDEO alternates ports; across FEC group boundaries 2998 adjacent VIDEO transitions reused the same port because FEC `pick_link()` also advances `wrr_cursor_`. Port totals still balanced: 5998/5998 |
| Test caveat | FEC default group timeout is 5 ms; a single VIDEO every 100 ms resets the partial group every time. The 5-minute run used 4-packet bursts per 100 ms within the timeout to produce FEC groups |

## Next

- P4 remaining: RX FEC reordering/XOR recovery (32 active groups, 25 ms/16-packet limits), WRR/dynamic weights, pacing, bounded send queue, real video integration and standalone FEC/VideoQueue tests
- P4 cleanup decision: FEC `pick_link()` currently shares `wrr_cursor_` with VIDEO scheduling, causing cross-group VIDEO port repeats (2998 inter-group transitions in the 5-minute run)
- P3 remaining: control priority queue/send budget and weak-network comparison experiments; `fallback_all_down_` is stored but not yet used by `send_ctrl()`
- P5: CLI + Unix Domain Socket status snapshot, `sendmmsg`/`recvmmsg` (including deferred P2.7), performance optimization
- P6/P7: Buildroot firmware deployment, system/long-run tests, README/deployment docs and Release

TODO:
1. Upgrade the traffic router(p4), adding a weight-based transmission in each links.
