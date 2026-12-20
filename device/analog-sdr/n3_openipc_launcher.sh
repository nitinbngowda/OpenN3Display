#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# n3_openipc_launcher.sh — Run the external-RTL8812AU OpenIPC viewer on N3.
#
# The WFB-ng receiver decrypts the 5.8 GHz H.265 stream and forwards
# Annex-B access units to n3_openipc_rx on loopback TCP 5572. WFB writes link
# telemetry beside the receiver and accepts live channel commands.
#
# From the N3 menu (start-menu) dji_glasses stays alive. The menu guard hides
# its GRAP0 layer and forwards the 5D joystick to n3_openipc_rx, which draws the
# same menu/HUD into VIDEO0's decoded NV12 frames. Leaving OpenIPC only
# releases the guard, so the DJI menu returns without stopping media_server or
# restarting the UI.

DIGITAL_HOME="/data/dji/digital"
RUN_DIR="/data/local/tmp/odji/digital"
RX_PID="$RUN_DIR/openipc_rx.pid"
WFB_PID="$RUN_DIR/openipc_wfb.pid"
STOP_FILE="$RUN_DIR/openipc_stop"
SESSION="$RUN_DIR/openipc-on"
GUARD_LEASE="/data/local/tmp/odji/analog-on"
GUARD_ACK="/data/local/tmp/odji/analog-ack"
CMD_FILE="$RUN_DIR/openipc.cmd"
STATUS_FILE="$RUN_DIR/openipc.wfb.status"
PORT=5572
RX_CHILD=""
WFB_CHILD=""
GUARD_TOKEN=""

CUR_CTX="$(cat /proc/self/attr/current 2>/dev/null || true)"
case "$CUR_CTX" in
    *":su:"*)
        RX_BIN="$DIGITAL_HOME/n3_openipc_rx"
        WFB_BIN="$DIGITAL_HOME/n3_wifilink_display"
        SODIUM="$DIGITAL_HOME/odji_libsodium.so"
        ;;
    *)
        RX_BIN="/vendor/odji_n3_openipc_rx"
        WFB_BIN="/vendor/odji_n3_wifilink_display"
        SODIUM="/vendor/odji_libsodium.so"
        ;;
esac
[ -x "$RX_BIN" ] || RX_BIN="$DIGITAL_HOME/n3_openipc_rx"
[ -x "$WFB_BIN" ] || WFB_BIN="$DIGITAL_HOME/n3_wifilink_display"
[ -f "$SODIUM" ] || SODIUM="$DIGITAL_HOME/odji_libsodium.so"
KEY="$DIGITAL_HOME/openipc_gs.key"

pid_alive() {
    p="$(cat "$1" 2>/dev/null)"
    [ -n "$p" ] || return 1
    if kill -0 "$p" 2>/dev/null; then return 0; fi
    why="$(kill -0 "$p" 2>&1)"
    case "$why" in *denied*|*permitted*) return 0 ;; esac
    return 1
}

guard_eligible() {
    [ "${N3_NO_GUARD:-0}" != 1 ] || return 1
    [ ! -e "$RUN_DIR/no_guard" ] || return 1
    [ -f /vendor/mod_n3_menu.so ] && [ ! -f "$RUN_DIR/no_menu" ] || return 1
    [ "$(getprop ro.product.device 2>/dev/null)" = e3t_zv300 ] || return 1
    [ "$(getprop dji.prop.external_version 2>/dev/null)" = 01.00.09.00 ] || return 1
    [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = 1 ] || return 1
}

guard_enter_menu() {
    guard_eligible || return 1
    if [ -f "$GUARD_LEASE" ] && [ -f "$GUARD_ACK" ] && cmp -s "$GUARD_LEASE" "$GUARD_ACK"; then
        boot_now="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
        lease_owner="$(cat "$GUARD_LEASE" 2>/dev/null)"
        now_s="$(date +%s 2>/dev/null || echo 0)"
        mt_s="$(stat -c %Y "$GUARD_LEASE" 2>/dev/null || echo 0)"
        if [ "${lease_owner%%:*}" = "$boot_now" ] && [ $((now_s - mt_s)) -lt 10 ]; then
            return 1
        fi
    fi
    GUARD_TOKEN="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null):$$"
    [ -n "$GUARD_TOKEN" ] || return 1
    rm -f "$GUARD_ACK"
    printf '%s\n' "$GUARD_TOKEN" > "$GUARD_LEASE.tmp" || return 1
    mv -f "$GUARD_LEASE.tmp" "$GUARD_LEASE" || return 1
    i=0
    while [ "$i" -lt 40 ]; do
        if [ -f "$GUARD_ACK" ] && cmp -s "$GUARD_LEASE" "$GUARD_ACK"; then
            echo "OpenIPC: GRAP0 and 5D input guard acknowledged"
            return 0
        fi
        sleep 0.1
        i=$((i + 1))
    done
    rm -f "$GUARD_LEASE"
    GUARD_TOKEN=""
    return 1
}

guard_leave_menu() {
    [ -n "$GUARD_TOKEN" ] || return 0
    if [ -f "$GUARD_LEASE" ] && [ "$(cat "$GUARD_LEASE" 2>/dev/null)" = "$GUARD_TOKEN" ]; then
        rm -f "$GUARD_LEASE"
    fi
    i=0
    while [ "$i" -lt 40 ] && [ "$(cat "$GUARD_ACK" 2>/dev/null)" = "$GUARD_TOKEN" ]; do
        sleep 0.1
        i=$((i + 1))
    done
    GUARD_TOKEN=""
}

stop_children() {
    if [ -n "$WFB_CHILD" ]; then
        printf 'stop\n' > "$CMD_FILE.tmp" 2>/dev/null && mv -f "$CMD_FILE.tmp" "$CMD_FILE" 2>/dev/null
        kill "$WFB_CHILD" 2>/dev/null || true
    fi
    if [ -n "$RX_CHILD" ]; then
        : > "$STOP_FILE" 2>/dev/null || true
        kill "$RX_CHILD" 2>/dev/null || true
    fi
    i=0
    while [ "$i" -lt 20 ]; do
        [ -z "$WFB_CHILD" ] || ! kill -0 "$WFB_CHILD" 2>/dev/null || { sleep 0.1; i=$((i + 1)); continue; }
        [ -z "$RX_CHILD" ] || ! kill -0 "$RX_CHILD" 2>/dev/null || { sleep 0.1; i=$((i + 1)); continue; }
        break
    done
    [ -z "$WFB_CHILD" ] || ! kill -0 "$WFB_CHILD" 2>/dev/null || kill -9 "$WFB_CHILD" 2>/dev/null || true
    [ -z "$RX_CHILD" ] || ! kill -0 "$RX_CHILD" 2>/dev/null || kill -9 "$RX_CHILD" 2>/dev/null || true
    [ -z "$WFB_CHILD" ] || wait "$WFB_CHILD" 2>/dev/null || true
    [ -z "$RX_CHILD" ] || wait "$RX_CHILD" 2>/dev/null || true
    WFB_CHILD=""
    RX_CHILD=""
}

cleanup() {
    trap - EXIT INT TERM HUP
    stop_children
    rm -f "$RX_PID" "$WFB_PID" "$STOP_FILE" "$CMD_FILE" "$CMD_FILE.tmp" "$STATUS_FILE" "$SESSION"
    guard_leave_menu
}

cmd="$1"
shift 2>/dev/null || true

case "$cmd" in
    start-menu|start)
        CH="${1:-161}"
        case "$CH" in ''|*[!0-9]*) echo "ERROR: invalid OpenIPC WiFi channel"; exit 1 ;; esac
        [ "$CH" -ge 1 ] && [ "$CH" -le 196 ] || { echo "ERROR: OpenIPC WiFi channel out of range"; exit 1; }
        [ -x "$RX_BIN" ] || { echo "ERROR: OpenIPC VIDEO0 receiver missing: $RX_BIN"; exit 1; }
        [ -x "$WFB_BIN" ] || { echo "ERROR: OpenIPC WFB receiver missing: $WFB_BIN"; exit 1; }
        [ -f "$SODIUM" ] || { echo "ERROR: libsodium missing: $SODIUM"; exit 1; }
        [ -f "$KEY" ] || { echo "ERROR: OpenIPC default key missing: $KEY"; exit 1; }
        if pid_alive "$RX_PID" || pid_alive "$WFB_PID"; then
            echo "ERROR: an OpenIPC receiver is already running"
            exit 3
        fi
        mkdir -p "$RUN_DIR" 2>/dev/null
        rm -f "$STOP_FILE" "$CMD_FILE" "$CMD_FILE.tmp" "$STATUS_FILE" \
              "$RX_PID" "$WFB_PID"

        trap cleanup EXIT
        trap 'exit 130' INT TERM HUP
        GUARD_TOKEN="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null):$$"
        if [ "$cmd" = "start-menu" ]; then
            guard_enter_menu || {
                echo "ERROR: the N3 menu guard is not available; leaving DJI UI untouched"
                exit 1
            }
        elif guard_eligible; then
            guard_enter_menu || true
        fi

        printf '%s\n' "$GUARD_TOKEN" > "$SESSION"
        "$RX_BIN" --codec h265 --width 1920 --height 1080 --nframes 8 --max-queued 3 \
            --reconnect-grace-ms 3000 --exit-back-hold --openipc-menu \
            --stop-file "$STOP_FILE" --no-restore-ui \
            >"$RUN_DIR/openipc_rx.log" 2>&1 </dev/null &
        RX_CHILD=$!
        echo "$RX_CHILD" > "$RX_PID"

        listening=0
        i=0
        while [ "$i" -lt 50 ]; do
            if ! kill -0 "$RX_CHILD" 2>/dev/null; then break; fi
            if grep -q "listening on 0.0.0.0:$PORT" "$RUN_DIR/openipc_rx.log" 2>/dev/null; then
                listening=1
                break
            fi
            sleep 0.1
            i=$((i + 1))
        done
        if [ "$listening" != "1" ]; then
            echo "ERROR: OpenIPC VIDEO0 receiver did not listen on port $PORT"
            tail -n 12 "$RUN_DIR/openipc_rx.log" 2>/dev/null
            exit 1
        fi

        LD_PRELOAD="$SODIUM" "$WFB_BIN" 900 0 "$CH" "$KEY" "$PORT" - \
            --control "$CMD_FILE" --status "$STATUS_FILE" \
            >"$RUN_DIR/openipc_wfb.log" 2>&1 </dev/null &
        WFB_CHILD=$!
        echo "$WFB_CHILD" > "$WFB_PID"
        sleep 1
        if ! kill -0 "$WFB_CHILD" 2>/dev/null; then
            echo "ERROR: OpenIPC WFB receiver exited during startup"
            tail -n 12 "$RUN_DIR/openipc_wfb.log" 2>/dev/null
            exit 1
        fi
        echo "OPENIPC_STARTED channel=$CH port=$PORT"

        while kill -0 "$RX_CHILD" 2>/dev/null; do
            if ! kill -0 "$WFB_CHILD" 2>/dev/null; then
                wait "$WFB_CHILD" 2>/dev/null
                echo "ERROR: OpenIPC WFB receiver exited unexpectedly"
                tail -n 12 "$RUN_DIR/openipc_wfb.log" 2>/dev/null
                : > "$STOP_FILE"
                exit 1
            fi
            sleep 0.5
        done
        wait "$RX_CHILD" 2>/dev/null
        RX_CHILD=""
        echo "OPENIPC_SESSION_ENDED"
        ;;
    stop)
        mkdir -p "$RUN_DIR" 2>/dev/null
        printf 'stop\n' > "$CMD_FILE.tmp" 2>/dev/null && mv -f "$CMD_FILE.tmp" "$CMD_FILE" 2>/dev/null
        : > "$STOP_FILE"
        if pid_alive "$RX_PID"; then
            p="$(cat "$RX_PID" 2>/dev/null)"
            kill "$p" 2>/dev/null || true
        fi
        if pid_alive "$WFB_PID"; then
            p="$(cat "$WFB_PID" 2>/dev/null)"
            kill "$p" 2>/dev/null || true
        fi
        i=0
        while [ "$i" -lt 50 ] && [ -e "$SESSION" ]; do
            sleep 0.2
            i=$((i + 1))
        done
        if [ -e "$SESSION" ]; then
            echo "WARN: OpenIPC stop requested; the session will exit on its own"
        else
            echo "OPENIPC_STOPPED"
        fi
        ;;
    status)
        pid_alive "$RX_PID" && rx=YES || rx=NO
        pid_alive "$WFB_PID" && wfb=YES || wfb=NO
        echo "openipc_rx=$rx"
        echo "openipc_wfb=$wfb"
        [ ! -f "$GUARD_LEASE" ] || echo "guard_lease=$(cat "$GUARD_LEASE" 2>/dev/null)"
        [ ! -f "$STATUS_FILE" ] || head -n 6 "$STATUS_FILE"
        [ ! -f "$RUN_DIR/openipc_rx.log" ] || tail -n 3 "$RUN_DIR/openipc_rx.log"
        [ ! -f "$RUN_DIR/openipc_wfb.log" ] || tail -n 3 "$RUN_DIR/openipc_wfb.log"
        ;;
    *)
        echo "Usage: $0 <start-menu|start|stop|status> [channel]" >&2
        exit 1
        ;;
esac
