#!/system/bin/sh
# n3_menu_supervisor.sh — Supervises native Settings > Analog menu trigger
# and bridges Settings > Analog > Launch Analog <-> 44-46 FPS Sparrow2 Analog FPV.
#
# Two-context SELinux-clean architecture (zero extra /vendor files):
#   1. `n3_menu_supervisor.sh helper` runs in u:r:dji_services:s0 and ONLY stops/starts
#      `LD_PRELOAD=/vendor/mod_n3_menu.so /system/bin/dji_glasses -g -f` on request.
#   2. `n3_menu_supervisor.sh` (default) runs in u:r:su:s0, watches `menu_trigger`,
#      signals the helper to stop dji_glasses, runs 44-46 FPS Sparrow2 Analog FPV in su,
#      and signals the helper to restore dji_glasses with Settings > Analog when you exit.

ANALOG_HOME="/data/dji/analog"
RUN_DIR="/data/local/tmp/odji"
TRIGGER="$RUN_DIR/menu_trigger"
CMD_STOP="$RUN_DIR/glasses_stop"
CMD_START="$RUN_DIR/glasses_start"
NO_MENU="$RUN_DIR/no_menu"
LOG="$RUN_DIR/menu_supervisor.log"

mkdir -p "$RUN_DIR" 2>/dev/null

log() {
    echo "[menu-sup] $1" >> "$LOG" 2>/dev/null
}

stop_glasses_clean() {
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
    if [ -f "$PIDFILE" ]; then
        old="$(cat "$PIDFILE" 2>/dev/null)"
        if pid_is_menu_sup "$old"; then
            exit 0
        fi
    fi
    echo "$$" > "$PIDFILE"
    log "Glasses helper online (pid=$$ ctx=$(cat /proc/self/attr/current 2>/dev/null))"
    while true; do
        if [ -f "$CMD_STOP" ]; then
            rm -f "$CMD_STOP"
            log "Helper: stopping dji_glasses cleanly..."
            stop_glasses_clean
        elif [ -f "$CMD_START" ]; then
            rm -f "$CMD_START"
            log "Helper: launching dji_glasses with Settings > Analog menu..."
            launch_glasses_with_menu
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

# If started on cold boot inside start_dji_system, wait for stock UI to settle then attach menu
ctx="$(cat /proc/self/attr/current 2>/dev/null || true)"
case "$ctx" in
    *start_dji_system*)
        sleep 4
        if [ ! -f "$NO_MENU" ] && [ -f /vendor/mod_n3_menu.so ]; then
            log "Cold-boot attaching Settings > Analog menu..."
            launch_glasses_with_menu
        fi
        ;;
esac

# Main trigger watch loop (~0% CPU)
while true; do
    # When running in start_dji_system (cold boot, no separate helper), handle glasses_stop/start directly!
    if [ ! -f "$RUN_DIR/menu_helper.pid" ]; then
        if [ -f "$CMD_STOP" ]; then
            rm -f "$CMD_STOP"
            log "Cold-boot supervisor: stopping dji_glasses cleanly..."
            stop_glasses_clean
        elif [ -f "$CMD_START" ]; then
            rm -f "$CMD_START"
            log "Cold-boot supervisor: launching dji_glasses with Settings > Analog menu..."
            launch_glasses_with_menu
        fi
    fi
    if [ -f "$TRIGGER" ]; then
        line="$(cat "$TRIGGER" 2>/dev/null)"
        rm -f "$TRIGGER"
        set -- $line
        act="$1"; band="${2:-R}"; ch="${3:-5}"; freq="${4:-5806}"
        if [ "$act" = "start" ] || [ "$act" = "synth" ]; then
            if [ "$act" = "start" ]; then
                log "Menu triggered Analog: $band$ch ($freq MHz)"
            else
                log "Menu triggered Test Color Bars (${band:-6}s)"
            fi
            # Ask dji_services helper to stop dji_glasses cleanly (or stop directly if running in start_dji_system)
            setprop dji.glasses_service 0
            if [ -f "$RUN_DIR/menu_helper.pid" ]; then
                echo 1 > "$CMD_STOP"
            else
                stop_glasses_clean
            fi
            i=0
            while [ "$i" -lt 25 ]; do
                [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = "0" ] && break
                sleep 0.2
                i=$((i + 1))
            done
            if [ "$act" = "start" ]; then
                /system/bin/sh "$ANALOG_HOME/n3_analog_launcher.sh" start-menu "$band" "$ch" "$freq" >> "$LOG" 2>&1
            else
                /system/bin/sh "$ANALOG_HOME/n3_analog_launcher.sh" synth-menu "${band:-6}" >> "$LOG" 2>&1
            fi
            log "Analog session ended — running canonical recovery & restoring UI with Settings > Analog menu"
            /system/bin/sh "$ANALOG_HOME/n3_analog_launcher.sh" recover --no-ui >> "$LOG" 2>&1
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
                launch_glasses_with_menu
            fi
        fi
    fi
    sleep 0.4
done
