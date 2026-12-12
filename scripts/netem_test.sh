#!/usr/bin/env bash
# netem_test.sh — deterministic weak-network injection for MultiPath P7
#
# Usage:
#   sudo ./scripts/netem_test.sh show [iface]
#   sudo ./scripts/netem_test.sh apply <iface> <preset> [--duration SEC] [--force]
#   sudo ./scripts/netem_test.sh clear <iface>
#   sudo ./scripts/netem_test.sh run   <iface> <preset> <seconds> -- <command...>
#
# Presets:
#   clean           no impairment (clears the qdisc)
#   loss:5%         random loss with 25% correlation (loss:0%..loss:100%)
#   delay:50ms      one-way delay (delay:10ms..delay:200ms)
#   jitter:50ms:20ms  delay + jitter
#   burst:20%       burst loss model
#   reorder:10%     duplicate/reorder
#   combo           loss 10% + delay 50ms + jitter 10ms (typical "weak link")
#   bw:5mbit        bandwidth cap with 20 ms queue
#
# `run` is the safe form: it applies the impairment, runs your command, and always
# clears the qdisc on exit (trap). `apply --duration` schedules a detached clear.
#
# Safety: refuses to touch the interface that carries the default route unless
# --force / FORCE=1, because that is where your SSH lives.

set -euo pipefail

c_ok=$'\033[32m'; c_bad=$'\033[31m'; c_warn=$'\033[33m'; c_dim=$'\033[2m'; c_end=$'\033[0m'
ok()   { printf '  %s[ OK ]%s %s\n' "$c_ok"   "$c_end" "$*"; }
bad()  { printf '  %s[FAIL]%s %s\n' "$c_bad"  "$c_end" "$*"; }
warn() { printf '  %s[WARN]%s %s\n' "$c_warn" "$c_end" "$*"; }
info() { printf '  %s[ .. ]%s %s\n' "$c_dim"  "$c_end" "$*"; }
die()  { printf '%sERROR:%s %s\n' "$c_bad" "$c_end" "$*" >&2; exit 1; }

FORCE=${FORCE:-0}

default_if() { ip route show default 2>/dev/null | awk '/^default/ {for(i=1;i<=NF;i++) if($i=="dev"){print $(i+1); exit}}'; }

need_root() { [ "$(id -u)" -eq 0 ] || die "must run as root (use sudo)"; }

guard_iface() {
  local iface=$1 d; d=$(default_if)
  [ -d "/sys/class/net/$iface" ] || die "no such interface: $iface"
  if [ "$iface" = "$d" ] && [ "$FORCE" != "1" ]; then
    die "$iface carries the default route (SSH). Use --force/FORCE=1 only if you have local console access."
  fi
}

# Map a preset to a `tc netem` argument string.
netem_args() {
  local p=$1
  case "$p" in
    clean)            echo "" ;;
    loss:*)           echo "loss ${p#loss:} 25%" ;;
    delay:*)          echo "delay ${p#delay:}" ;;
    jitter:*)         echo "delay ${p#jitter:}" | sed 's/:/ /' ;;
    burst:*)          echo "loss ${p#burst:} 100%" ;;
    reorder:*)        echo "reorder ${p#reorder:} 50%" ;;
    combo)            echo "loss 10% 25% delay 50ms 10ms" ;;
    bw:*)             echo "rate ${p#bw:}" ;;
    *)                die "unknown preset '$p' (see header)" ;;
  esac
}

qdisc_of() { tc qdisc show dev "$1" | awk 'NR==1 {print $2, $3, $4}'; }

clear_iface() {
  local iface=$1
  if tc qdisc show dev "$iface" | grep -q '^qdisc netem'; then
    tc qdisc del dev "$iface" root 2>/dev/null || true
    ok "cleared netem on $iface"
  else
    info "no netem qdisc on $iface (nothing to clear)"
  fi
}

apply_iface() {
  local iface=$1 preset=$2 args
  guard_iface "$iface"
  args=$(netem_args "$preset")
  clear_iface "$iface" >/dev/null 2>&1 || true
  if [ -z "$args" ]; then
    ok "$iface left clean"
    return 0
  fi
  info "iface=$iface preset=$preset -> netem $args"
  # shellcheck disable=SC2086
  tc qdisc add dev "$iface" root netem $args
  ok "applied: $(qdisc_of "$iface")"
}

show_iface() {
  local iface=${1:-}
  if [ -n "$iface" ]; then
    tc -s qdisc show dev "$iface"
  else
    for i in /sys/class/net/*; do
      i=$(basename "$i"); [ "$i" = "lo" ] && continue
      printf '%-8s %s\n' "$i" "$(qdisc_of "$i")"
    done
  fi
}

cmd_apply() {
  need_root
  local iface=$1 preset=$2 duration=0
  shift 2
  while [ $# -gt 0 ]; do
    case "$1" in
      --duration) duration=${2:?--duration needs seconds}; shift 2 ;;
      --force) FORCE=1; shift ;;
      *) die "unexpected argument '$1'" ;;
    esac
  done
  apply_iface "$iface" "$preset"
  if [ "$duration" -gt 0 ] 2>/dev/null; then
    info "auto-clear in ${duration}s (detached)"
    setsid bash -c "sleep $duration; tc qdisc del dev $iface root 2>/dev/null" >/dev/null 2>&1 < /dev/null &
    ok "auto-clear armed"
  else
    warn "no --duration: remember to run '$0 clear $iface'"
  fi
}

cmd_run() {
  need_root
  local iface=$1 preset=$2 seconds=$3
  shift 3
  [ "${1:-}" = "--" ] && shift
  [ $# -gt 0 ] || die "run needs '-- <command>'"
  apply_iface "$iface" "$preset"
  trap 'clear_iface "$iface" >/dev/null 2>&1 || true' EXIT INT TERM
  local start=$SECONDS
  info "running under impairment for up to ${seconds}s: $*"
  timeout "$seconds" "$@" || warn "command exited with $?"
  trap - EXIT INT TERM
  clear_iface "$iface"
}

case "${1:-}" in
  show)   shift; show_iface "${1:-}" ;;
  apply)  shift; [ $# -ge 2 ] || die "apply needs <iface> <preset>"; cmd_apply "$@" ;;
  clear)  shift; need_root; [ $# -ge 1 ] || die "clear needs <iface>"; clear_iface "$1" ;;
  run)    shift; [ $# -ge 3 ] || die "run needs <iface> <preset> <seconds> -- cmd"; cmd_run "$@" ;;
  -h|--help|help|"")
    sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//' ;;
  *) die "unknown command '$1' (use show|apply|clear|run|help)" ;;
esac
