#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# n3_menu_supervisor.sh — Supervises native Settings > Analog menu trigger
# and bridges Settings > Analog > Launch Analog <-> Sparrow2 Analog FPV.
#
# Two-context SELinux-clean architecture (zero extra /vendor files):
#   1. `n3_menu_supervisor.sh helper` runs in u:r:dji_services:s0 and ONLY stops/starts
#      `LD_PRELOAD=/vendor/mod_n3_menu.so /system/bin/dji_glasses -g -f` on request.
#   2. `n3_menu_supervisor.sh` (default) runs in u:r:su:s0, watches `menu_trigger`,
#      runs the launcher with a guarded UI when available, and asks the
#      helper to restart the menu only when the UI is no longer bound.

COMMON_HOME="/data/dji/common"
ANALOG_HOME="/data/dji/analog"
DIGITAL_HOME="/data/dji/digital"
RUN_DIR="/data/local/tmp/odji"
DIGITAL_RUN_DIR="$RUN_DIR/digital"
TRIGGER="$RUN_DIR/menu_trigger"
CMD_STOP="$RUN_DIR/glasses_stop"
CMD_START="$RUN_DIR/glasses_start"
NO_MENU="$RUN_DIR/no_menu"
LOG="$RUN_DIR/menu_supervisor.log"
LAUNCH_LOCK="$RUN_DIR/glasses_launch.lock"
# "<boot_id>:<pid>" from a menu start until the UI is back: `stop` from the PC waits for it.
MENU_SESSION="$RUN_DIR/menu_session"
HELPER_LOCK="$RUN_DIR/menu_helper.lock"

mkdir -p "$RUN_DIR" 2>/dev/null

# Epoch seconds with milliseconds in TS. EPOCHREALTIME is a shell builtin (no
# fork); without it the stamp has whole seconds.
now_ts() {
    TS="${EPOCHREALTIME:-}"
    if [ -n "$TS" ]; then TS="${TS%???}"; else TS="$(date +%s 2>/dev/null)"; fi
}

log() {
    now_ts
    echo "[menu-sup] $TS $1" >> "$LOG" 2>/dev/null
}

# dji_glasses must have been bound for GLASSES_SETTLE_SEC before it is stopped
# again: stopping it while it is still bringing up its services and the
# Sparrow2 link was not measured as safe (audit P0-8). GLASSES_UP holds
# "<boot_id> <date +%s>" from the last time the UI was seen to bind.
# /proc/uptime is denied on N3 (see gfsk_pause), so this uses the wall clock;
# a stamp that is missing, unreadable or in the future counts as "just bound"
# and gets the full wait rather than none.
# The stamp is only as old as the first script that looked: on a cold boot the UI
# was up 17 s before that, and the whole settle ran again (2026-12-14, kernel
# log). dji_glasses creates its own uinput devices, so the /dev/input node of
# omc_keys (the last one it adds) dates the instance that is running now.
GLASSES_UP="$RUN_DIR/glasses_bound_at"
GLASSES_SETTLE_SEC=15
now_s() {
    date +%s 2>/dev/null
}
# Seconds since boot: start time (ticks of 10 ms, field 22) of a process forked
# now. Unlike the system-wide uptime file, every context can read its own entry.
boot_age_s() {
    set -- $(cat /proc/self/stat 2>/dev/null)
    [ $# -ge 22 ] || return 0
    shift 21
    case "$1" in ''|*[!0-9]*) return 0 ;; esac
    echo $(($1 / 100))
}
# Epoch second at which the first dji_glasses of this boot had its input devices,
# for a node dated before the boot: N3 sets its clock from the gfsk RTC 0.5-1 s
# after omc_keys is made (6 of 6 kernel logs, 2026-12-13..15), so every cold boot
# looks like that. init's own start time is monotonic; the devices followed it
# after 2.8 s, GLASSES_BRINGUP_SEC leaves some room. Early boot only: later the UI
# may be another instance. The nanoseconds are cut as text (32-bit arithmetic).
GLASSES_BRINGUP_SEC=4
first_glasses_start_s() {
    [ "$2" -lt 60 ] || return 0
    bt="$(getprop ro.boottime.dji_glasses 2>/dev/null)"
    bt="${bt%?????????}"
    case "$bt" in ''|*[!0-9]*) return 0 ;; esac
    up_at=$((bt + 1 + GLASSES_BRINGUP_SEC))
    [ "$up_at" -le "$2" ] && echo $(($1 - $2 + up_at))
    return 0
}
# Epoch second at which the running dji_glasses finished adding its input
# devices, or empty if that cannot be told (UI not bound, sysfs unreadable, or a
# time outside this boot that first_glasses_start_s cannot place). The device
# nodes vanish with the process, so a node that exists while 0x1c00 is bound
# belongs to the live instance; bound without omc_keys means it is still
# starting, which counts as now. Sysfs mtimes are not used: they are set on first
# lookup, not at creation.
glasses_start_s() {
    [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = 1 ] || return 0
    newest=""; seen_any=0; seen_omc=0
    for d in /sys/class/input/event*; do
        nm=""
        read nm 2>/dev/null < "$d/device/name" || continue
        seen_any=1
        case "$nm" in
            omc_keys) seen_omc=1 ;;
            ext_key|ext_touch) ;;
            *) continue ;;
        esac
        mt="$(stat -c %Y "/dev/input/${d##*/}" 2>/dev/null)"
        case "$mt" in ''|*[!0-9]*) return 0 ;; esac
        [ -n "$newest" ] && [ "$newest" -ge "$mt" ] || newest="$mt"
    done
    [ "$seen_any" = 1 ] || return 0
    if [ "$seen_omc" = 0 ]; then
        now_s
        return 0
    fi
    now="$(now_s)"
    up_for="$(boot_age_s)"
    case "$now$up_for" in ''|*[!0-9]*) return 0 ;; esac
    [ -n "$up_for" ] || return 0
    if [ "$newest" -lt $((now - up_for)) ]; then
        first_glasses_start_s "$now" "$up_for"
    elif [ "$now" -ge "$newest" ]; then
        echo "$newest"
    fi
    return 0
}
note_glasses_bound() {
    up="$(glasses_start_s)"
    echo "$(cat /proc/sys/kernel/random/boot_id 2>/dev/null) ${up:-$(now_s)}" > "$GLASSES_UP.tmp" 2>/dev/null &&
        mv -f "$GLASSES_UP.tmp" "$GLASSES_UP" 2>/dev/null
}
# Seconds since the UI came up, or empty if unknown: from its input device when
# that can be read, else from the stamp of this boot.
glasses_bound_age() {
    up="$(glasses_start_s)"
    if [ -n "$up" ]; then
        echo $(($(now_s) - up))
        return 0
    fi
    gb=""; gt=""
    read gb gt 2>/dev/null < "$GLASSES_UP"
    [ -n "$gb" ] && [ "$gb" = "$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)" ] || return 0
    now="$(now_s)"
    case "$now$gt" in ''|*[!0-9]*) return 0 ;; esac
    [ "$now" -ge "$gt" ] && echo $((now - gt))
}
wait_glasses_settled() {
    [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = 0 ] && return 0
    age="$(glasses_bound_age)"
    if [ -z "$age" ]; then
        note_glasses_bound
        age=0
    fi
    if [ "$age" -lt "$GLASSES_SETTLE_SEC" ]; then
        log "dji_glasses bound ${age}s ago; settling $((GLASSES_SETTLE_SEC - age))s before stopping it"
        sleep $((GLASSES_SETTLE_SEC - age))
    fi
    return 0
}

stop_glasses_clean() {
    wait_glasses_settled
    # Always setprop 0 FIRST so init never races to respawn a second dji_glasses
    setprop dji.glasses_service 0
    i=0
    while [ "$i" -lt 25 ]; do
        [ "$(getprop init.svc.dji_glasses 2>/dev/null)" = "stopped" ] && break
        sleep 0.2
        i=$((i + 1))
    done
    # Graceful SIGTERM first so VOP/display pipeline shuts down cleanly
    pkill -x dji_glasses 2>/dev/null || killall dji_glasses 2>/dev/null || true
    i=0
    while [ "$i" -lt 15 ]; do
        [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = "0" ] && return 0
        sleep 0.2
        i=$((i + 1))
    done
    # Escalate to SIGKILL only if still alive after 3s
    pkill -9 -x dji_glasses 2>/dev/null || killall -9 dji_glasses 2>/dev/null || true
    sleep 0.5
}

launch_glasses_with_menu() {
    if [ -f "$NO_MENU" ] || [ ! -f /vendor/mod_n3_menu.so ]; then
        setprop dji.glasses_service 1
        return
    fi
    stop_glasses_clean
    ctx="$(cat /proc/self/attr/current 2>/dev/null || true)"
    case "$ctx" in
        *start_dji_system*|*dji_services*)
            LD_PRELOAD=/vendor/mod_n3_menu.so /system/bin/dji_glasses -g -f >/data/dji/glasses_menu.log 2>&1 &
            ;;
        *)
            if [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = "0" ]; then
                setprop dji.glasses_service 1
            fi
            ;;
    esac
}

# Create FILE holding "<boot_id> <stamp>" exactly once (O_EXCL via noclobber).
# A command sent through the USB helper can execute twice; without this,
# two dji_glasses were started within 1 ms on 2026-12-13.
claim_once() {
    (set -C; echo "$2" > "$1") 2>/dev/null
}

# A launcher `stop` has the radio. It asks this loop to stop and start the UI, so a Start
# pressed meanwhile waits here, not in the launcher. An old lock is a stop that died.
stop_running() {
    [ -e "$RUN_DIR/start.lock/stop" ] || return 1
    [ $(( $(date +%s) - $(stat -c %Y "$RUN_DIR/start.lock" 2>/dev/null || echo 0) )) -lt 90 ]
}

# Sparrow2 must not be reset under a live dji_glasses, whoever asked for the UI.
wait_radio_reset() {
    i=0
    while [ "$i" -lt 200 ] && [ -d "$RUN_DIR/rf-switch.lock" ] &&
          [ "$(cat "$RUN_DIR/rf-switch.lock/boot_id" 2>/dev/null)" = "$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)" ]; do
        [ "$i" != 0 ] || log "Radio reset in progress; dji_glasses waits for it"
        sleep 0.2
        i=$((i + 1))
    done
    return 0
}

launch_glasses_with_menu_once() {
    boot="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
    now="$(date +%s 2>/dev/null || echo 0)"
    if ! claim_once "$LAUNCH_LOCK" "$boot $now"; then
        read lb lt < "$LAUNCH_LOCK" 2>/dev/null
        if [ "$lb" = "$boot" ] && [ "$((now - ${lt:-0}))" -lt 20 ] 2>/dev/null; then
            log "dji_glasses launch already in progress; skipping duplicate request"
            return 0
        fi
        rm -f "$LAUNCH_LOCK"
        claim_once "$LAUNCH_LOCK" "$boot $now" || return 0
    fi
    wait_radio_reset
    launch_glasses_with_menu
    i=0
    while [ "$i" -lt 50 ] && [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" != 1 ]; do
        sleep 0.2
        i=$((i + 1))
    done
    [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" != 1 ] || note_glasses_bound
    rm -f "$LAUNCH_LOCK"
}

pid_is_menu_sup() {
    p="$1"
    [ -n "$p" ] && [ "$p" != "$$" ] && kill -0 "$p" 2>/dev/null || return 1
    if [ -r "/proc/$p/cmdline" ]; then
        tr '\0' ' ' < "/proc/$p/cmdline" 2>/dev/null | grep -q 'n3_menu_supervisor' && return 0
        return 1
    fi
    return 0
}

# ---- Role 1: dji_services helper (owns ONLY dji_glasses stop/start) ----
if [ "$1" = "helper" ]; then
    PIDFILE="$RUN_DIR/menu_helper.pid"
    boot="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
    if ! claim_once "$HELPER_LOCK" "$boot $$"; then
        read hb hp < "$HELPER_LOCK" 2>/dev/null
        if [ "$hb" = "$boot" ] && pid_is_menu_sup "$hp"; then
            exit 0
        fi
        rm -f "$HELPER_LOCK"
        claim_once "$HELPER_LOCK" "$boot $$" || exit 0
    fi
    sleep 0.2
    read hb hp < "$HELPER_LOCK" 2>/dev/null
    [ "$hp" = "$$" ] || exit 0
    echo "$$" > "$PIDFILE"
    log "Glasses helper online (pid=$$ ctx=$(cat /proc/self/attr/current 2>/dev/null))"
    while true; do
        # The installer removes the pid file to retire helpers it cannot signal.
        if [ "$(cat "$PIDFILE" 2>/dev/null)" != "$$" ]; then
            log "Helper $$ replaced; exiting"
            read hb hp < "$HELPER_LOCK" 2>/dev/null
            [ "$hp" != "$$" ] || rm -f "$HELPER_LOCK"
            exit 0
        fi
        if [ -f "$CMD_STOP" ]; then
            rm -f "$CMD_STOP"
            log "Helper: stopping dji_glasses cleanly..."
            stop_glasses_clean
        elif [ -f "$CMD_START" ]; then
            rm -f "$CMD_START"
            log "Helper: launching dji_glasses with Settings > Analog menu..."
            launch_glasses_with_menu_once
        fi
        sleep 0.25
    done
    exit 0
fi

# ---- Role 2: main supervisor (runs in su, owns Analog launch) ----
PIDFILE="$RUN_DIR/menu_supervisor.pid"
if [ -f "$PIDFILE" ]; then
    old="$(cat "$PIDFILE" 2>/dev/null)"
    if pid_is_menu_sup "$old"; then
        exit 0
    fi
fi
echo "$$" > "$PIDFILE"

log "Supervisor online (pid=$$ ctx=$(cat /proc/self/attr/current 2>/dev/null))"
# Drop service markers, leases and acks left by a session that ended in a reboot.
if [ -f "$ANALOG_HOME/n3_analog_launcher.sh" ]; then
    /system/bin/sh "$ANALOG_HOME/n3_analog_launcher.sh" cleanup-stale >> "$LOG" 2>&1
fi

# DJI's charge-only boot (charger plugged in while off) never starts the UI or
# its services, so there is nothing to attach a menu to.
charge_only_boot() {
    case "$(getprop ro.bootmode 2>/dev/null)" in
        [Cc][Hh][Aa][Rr][Gg][Ee][Rr]*) return 0 ;;
    esac
    return 1
}

# Wait up to 10 s for the stock UI to bind, so the stop below never lands while
# init is still starting it. It is normally up long before we run.
wait_stock_ui() {
    i=0
    while [ "$i" -lt 50 ]; do
        [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = 0 ] || return 0
        sleep 0.2
        i=$((i + 1))
    done
    log "Stock UI not bound after 10 s; attaching the menu anyway"
    return 0
}

# Cold boot (start_dji_system): attach the menu as soon as the stock UI has been
# up for GLASSES_SETTLE_SEC. The settle in stop_glasses_clean is the only fixed
# wait; it used to run after another 4 s sleep and from a late start point.
ctx="$(cat /proc/self/attr/current 2>/dev/null || true)"
case "$ctx" in
    *start_dji_system*)
        if charge_only_boot; then
            log "Charge-only boot: not attaching the Analog menu"
            [ "$(cat "$PIDFILE" 2>/dev/null)" != "$$" ] || rm -f "$PIDFILE"
            exit 0
        fi
        if [ ! -f "$NO_MENU" ] && [ -f /vendor/mod_n3_menu.so ]; then
            wait_stock_ui
            log "Cold-boot attaching Settings > Analog menu (UI up $(glasses_bound_age)s)..."
            launch_glasses_with_menu_once
            # The first replacement of init's stock dji_glasses can finish
            # rendering with the preload mapped but without the menu tree
            # hook taking effect (seen after a cold boot on N3 2026-12-20).
            # Let that instance settle and replace it once; the second launch
            # follows the same path as a normal menu restart and appends the
            # native Settings item reliably.
            log "Refreshing the first cold-boot menu instance..."
            launch_glasses_with_menu_once
            log "Cold-boot menu attach done"
        fi
        ;;
esac

# Main trigger watch loop (~0% CPU)
SUP_BOOT_ID="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
while true; do
    # Stamp a UI this boot has not seen bind yet (cold boot, init respawn), so the
    # first Analog start after it settles from a known time.
    sb=""
    read sb _ < "$GLASSES_UP" 2>/dev/null
    if [ "$sb" != "$SUP_BOOT_ID" ] && [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = 1 ]; then
        note_glasses_bound
    fi
    # A newer supervisor (or the installer) owns the pid file: retire, because
    # su cannot signal a start_dji_system supervisor (hidepid=2).
    if [ "$(cat "$PIDFILE" 2>/dev/null)" != "$$" ]; then
        log "Supervisor $$ replaced; exiting"
        exit 0
    fi
    # When running in start_dji_system (cold boot, no separate helper), handle glasses_stop/start directly!
    if [ ! -f "$RUN_DIR/menu_helper.pid" ]; then
        if [ -f "$CMD_STOP" ]; then
            rm -f "$CMD_STOP"
            log "Cold-boot supervisor: stopping dji_glasses cleanly..."
            stop_glasses_clean
        elif [ -f "$CMD_START" ]; then
            rm -f "$CMD_START"
            log "Cold-boot supervisor: launching dji_glasses with Settings > Analog menu..."
            launch_glasses_with_menu_once
        fi
    fi
    if [ -f "$TRIGGER" ] && ! stop_running; then
        line="$(cat "$TRIGGER" 2>/dev/null)"
        rm -f "$TRIGGER"
        set -- $line
        act="$1"; band="${2:-R}"; ch="${3:-5}"; freq="${4:-5806}"
        if [ "$act" = "start" ] || [ "$act" = "synth" ]; then
            if [ ! -f "$ANALOG_HOME/n3_analog_launcher.sh" ]; then
                log "Analog is not installed; ignoring the Analog trigger"
                rm -f "$MENU_SESSION"
                continue
            fi
            if [ "$act" = "start" ]; then
                log "Menu triggered Analog: $band$ch ($freq MHz)"
            else
                log "Menu triggered Test Color Bars (${band:-6}s)"
            fi
            echo "$SUP_BOOT_ID:$$" > "$MENU_SESSION"
            # The launcher owns both guarded and legacy UI entry.
            if [ "$act" = "start" ]; then
                /system/bin/sh "$ANALOG_HOME/n3_analog_launcher.sh" start-menu "$band" "$ch" "$freq" >> "$LOG" 2>&1
                rc=$?
            else
                /system/bin/sh "$ANALOG_HOME/n3_analog_launcher.sh" synth-menu "${band:-6}" >> "$LOG" 2>&1
                rc=$?
            fi
            if [ "$rc" = 3 ]; then
                log "Another Analog start or session is running; leaving the radio and the UI to it"
                rm -f "$MENU_SESSION"
                continue
            fi
            if [ -f "$RUN_DIR/gfsk.saved" ] || [ -f "$RUN_DIR/media_server.saved" ] ||
               [ -f "$RUN_DIR/sys_perf_log.saved" ] || [ -f "$RUN_DIR/analog-on" ]; then
                /system/bin/sh "$ANALOG_HOME/n3_analog_launcher.sh" recover --no-ui >> "$LOG" 2>&1
            fi
            if [ "$(grep -c 0x1c00 /proc/net/unix)" = 1 ] && [ ! -e "$RUN_DIR/analog-ack" ]; then
                log "Analog session ended with UI still bound"
                rm -f "$MENU_SESSION"
                continue
            fi
            rm -f "$CMD_STOP" "$CMD_START"
            sleep 0.6
            if [ -f "$RUN_DIR/menu_helper.pid" ]; then
                echo 1 > "$CMD_START"
                # Verify helper actually restored 0x1c00 within 5s; fall back to stock UI if helper died
                i=0
                while [ "$i" -lt 25 ]; do
                    [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" != "0" ] && break
                    sleep 0.2
                    i=$((i + 1))
                done
                if [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = "0" ]; then
                    log "Warning: menu helper did not restore 0x1c00 in 5s — falling back to stock UI"
                    rm -f "$RUN_DIR/menu_helper.pid" "$CMD_START"
                    setprop dji.glasses_service 1
                fi
            else
                launch_glasses_with_menu_once
            fi
            rm -f "$MENU_SESSION"
        fi
        if [ "$act" = "openipc" ]; then
            op_ch="${2:-161}"
            case "$op_ch" in ''|*[!0-9]*) op_ch=161 ;; esac
            if [ ! -f "$DIGITAL_HOME/n3_openipc_launcher.sh" ]; then
                log "Digital is not installed; ignoring the Digital trigger"
                rm -f "$MENU_SESSION"
                continue
            fi
            log "Menu triggered External OpenIPC (WiFi channel $op_ch)"
            echo "$SUP_BOOT_ID:$$" > "$MENU_SESSION"
            mkdir -p "$DIGITAL_RUN_DIR" 2>/dev/null
            rm -f "$DIGITAL_RUN_DIR/openipc_stop"
            # Keep dji_glasses and dji_media_server alive for the whole session.
            # n3_openipc_launcher takes the shared GRAP0/5D guard lease; the
            # guard hides the stock UI and the receiver composites its menu into
            # VIDEO0. Releasing the lease restores the original DJI screen
            # without restarting the UI or hitting the media-server binder stall.
            /system/bin/sh "$DIGITAL_HOME/n3_openipc_launcher.sh" start-menu "$op_ch" >> "$LOG" 2>&1
            rc=$?
            if [ "$rc" != "0" ]; then
                log "External OpenIPC launcher ended with code $rc"
            fi
            rm -f "$DIGITAL_RUN_DIR/openipc_stop"
            rm -f "$MENU_SESSION"
        fi
    fi
    sleep 0.4
done
