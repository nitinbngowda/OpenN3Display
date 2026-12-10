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

launch_glasses_with_menu() {
    if [ -f "$NO_MENU" ] || [ ! -f /vendor/mod_n3_menu.so ]; then
        setprop dji.glasses_service 1
        return
    fi
    setprop dji.glasses_service 0
    i=0
    while [ "$i" -lt 25 ]; do
        [ "$(getprop init.svc.dji_glasses 2>/dev/null)" = "stopped" ] && break
        sleep 0.2
        i=$((i + 1))
    done
    ctx="$(cat /proc/self/attr/current 2>/dev/null || true)"
    case "$ctx" in
        *start_dji_system*|*dji_services*)
            pkill -9 -x dji_glasses 2>/dev/null || killall -9 dji_glasses 2>/dev/null || true
            sleep 0.5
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
            # Stop custom dji_glasses cleanly (n3_analog_launcher.sh handles Sparrow2 + display + restore)
            pkill -9 -x dji_glasses 2>/dev/null
            setprop dji.glasses_service 0
            sleep 1.0
            /system/bin/sh "$ANALOG_HOME/n3_analog_launcher.sh" start "$band" "$ch" "$freq" 0 >> "$LOG" 2>&1
            # Wait while n3_analog_disp is active (user exits by holding Back 1.2s)
            sleep 2
            while pgrep -x n3_analog_disp >/dev/null 2>&1; do
                sleep 0.5
            done
            log "Analog session ended — restoring UI with Settings > Analog menu"
            sleep 1.5
            launch_glasses_with_menu
        fi
    fi
    sleep 0.4
done
