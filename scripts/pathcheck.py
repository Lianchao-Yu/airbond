#!/usr/bin/env python3
"""pathcheck.py — per-link UDP reachability probe for MultiPath P0/P7.

One socket per logical link, each pinned to its physical interface with
SO_BINDTODEVICE, so an ACK arriving on a socket proves that path works in
both directions. Must be run on both ends (listener + sender).

Link IDs follow SOP 3.2: 1 = Ethernet (eth0), 2 = Wi-Fi (wlan0), 3 = USB.

Examples
--------
On the Pi (receiver, Linux — path pinned with SO_BINDTODEVICE):
    python3 scripts/pathcheck.py --listen --port 9000

On a Linux PC (sender, real dual path):
    python3 scripts/pathcheck.py --send --port 9000 \
        --peer eth0=10.77.0.1,wlan0=10.209.191.164

On a Windows PC (sender) — paths are selected by source IP, so give each
link its own address explicitly:
    python pathcheck.py --send --port 9000 ^
        --links "1:eth0=10.77.0.2,2:wlan0=192.168.1.23" ^
        --peer eth0=10.77.0.1,wlan0=10.209.191.164

Config / route sanity only, no peer needed:
    python3 scripts/pathcheck.py --selftest --peer eth0=10.77.0.2

Output is human-readable by default, JSON with --json.
Exit code 0 only if every requested link passed.

Stdlib only; runs with system python3 or the project venv.
"""

from __future__ import annotations

import argparse
import ipaddress
import json
import select
import shutil
import socket
import struct
import subprocess
import sys
import time

MAGIC = b"MPPATH1"
T_PROBE = 0
T_ACK = 1
HDR = struct.Struct("!7sBBIQ")  # magic, link_id, type, seq, ts_ns
DEFAULT_LINKS = "1:eth0,2:wlan0"
HAS_BINDTODEVICE = hasattr(socket, "SO_BINDTODEVICE")
IS_WINDOWS = sys.platform == "win32"
NO_PIN = False  # --no-pin: always select the path by source address
VERBOSE = False

GREEN, RED, YELLOW, DIM, END = "\033[32m", "\033[31m", "\033[33m", "\033[2m", "\033[0m"


def say(tag: str, msg: str) -> None:
    colour = {"OK": GREEN, "FAIL": RED, "WARN": YELLOW, "..": DIM}.get(tag, "")
    print(f"  {colour}[{tag:>4}]{END} {msg}")


# ---------------------------------------------------------------- helpers

def run(cmd: list[str]) -> subprocess.CompletedProcess:
    try:
        return subprocess.run(cmd, capture_output=True, text=True)
    except OSError as exc:
        return subprocess.CompletedProcess(cmd, 127, "", str(exc))


def windows_addrs() -> dict[str, list[dict]]:
    """Windows: InterfaceAlias -> inet addrs, via PowerShell Get-NetIPAddress."""
    ps = shutil.which("powershell") or shutil.which("pwsh")
    if not ps:
        return {}
    script = ("Get-NetIPAddress -AddressFamily IPv4 | "
              "Select-Object InterfaceAlias,IPAddress,PrefixLength | ConvertTo-Json -Compress")
    out = run([ps, "-NoProfile", "-Command", script]).stdout
    try:
        data = json.loads(out or "[]")
    except json.JSONDecodeError:
        return {}
    if isinstance(data, dict):
        data = [data]
    result: dict[str, list[dict]] = {}
    for item in data:
        alias = item.get("InterfaceAlias") or ""
        ip = item.get("IPAddress")
        if not ip or ip.startswith("127."):
            continue
        result.setdefault(alias, []).append({"local": ip, "prefixlen": item.get("PrefixLength")})
    return result


def iface_addrs() -> dict[str, list[dict]]:
    """interface -> list of {local, prefixlen} for non-loopback IPv4."""
    if IS_WINDOWS:
        return windows_addrs()
    out = run(["ip", "-j", "addr", "show"]).stdout
    try:
        links = json.loads(out or "[]")
    except json.JSONDecodeError:
        return {}
    result: dict[str, list[dict]] = {}
    for link in links:
        name = link.get("ifname", "")
        if name == "lo":
            continue
        inet = [a for a in link.get("addr_info", []) if a.get("family") == "inet"]
        if inet:
            result[name] = [{"local": a.get("local"), "prefixlen": a.get("prefixlen")} for a in inet]
    return result


def addrs_for(addrs: dict[str, list[dict]], iface: str) -> list[dict]:
    if iface in addrs:
        return addrs[iface]
    for name, entries in addrs.items():  # Windows aliases differ in case
        if name.lower() == iface.lower():
            return entries
    return []


def parse_links(spec: str) -> list[tuple[int, str, str | None]]:
    """'1:eth0,2:wlan0=10.0.0.5' -> [(1,'eth0',None), (2,'wlan0','10.0.0.5')]."""
    links = []
    for item in spec.split(","):
        item = item.strip()
        if not item:
            continue
        link_id_s, rest = item.split(":", 1)
        iface, _, addr = rest.partition("=")
        links.append((int(link_id_s), iface.strip(), addr.strip() or None))
    return links


def parse_peer(spec: str | None) -> dict[str, str]:
    """'eth0=1.2.3.4,2=5.6.7.8' -> {'eth0': '1.2.3.4', '2': '5.6.7.8'}."""
    peer: dict[str, str] = {}
    if not spec:
        return peer
    for item in spec.split(","):
        key, _, val = item.strip().partition("=")
        if key and val:
            peer[key.strip()] = val.strip()
    return peer


def peer_for(peer: dict[str, str], link_id: int, iface: str) -> str | None:
    return peer.get(iface) or peer.get(str(link_id))


def resolve_local(links, addrs):
    """Attach a concrete local IPv4 address and prefix length to each link."""
    resolved = []
    for link_id, iface, explicit in links:
        addr, prefix = explicit, None
        if addr and "/" in addr:
            addr, _, plen = addr.partition("/")
            prefix = int(plen)
        entry = (addrs_for(addrs, iface) or [{}])[0]
        if not addr:
            addr, prefix = entry.get("local"), entry.get("prefixlen")
        elif prefix is None:
            same = [e for e in addrs_for(addrs, iface) if e.get("local") == addr]
            prefix = same[0].get("prefixlen") if same else None
        resolved.append({"id": link_id, "iface": iface, "addr": addr, "prefix": prefix})
    return resolved


def route_target(link, peer):
    """Address to test routing against: explicit peer, else a neighbour on-subnet.

    Never the link's own address: the kernel resolves that to 'dev lo' and the
    check would be meaningless.
    """
    target = peer_for(peer, link["id"], link["iface"])
    if target:
        return target
    if not link["addr"] or not link["prefix"]:
        return None
    net = ipaddress.ip_network(f"{link['addr']}/{link['prefix']}", strict=False)
    candidate = net.network_address + 1
    if str(candidate) == link["addr"]:
        candidate += 1
    if candidate in net and str(candidate) != link["addr"]:
        return str(candidate)
    return str(net.broadcast_address) if net.prefixlen < 31 else None


def attach(sock: socket.socket, iface: str, local: str | None, port: int = 0) -> None:
    """Select the egress path: pin the device where supported, else bind the source IP.

    Linux: SO_BINDTODEVICE (hard pin, works even if routes disagree).
    Windows/macOS: bind to the interface's address (the OS then routes by it).
    """
    if HAS_BINDTODEVICE and not NO_PIN:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, iface.encode())
        if port:
            sock.bind((local, port))
        return
    if not local:
        raise OSError(f"no local address for {iface}; pass --links <id>:<iface>=<ip>")
    sock.bind((local, port))


def probe_payload(link_id: int, seq: int) -> bytes:
    ts = int(time.monotonic_ns()) & 0xFFFFFFFFFFFFFFFF
    return HDR.pack(MAGIC, link_id, T_PROBE, seq, ts)


def ack_payload(link_id: int, seq: int, ts: int) -> bytes:
    return HDR.pack(MAGIC, link_id, T_ACK, seq, ts)


def parse_payload(buf: bytes):
    if len(buf) < HDR.size:
        return None
    magic, link_id, ptype, seq, ts = HDR.unpack_from(buf, 0)
    if magic != MAGIC:
        return None
    return link_id, ptype, seq, ts


def percentile(values: list[float], q: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    idx = min(len(ordered) - 1, max(0, int(round(q * (len(ordered) - 1)))))
    return ordered[idx]


# ---------------------------------------------------------------- listen

def listen(links, addrs, port: int) -> int:
    sockets: dict[int, socket.socket] = {}
    failed = 0
    for link in resolve_local(links, addrs):
        if not link["addr"]:
            say("FAIL", f"link {link['id']} {link['iface']}: no IPv4 address")
            failed += 1
            continue
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            attach(sock, link["iface"], link["addr"], port)
        except OSError as exc:
            say("FAIL", f"bind {link['addr']}:{port} on {link['iface']}: {exc}")
            sock.close()
            failed += 1
            continue
        sock.setblocking(False)
        sockets[sock.fileno()] = sock
        say("OK", f"link {link['id']} {link['iface']} listening on {link['addr']}:{port}")

    if not sockets:
        say("FAIL", "no usable listener sockets")
        return 1
    if failed:
        say("WARN", f"{failed} link(s) unavailable; still serving the rest")

    by_fd = {fd: sock for fd, sock in sockets.items()}
    counts: dict[int, int] = {}
    print(f"  {DIM}[ .. ]{END} Ctrl-C to stop")
    try:
        while True:
            ready, _, _ = select.select(list(by_fd), [], [], 1.0)
            for fd in ready:
                sock = by_fd[fd]
                try:
                    data, peer = sock.recvfrom(2048)
                except OSError:
                    continue
                parsed = parse_payload(data)
                if not parsed:
                    say("WARN", f"ignored malformed datagram from {peer[0]}:{peer[1]}")
                    continue
                link_id, ptype, seq, ts = parsed
                if ptype != T_PROBE:
                    continue
                counts[link_id] = counts.get(link_id, 0) + 1
                if VERBOSE:
                    say("OK", f"probe link {link_id} seq {seq} from {peer[0]}:{peer[1]}")
                sock.sendto(ack_payload(link_id, seq, ts), peer)
    except KeyboardInterrupt:
        print()
        for link_id in sorted(counts):
            say("OK", f"link {link_id}: {counts[link_id]} probe(s) received")
        say("OK", "listener stopped")
    finally:
        for sock in sockets.values():
            sock.close()
    return 0


# ---------------------------------------------------------------- send

def send(links, addrs, peer_spec, port: int, count: int, interval: float,
         timeout: float, require_all: bool) -> int:
    peer = parse_peer(peer_spec)
    results = []
    overall_fail = 0

    for link in resolve_local(links, addrs):
        link_id, iface, local = link["id"], link["iface"], link["addr"]
        target = peer_for(peer, link_id, iface)
        if not target:
            say("WARN", f"link {link_id} {iface}: no --peer entry, skipped (local {local})")
            results.append({"link": link_id, "iface": iface, "status": "skipped"})
            if require_all:
                overall_fail += 1
            continue

        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            attach(sock, iface, local, 0)
            sock.connect((target, port))
            bound = sock.getsockname()
        except OSError as exc:
            say("FAIL", f"link {link_id} {iface}: cannot reach {target} via {iface}: {exc}")
            results.append({"link": link_id, "iface": iface, "peer": target, "status": "unreachable"})
            sock.close()
            overall_fail += 1
            continue

        sock.setblocking(False)
        rtts: list[float] = []
        for seq in range(count):
            payload = probe_payload(link_id, seq)
            expected_ts = HDR.unpack(payload)[4]
            sent_at = time.monotonic()
            sock.send(payload)
            deadline = sent_at + timeout
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    break
                ready, _, _ = select.select([sock], [], [], remaining)
                if not ready:
                    break
                data, _ = sock.recvfrom(2048)
                parsed = parse_payload(data)
                if not parsed:
                    continue
                ack_link, ptype, ack_seq, ack_ts = parsed
                if ptype == T_ACK and ack_seq == seq and ack_link == link_id and ack_ts == expected_ts:
                    rtts.append((time.monotonic() - sent_at) * 1000.0)
                    break
            if seq + 1 < count:
                time.sleep(interval)

        loss = 100.0 * (count - len(rtts)) / count if count else 0.0
        entry = {
            "link": link_id,
            "iface": iface,
            "local": f"{bound[0]}:{bound[1]}",
            "peer": target,
            "sent": count,
            "recv": len(rtts),
            "loss_pct": round(loss, 1),
            "rtt_ms": {
                "min": round(min(rtts), 3) if rtts else None,
                "avg": round(sum(rtts) / len(rtts), 3) if rtts else None,
                "p50": round(percentile(rtts, 0.50), 3) if rtts else None,
                "p99": round(percentile(rtts, 0.99), 3) if rtts else None,
                "max": round(max(rtts), 3) if rtts else None,
            },
            "status": "pass" if rtts else "loss",
        }
        results.append(entry)
        sock.close()

        if rtts:
            say("OK", f"link {link_id} {iface}: {len(rtts)}/{count} acked "
                      f"loss {loss:.0f}% avg {entry['rtt_ms']['avg']:.2f} ms "
                      f"(src {bound[0]}:{bound[1]} -> {target}:{port})")
        else:
            say("FAIL", f"link {link_id} {iface}: no ACK from {target}:{port} "
                        f"(src {bound[0]}:{bound[1]}) — wrong peer IP? firewall? AP isolation?")
            overall_fail += 1

    if args_json:
        print(json.dumps({"mode": "send", "results": results}, indent=2))
    if overall_fail:
        print(f"\n{RED}== {overall_fail} link(s) failed =={END}")
        return 1
    print(f"\n{GREEN}== all probed links passed =={END}")
    return 0


# ---------------------------------------------------------------- selftest

def selftest(links, addrs, peer_spec, port: int) -> int:
    peer = parse_peer(peer_spec)
    failed = 0
    report = []

    print("== MultiPath path self-test (no packets sent) ==")
    for link in resolve_local(links, addrs):
        link_id, iface, local = link["id"], link["iface"], link["addr"]
        entry: dict = {"link": link_id, "iface": iface, "local": local}
        print(f"\n  link {link_id}  {iface}  {DIM}{local or 'no IPv4'}{END}")
        if not local:
            say("FAIL", "interface has no IPv4 address (link down / no DHCP lease?)")
            entry["status"] = "fail"
            failed += 1
            report.append(entry)
            continue

        target = route_target(link, peer)
        if not target:
            say("WARN", f"cannot derive a route target for {iface}; use --peer {iface}=<ip>")
            entry.update(status="skip")
            report.append(entry)
            continue

        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            attach(sock, iface, local, 0)
            sock.connect((target, port))  # UDP connect sends nothing, but selects src
            src = sock.getsockname()[0]
        except OSError as exc:
            say("FAIL", f"bind/route lookup to {target} via {iface} failed: {exc}")
            entry.update(status="fail")
            failed += 1
            sock.close()
            report.append(entry)
            continue

        if src == local:
            say("OK", f"bound to {iface}, source address resolves to {src}")
        else:
            say("FAIL", f"source address resolves to {src}, expected {local}")
            failed += 1

        if IS_WINDOWS or NO_PIN:
            say("OK", f"route check skipped (source-IP binding); OS routed {src} -> {target}")
        else:
            route = run(["ip", "route", "get", target, "oif", iface])
            line = route.stdout.strip()
            dev = line.split("dev")[1].split()[0] if "dev" in line else ""
            if dev == iface:
                say("OK", f"route to {target} egresses {iface}")
            else:
                say("FAIL", f"route to {target} does not use {iface}: {line or route.stderr.strip()}")
                failed += 1
        sock.close()

        entry.update(status="pass", peer=target)
        report.append(entry)

    # subnet separation
    nets = []
    for link in resolve_local(links, addrs):
        if link["addr"] and link["prefix"]:
            nets.append((link["iface"], ipaddress.ip_interface(f"{link['addr']}/{link['prefix']}").network))
    for i in range(len(nets)):
        for j in range(i + 1, len(nets)):
            ifa, na = nets[i]
            ifb, nb = nets[j]
            if na == nb or na.overlaps(nb):
                say("FAIL", f"subnets overlap: {ifa} {na} vs {ifb} {nb}")
                failed += 1
            else:
                say("OK", f"subnets separate: {ifa} {na} vs {ifb} {nb}")

    if args_json:
        print(json.dumps({"mode": "selftest", "results": report}, indent=2))

    print()
    if failed:
        print(f"{RED}== selftest: {failed} problem(s) =={END}")
        print(f"{DIM}   wire-level dual-path still requires the PC: --listen here, --send on the PC{END}")
        return 1
    print(f"{GREEN}== selftest passed =={END}")
    print(f"{DIM}   wire-level dual-path still requires the PC: --listen here, --send on the PC{END}")
    return 0


def main() -> int:
    global args_json
    parser = argparse.ArgumentParser(
        description="Per-link UDP reachability probe (one socket pinned per interface).",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--listen", action="store_true", help="bind one socket per link and echo probes")
    mode.add_argument("--send", action="store_true", help="send probes and measure RTT per link")
    mode.add_argument("--selftest", action="store_true", help="check addresses/routes/pinning, send nothing")
    parser.add_argument("--links", default=DEFAULT_LINKS, help=f"link map, default {DEFAULT_LINKS}")
    parser.add_argument("--peer", help="receiver addresses, e.g. eth0=10.77.0.2,wlan0=10.1.1.5")
    parser.add_argument("--port", type=int, default=9000)
    parser.add_argument("--count", type=int, default=20, help="probes per link (send mode)")
    parser.add_argument("--interval", type=float, default=0.05, help="seconds between probes")
    parser.add_argument("--timeout", type=float, default=0.5, help="per-probe wait in seconds")
    parser.add_argument("--require-all", action="store_true", help="fail if a link has no --peer")
    parser.add_argument("--no-pin", action="store_true",
                        help="select the path by source IP instead of SO_BINDTODEVICE "
                             "(automatic on Windows/macOS)")
    parser.add_argument("-v", "--verbose", action="store_true", help="print every probe received")
    parser.add_argument("--json", dest="json_out", action="store_true", help="machine-readable output")
    parsed = parser.parse_args()

    global NO_PIN, VERBOSE
    NO_PIN = parsed.no_pin or not HAS_BINDTODEVICE
    VERBOSE = parsed.verbose

    args_json = parsed.json_out
    links = parse_links(parsed.links)
    addrs = iface_addrs()

    if parsed.listen:
        return listen(links, addrs, parsed.port)
    if parsed.send:
        return send(links, addrs, parsed.peer, parsed.port, parsed.count,
                    parsed.interval, parsed.timeout, parsed.require_all)
    return selftest(links, addrs, parsed.peer, parsed.port)


if __name__ == "__main__":
    sys.exit(main())
