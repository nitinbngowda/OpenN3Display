#!/system/bin/sh
# n3_analog_launcher.sh — Standalone Zero-/vendor-Write Analog FPV Launcher for DJI Goggles N3 (01.00.0900)
#
# Installed to /data/dji/analog/ (survives reboots, zero /vendor writes).
# Uses volatile RAM-only Sparrow2 AP hook + 2-word N3 L1C2 Mute-Lock + direct /dev/dji_display.
#
# Usage:
#   n3_analog_launcher.sh start [BAND] [CH] [FREQ_MHZ] [DURATION_SEC]
#   n3_analog_launcher.sh stop
#   n3_analog_launcher.sh tune <BAND> <CH> <FREQ_MHZ>
#   n3_analog_launcher.sh synth [DURATION_SEC]
#   n3_analog_launcher.sh scan
#   n3_analog_launcher.sh status

ANALOG_HOME="/data/dji/analog"
RUN_DIR="/data/local/tmp/odji"
mkdir -p "$RUN_DIR" 2>/dev/null

# Ensure runtime copies exist in /data/local/tmp/odji (expected by s2_sdr_daemon & s2_rf_switch.sh)
sync_runtime() {
    if [ -d "$ANALOG_HOME" ]; then
        for f in s2_ap_hook.bin s2_sdr_daemon n3_analog_disp s2_rf_switch.sh; do
            if [ -f "$ANALOG_HOME/$f" ] && [ ! -f "$RUN_DIR/$f" ]; then
                cp "$ANALOG_HOME/$f" "$RUN_DIR/$f"
                chmod 755 "$RUN_DIR/$f" 2>/dev/null
            fi
        done
        for f in die_probe s2_usb3_ctl; do
            if [ -f "$ANALOG_HOME/$f" ] && [ ! -f "/data/local/tmp/$f" ]; then
                cp "$ANALOG_HOME/$f" "/data/local/tmp/$f"
                chmod 755 "/data/local/tmp/$f" 2>/dev/null
            fi
        done
    fi
}

ensure_sparrow2_hook() {
    if /data/local/tmp/s2_usb3_ctl ping >/dev/null 2>&1; then
        return 0
    fi
    rm -rf "$RUN_DIR/rf-switch.lock" 2>/dev/null
    /system/bin/sh "$RUN_DIR/s2_rf_switch.sh" setup
}

do_stop() {
    pkill -x n3_analog_disp 2>/dev/null
    if [ -f "$RUN_DIR/analog.cmd" ]; then
        echo "set-mode digital" >> "$RUN_DIR/analog.cmd" 2>/dev/null
        sleep 0.4
    fi
    pkill -x s2_sdr_daemon 2>/dev/null
    /data/local/tmp/s2_usb3_ctl restore >/dev/null 2>&1
    setprop dji.glasses_service 1
    echo "ANALOG_STOPPED"
}

cmd="$1"
shift 2>/dev/null || true

case "$cmd" in
    start)
        BAND="${1:-R}"
        CH="${2:-5}"
        FREQ="${3:-5806}"
        DUR="${4:-0}"
        sync_runtime
        pkill -x n3_analog_disp 2>/dev/null
        pkill -x s2_sdr_daemon 2>/dev/null
        sleep 0.3
        ensure_sparrow2_hook || { echo "ERROR: Sparrow2 volatile bring-up failed"; exit 1; }
        setprop dji.glasses_service 0
        sleep 1.5
        rm -f "$RUN_DIR/sdr-shm.bin" "$RUN_DIR/analog.cmd" "$RUN_DIR/analog.status"
        "$RUN_DIR/s2_sdr_daemon" >"$RUN_DIR/sdr_daemon.log" 2>&1 &
        sleep 1
        echo "set-mode analog band $BAND ch $CH freq $FREQ" >> "$RUN_DIR/analog.cmd"
        if [ "$DUR" -gt 0 ] 2>/dev/null; then
            "$RUN_DIR/n3_analog_disp" --shm "$RUN_DIR/sdr-shm.bin" --duration "$DUR" >"$RUN_DIR/analog_disp.log" 2>&1
            do_stop
        else
            "$RUN_DIR/n3_analog_disp" --shm "$RUN_DIR/sdr-shm.bin" >"$RUN_DIR/analog_disp.log" 2>&1 &
            echo "ANALOG_STARTED band=$BAND ch=$CH freq=$FREQ"
        fi
        ;;
    stop)
        do_stop
        ;;
    tune)
        BAND="${1:-R}"
        CH="${2:-5}"
        FREQ="${3:-5806}"
        echo "set-mode analog band $BAND ch $CH freq $FREQ" >> "$RUN_DIR/analog.cmd"
        echo "TUNED band=$BAND ch=$CH freq=$FREQ"
        ;;
    synth)
        DUR="${1:-6}"
        sync_runtime
        pkill -x n3_analog_disp 2>/dev/null
        setprop dji.glasses_service 0
        sleep 1.5
        "$RUN_DIR/n3_analog_disp" --synth-test --duration "$DUR" 2>&1
        setprop dji.glasses_service 1
        echo "SYNTH_DONE"
        ;;
    scan)
        sync_runtime
        pkill -x n3_analog_disp 2>/dev/null
        pkill -x s2_sdr_daemon 2>/dev/null
        sleep 0.3
        ensure_sparrow2_hook || { echo "ERROR: Sparrow2 volatile bring-up failed"; exit 1; }
        /data/local/tmp/s2_usb3_ctl bw 4 >/dev/null 2>&1
        # Scan standard Raceband R1..R8 (5658..5917 MHz)
        for pair in "R1:5658:0x09a8" "R2:5695:0x09cd" "R3:5732:0x09f2" "R4:5769:0x0a17" "R5:5806:0x0a3c" "R6:5843:0x0a61" "R7:5880:0x0a86" "R8:5917:0x0aab"; do
            ch="${pair%%:*}"
            rest="${pair#*:}"
            mhz="${rest%%:*}"
            nf="${rest#*:}"
            line="$(/data/local/tmp/s2_usb3_ctl scan "$nf" 2>&1 | head -n 1)"
            echo "$ch $mhz $line"
        done
        /data/local/tmp/s2_usb3_ctl restore >/dev/null 2>&1
        ;;
    status)
        sp_ok="NO"
        /data/local/tmp/s2_usb3_ctl ping >/dev/null 2>&1 && sp_ok="YES"
        disp_ok="NO"
        pgrep -x n3_analog_disp >/dev/null 2>&1 && disp_ok="YES"
        echo "sparrow2_hook=$sp_ok"
        echo "analog_disp=$disp_ok"
        [ -f "$RUN_DIR/analog.status" ] && cat "$RUN_DIR/analog.status"
        ;;
    *)
        echo "Usage: $0 <start|stop|tune|synth|scan|status>"
        exit 1
        ;;
esac
