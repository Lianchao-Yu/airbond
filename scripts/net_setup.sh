#!/usr/bin/env bash
# net_setup.sh — MultiPath P0 bench configuration (Raspberry Pi 5)
#
# Topology assumed by SOP 2.1:
#   eth0  -> PC, static 10.77.0.1/24, NO default gateway
#   wlan0 -> LAN Wi-Fi, DHCP (management path, never touched by this script)
#
# Usage:
#   sudo ./scripts/net_setup.sh check     # inspect only, no changes (default)
#   sudo ./scripts/net_setup.sh up        # apply static eth0 config via NetworkManager
#   sudo ./scripts/net_setup.sh reset     # revert eth0 to DHCP
#   sudo ./scripts/net_setup.sh tune      # disable EEE / Wi-Fi power save (persistent)
#
# Overridable env: ETH_IF ETH_ADDR ETH_PREFIX WIFI_IF CON_NAME FORCE=1
#
# Safety: refuses to reconfigure the interface that carries the default route
# (that is how you lose your SSH session) unless FORCE=1.

set -euo pipefail

ETH_IF=${ETH_IF:-eth0}
ETH_ADDR=${ETH_ADDR:-10.77.0.1}
ETH_PREFIX=${ETH_PREFIX:-24}
WIFI_IF=${WIFI_IF:-wlan0}
CON_NAME=${CON_NAME:-multipath-eth}
FORCE=${FORCE:-0}

c_ok=$'\033[32m'; c_bad=$'\033[31m'; c_warn=$'\033[33m'; c_dim=$'\033[2m'; c_end=$'\033[0m'
ok()   { printf '  %s[ OK ]%s %s\n'   "$c_ok"   "$c_end" "$*"; }
bad()  { printf '  %s[FAIL]%s %s\n'   "$c_bad"  "$c_end" "$*"; FAILED=$((FAILED+1)); }
warn() { printf '  %s[WARN]%s %s\n'   "$c_warn" "$c_end" "$*"; }
info() { printf '  %s[ .. ]%s %s\n'   "$c_dim"  "$c_end" "$*"; }
FAILED=0

die() { printf '%sERROR:%s %s\n' "$c_bad" "$c_end" "$*" >&2; exit 1; }

need_root() { [ "$(id -u)" -eq 0 ] || die "must run as root (use sudo)"; }

default_if() { ip route show default 2>/dev/null | awk '/^default/ {for(i=1;i<=NF;i++) if($i=="dev"){print $(i+1); exit}}'; }

ipv4_of() { ip -4 -br addr show dev "$1" 2>/dev/null | awk '{print $3}' | head -1; }

guard_target() {
  local iface=$1 d; d=$(default_if)
  if [ "$iface" = "$d" ] && [ "$FORCE" != "1" ]; then
    die "$iface carries the default route — reconfiguring it can kill SSH. Re-run with FORCE=1 if you really mean it."
  fi
}

show_state() {
  echo
  info "interfaces"
  ip -br addr show | sed 's/^/         /'
  info "routes"
  ip route show | sed 's/^/         /'
  info "NetworkManager"
  nmcli -t device status 2>/dev/null | sed 's/^/         /' || warn "nmcli unavailable"
}

check() {
  echo "== MultiPath P0 check =="
  local eth_addr wifi_addr d
  eth_addr=$(ipv4_of "$ETH_IF") || true
  wifi_addr=$(ipv4_of "$WIFI_IF") || true
  d=$(default_if)

  show_state

  echo
  if [ -n "$eth_addr" ]; then ok "$ETH_IF has IPv4 $eth_addr"; else bad "$ETH_IF has no IPv4 address"; fi
  case "$eth_addr" in
    "$ETH_ADDR"/*) ok "$ETH_IF address matches expected $ETH_ADDR/$ETH_PREFIX" ;;
    "") : ;;
    *) warn "$ETH_IF is $eth_addr, expected $ETH_ADDR/$ETH_PREFIX" ;;
  esac

  if [ "$d" = "$ETH_IF" ]; then
    bad "$ETH_IF carries the default route — SOP 2.1 requires no gateway on the bench link"
  else
    ok "default route is on ${d:-<none>}, not $ETH_IF"
  fi

  if [ -n "$wifi_addr" ]; then ok "$WIFI_IF has IPv4 $wifi_addr"; else bad "$WIFI_IF has no IPv4 address (Wi-Fi not connected?)"; fi

  if [ -n "$eth_addr" ] && [ -n "$wifi_addr" ]; then
    if python3 - "$eth_addr" "$wifi_addr" <<'PY'
import ipaddress, sys
a = ipaddress.ip_interface(sys.argv[1]).network
b = ipaddress.ip_interface(sys.argv[2]).network
sys.exit(0 if a != b and not a.overlaps(b) else 1)
PY
    then ok "bench subnet $eth_addr and Wi-Fi subnet $wifi_addr do not overlap"
    else bad "subnets overlap — traffic cannot be routed per link"; fi
  fi

  if ip link show "$ETH_IF" | grep -q 'state UP'; then ok "$ETH_IF link is UP"; else bad "$ETH_IF link is DOWN (cable?)"; fi

  echo
  info "next: per-path probe from the PC side"
  info "  on Pi : python3 scripts/pathcheck.py --listen --port 9000"
  info "  on PC : python3 scripts/pathcheck.py --send --port 9000 --peer eth0=<PC-ETH-IP>,wlan0=<PC-WIFI-IP>"

  echo
  if [ "$FAILED" -eq 0 ]; then
    printf '%s== check passed ==%s\n' "$c_ok" "$c_end"
  else
    printf '%s== %d check(s) failed ==%s\n' "$c_bad" "$FAILED" "$c_end"; return 1
  fi
}

up() {
  need_root
  guard_target "$ETH_IF"
  command -v nmcli >/dev/null || die "nmcli (NetworkManager) is required for persistent config"
  echo "== applying static $ETH_IF = $ETH_ADDR/$ETH_PREFIX (never-default) =="
  if nmcli -t connection show | cut -d: -f1 | grep -qx "$CON_NAME"; then
    info "updating existing connection '$CON_NAME'"
    nmcli connection modify "$CON_NAME" \
      connection.interface-name "$ETH_IF" \
      ipv4.method manual \
      ipv4.addresses "$ETH_ADDR/$ETH_PREFIX" \
      ipv4.never-default yes \
      ipv4.gateway "" \
      ipv4.dns "" \
      ipv6.method disabled
  else
    info "creating connection '$CON_NAME'"
    nmcli connection add type ethernet ifname "$ETH_IF" con-name "$CON_NAME" \
      ipv4.method manual \
      ipv4.addresses "$ETH_ADDR/$ETH_PREFIX" \
      ipv4.never-default yes \
      ipv6.method disabled
  fi
  nmcli connection up "$CON_NAME"
  check
}

reset() {
  need_root
  guard_target "$ETH_IF"
  if nmcli -t connection show | cut -d: -f1 | grep -qx "$CON_NAME"; then
    info "reverting '$CON_NAME' to DHCP"
    nmcli connection modify "$CON_NAME" ipv4.method auto ipv4.never-default no ipv6.method auto
    nmcli connection up "$CON_NAME"
  else
    warn "connection '$CON_NAME' does not exist; nothing to revert"
  fi
  check || true
}

# Bench stability: EEE on the wired link and Wi-Fi power save both cause silent
# loss on idle links (observed: ~50% ping loss on eth0, SSH sessions resetting).
tune() {
  need_root
  local src disp=/etc/NetworkManager/dispatcher.d/99-multipath-power
  src="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/99-multipath-power"
  [ -f "$src" ] || die "dispatcher script not found: $src"

  install -m 755 "$src" "$disp"
  ok "installed $disp (applies on every link-up)"

  if [ -d "/sys/class/net/$ETH_IF" ]; then
    if command -v ethtool >/dev/null; then
      ethtool --set-eee "$ETH_IF" eee off 2>/dev/null \
        && ok "EEE disabled now on $ETH_IF" \
        || warn "$ETH_IF does not expose EEE control"
    else
      warn "ethtool not installed; skipped EEE"
    fi
  fi

  if [ -d "/sys/class/net/$WIFI_IF" ] && command -v iw >/dev/null; then
    iw dev "$WIFI_IF" set power_save off 2>/dev/null \
      && ok "Wi-Fi power save disabled now on $WIFI_IF" \
      || warn "could not disable power save on $WIFI_IF"
  fi

  echo
  info "verify"
  ethtool --show-eee "$ETH_IF" 2>/dev/null | head -2 | sed 's/^/         /' || true
  iw dev "$WIFI_IF" get power_save 2>/dev/null | sed 's/^/         /' || true
}

case "${1:-check}" in
  check) check ;;
  up)    up ;;
  reset) reset ;;
  tune)  tune ;;
  -h|--help|help)
    sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//' ;;
  *) die "unknown command '$1' (use check|up|reset|help)" ;;
esac
