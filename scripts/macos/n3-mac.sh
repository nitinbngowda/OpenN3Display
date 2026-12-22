#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# n3-mac.sh — macOS helper for the OpenN3Display 5.8 GHz Analog receiver.
#
# Wraps the macOS-specific glue documented in docs/SETUP-macOS.md:
#   * enabling session root ADB from macOS (needs sudo once, for the USB claim),
#   * the mandatory DC-tracker (`no_dcfit`) fix for a start after a power-on,
#   * thin start/stop/tune/scan/status wrappers that talk to the on-goggles
#     launcher over adb (no pip install required for the day-to-day commands).
#
# Backup / Persistent Root / Settings-menu install use the openn3display CLI
# (see docs/SETUP-macOS.md §4); this script does not reimplement them.
#
# Nothing here is DJI code, and no root exploit is embedded: the ADB-enable step
# shells out to OpenDJI's tool (set N3_OPENDJI). Analog is receive-only.
set -euo pipefail

# ---- config (override via environment) --------------------------------------
: "${N3_OPENDJI:=$HOME/OpenDJI}"                 # clone of github.com/LAP87/OpenDJI
: "${N3_PY:=python3}"                            # Python 3.10+ with pyusb
: "${N3_ANALOG_HOME:=/data/dji/analog}"          # on-goggles bundle dir
: "${DYLD_FALLBACK_LIBRARY_PATH:=/opt/homebrew/lib}"; export DYLD_FALLBACK_LIBRARY_PATH
LAUNCHER="$N3_ANALOG_HOME/n3_analog_launcher.sh"
ODJI=/data/local/tmp/odji
RCE="$N3_OPENDJI/tools/duml/exp_blackbox_rce.py"

die() { echo "error: $*" >&2; exit 1; }
have_adb() { adb devices 2>/dev/null | grep -q '	device$'; }
# A USB re-enumeration (UI stop / dji_services DUML call) leaves adb stuck
# "offline"; `get-state` never clears it, but `reconnect offline` does.
recover_adb() {
  have_adb && return 0
  local i=0
  while [ $i -lt 6 ]; do
    adb reconnect offline >/dev/null 2>&1; sleep 1; have_adb && return 0
    adb reconnect         >/dev/null 2>&1; sleep 1; have_adb && return 0
    i=$((i + 1))
  done
  adb kill-server >/dev/null 2>&1; adb start-server >/dev/null 2>&1; sleep 2
  have_adb
}
need_adb() { have_adb || recover_adb || die "no adb device — run '$0 enable-adb' first"; }

# Frequency tables (MHz), matching openn3display.analog.FPV_BANDS.
freq() {
  local band ch; band=$(echo "$1" | tr a-z A-Z); ch=$2
  case "$band" in
    R) set -- 5658 5695 5732 5769 5806 5843 5880 5917 ;;
    F) set -- 5740 5760 5780 5800 5820 5840 5860 5880 ;;
    A) set -- 5865 5845 5825 5805 5785 5765 5745 5725 ;;
    B) set -- 5733 5752 5771 5790 5809 5828 5847 5866 ;;
    E) set -- 5705 5685 5665 5645 5885 5905 5925 5945 ;;
    *) die "unknown band '$band' (R/F/A/B/E)" ;;
  esac
  [ "$ch" -ge 1 ] && [ "$ch" -le 8 ] || die "channel must be 1..8"
  eval "echo \${$ch}"
}

# ---- commands ---------------------------------------------------------------
cmd_enable_adb() {
  [ -f "$RCE" ] || die "OpenDJI not found at $N3_OPENDJI (set N3_OPENDJI; clone LAP87/OpenDJI)"
  echo ">> Enabling session root ADB via OpenDJI dji_blackbox entry (sudo claims the USB interface)..."
  sudo DYLD_FALLBACK_LIBRARY_PATH="$DYLD_FALLBACK_LIBRARY_PATH" "$N3_PY" "$RCE" \
    --cmd "foo;setprop service.adb.root 1;(sleep 1;setprop sys.usb.config none;sleep 1;setprop sys.usb.config rndis,mass_storage,bulk,acm,adb)&" \
    --send --yes
  echo ">> Waiting for re-enumeration..."; sleep 6
  adb kill-server 2>/dev/null || true; adb start-server 2>/dev/null || true
  adb devices -l; adb shell id | head -1
}

# The one non-obvious fix: disable the DC tracker, or a start after a power-on
# fails to stream (ANALOG_RESEARCH.md §33.7). Wiped on reboot; recreated here.
cmd_fix_dcfit() { need_adb; adb shell "mkdir -p $ODJI && : > $ODJI/no_dcfit && echo 'no_dcfit set (DC tracker off)'"; }

cmd_start() {
  need_adb; cmd_fix_dcfit
  local band=${1:-R} ch=${2:-1} f; f=$(freq "$band" "$ch")
  echo ">> Starting analog on ${band}${ch} (${f} MHz)..."
  adb shell "sh $LAUNCHER start $(echo "$band" | tr a-z A-Z) $ch $f 0" 2>&1 | tail -3
}
cmd_stop()   { need_adb; adb shell "sh $LAUNCHER stop"   2>&1 | tail -2; }
cmd_tune()   { need_adb; local b=${1:?band} c=${2:?ch}; adb shell "sh $LAUNCHER tune $(echo "$b"|tr a-z A-Z) $c $(freq "$b" "$c")"; }
cmd_scan()   { need_adb; adb shell "sh $LAUNCHER scan"; }
cmd_status() { need_adb; adb shell "sh $LAUNCHER status"; }
cmd_reconnect() { recover_adb && echo "adb: device online" || die "adb still offline — power-cycle the goggles"; }

cmd_doctor() {
  echo "adb:    $(command -v adb || echo MISSING)"
  echo "python: $($N3_PY --version 2>&1)"
  echo "libusb: $(ls "$DYLD_FALLBACK_LIBRARY_PATH"/libusb-1.0*.dylib 2>/dev/null | head -1 || echo MISSING)"
  echo "OpenDJI:$([ -f "$RCE" ] && echo " $RCE" || echo ' MISSING (set N3_OPENDJI)')"
  if have_adb; then
    echo "device: $(adb shell getprop ro.product.device 2>/dev/null | tr -d '\r') / build $(adb shell getprop ro.build.version.incremental 2>/dev/null | tr -d '\r')"
    echo "adb id: $(adb shell id 2>/dev/null | tr -d '\r' | head -1)"
  else
    echo "device: (no adb — run '$0 enable-adb')"
  fi
}

usage() {
  cat <<EOF
n3-mac.sh — macOS helper for OpenN3Display analog RX (fw 01.00.0900 only)

  $0 doctor                 check toolchain + device
  $0 enable-adb             turn on session root ADB (needs sudo once)
  $0 fix-dcfit              create the no_dcfit marker (DC tracker off)
  $0 start [BAND CH]        start analog (default R 1); ensures no_dcfit first
  $0 tune  BAND CH          retune a running session
  $0 scan                   sweep Raceband R1-R8
  $0 stop                   stop analog, restore the stock O4 UI
  $0 status                 live receiver status
  $0 reconnect              clear a stuck adb "offline" after a re-enumeration

Backup / Persistent Root / Settings-menu install: use the CLI, e.g.
  openn3display backup-vendor --backup-dir ~/n3-backup
  openn3display analog-update
See docs/SETUP-macOS.md. Env: N3_OPENDJI, N3_PY, DYLD_FALLBACK_LIBRARY_PATH.
EOF
}

case "${1:-}" in
  doctor)       shift; cmd_doctor "$@" ;;
  enable-adb)   shift; cmd_enable_adb "$@" ;;
  fix-dcfit)    shift; cmd_fix_dcfit "$@" ;;
  start)        shift; cmd_start "$@" ;;
  stop)         shift; cmd_stop "$@" ;;
  tune)         shift; cmd_tune "$@" ;;
  scan)         shift; cmd_scan "$@" ;;
  status)       shift; cmd_status "$@" ;;
  reconnect)    shift; cmd_reconnect "$@" ;;
  ""|-h|--help|help) usage ;;
  *) usage; exit 1 ;;
esac
