# Devlog

## Status

Phase: **P1 in progress** — protocol encode/decode implemented and building; no unit tests yet.
Last commit: `21ceb2c feat:implement protocal encode & decode`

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

## Next

- unit test
- decode_packet()
- encode_packet()
- Unit tests
- UDP socket integration
