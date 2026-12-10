#!/system/bin/sh
# n3_menu_supervisor.sh — Supervises native Settings > Analog menu trigger
# and bridges Settings > Analog > Launch Analog <-> 44-46 FPS Sparrow2 Analog FPV.
#
# Runs in background (started by /data/dji/on_boot.sh or OpenN3Display).
# Zero /vendor writes at runtime; automatically falls back to stock DJI UI on error.

ANALOG_HOME="/data/dji/analog"
RUN_DIR="/data/local/tmp/odji"
TRIGGER="$RUN_DIR/menu_trigger"
NO_MENU="$RUN_DIR/no_menu"
PIDFILE="$RUN_DIR/menu_supervisor.pid"
LOG="$RUN_DIR/menu_supervisor.log"

mkdir -p "$RUN_DIR" 2>/dev/null

# Ensure single instance
if [ -f "$PIDFILE" ]; then
    old="$(cat "$PIDFILE" 2>/dev/null)"
    if [ -n "$old" ] && [ "$old" != "$$" ] && kill -0 "$old" 2>/dev/null; then
        exit 0
    fi
fi
echo "$$" > "$PIDFILE"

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

log "Supervisor online (pid=$$ ctx=$(cat /proc/self/attr/current 2>/dev/null))"

# If started on cold boot inside start_dji_system, wait for stock boot then attach menu
ctx="$(cat /proc/self/attr/current 2>/dev/null || true)"
case "$ctx" in
    *start_dji_system*)
        sleep 10
        if [ ! -f "$NO_MENU" ] && [ -f /vendor/mod_n3_menu.so ]; then
            log "Cold-boot attaching Settings > Analog menu..."
            launch_glasses_with_menu
        fi
        ;;
esac

# Main trigger watch loop (~0% CPU)
while true; do
    if [ -f "$TRIGGER" ]; then
        line="$(cat "$TRIGGER" 2>/dev/null)"
        rm -f "$TRIGGER"
        set -- $line
        act="$1"; band="${2:-R}"; ch="${3:-5}"; freq="${4:-5806}"
        if [ "$act" = "start" ]; then
            log "Menu triggered Analog: $band$ch ($freq MHz)"
            stop_glasses_clean
            # Run start-menu synchronously (no setprop 1 inside launcher) so only this supervisor restores UI
            /system/bin/sh "$ANALOG_HOME/n3_analog_launcher.sh" start-menu "$band" "$ch" "$freq" >> "$LOG" 2>&1
            log "Analog session ended — restoring UI with Settings > Analog menu"
            sleep 0.8
            launch_glasses_with_menu
        fi
    fi
    sleep 0.4
done
