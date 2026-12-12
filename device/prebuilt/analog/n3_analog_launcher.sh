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

# In u:r:su:s0 (PC App / ADB shell), execute from /data/dji/analog (su is denied execute_no_trans on vendor_file).
# In u:r:start_dji_system:s0 / u:r:dji_services:s0 (cold boot), prefer flat /vendor/odji_* (vendor_file).
CUR_CTX="$(cat /proc/self/attr/current 2>/dev/null || true)"
case "$CUR_CTX" in
    *":su:"*)
        DISP_BIN="$ANALOG_HOME/n3_analog_disp"
        DAEMON_BIN="$ANALOG_HOME/s2_sdr_daemon"
        if [ -x "$ANALOG_HOME/s2_usb3_ctl" ]; then
            USB3_CTL="$ANALOG_HOME/s2_usb3_ctl"
        else
            USB3_CTL="/data/local/tmp/s2_usb3_ctl"
        fi
        ;;
    *)
        if [ -x "/vendor/odji_n3_analog_disp" ]; then
            DISP_BIN="/vendor/odji_n3_analog_disp"
        else
            DISP_BIN="$ANALOG_HOME/n3_analog_disp"
        fi
        if [ -x "/vendor/odji_s2_sdr_daemon" ]; then
            DAEMON_BIN="/vendor/odji_s2_sdr_daemon"
        else
            DAEMON_BIN="$ANALOG_HOME/s2_sdr_daemon"
        fi
        if [ -x "/vendor/odji_s2_usb3_ctl" ]; then
            USB3_CTL="/vendor/odji_s2_usb3_ctl"
        elif [ -x "$ANALOG_HOME/s2_usb3_ctl" ]; then
            USB3_CTL="$ANALOG_HOME/s2_usb3_ctl"
        else
            USB3_CTL="/data/local/tmp/s2_usb3_ctl"
        fi
        ;;
esac

# Always keep runtime copies in sync with /data/dji/analog (overwrites stale upgrades)
sync_runtime() {
    if [ -d "$ANALOG_HOME" ]; then
        for f in s2_ap_hook.bin s2_sdr_daemon n3_analog_disp s2_rf_switch.sh; do
            if [ -f "$ANALOG_HOME/$f" ]; then
                if [ ! -f "$RUN_DIR/$f" ] || ! cmp -s "$ANALOG_HOME/$f" "$RUN_DIR/$f" 2>/dev/null; then
                    cp "$ANALOG_HOME/$f" "$RUN_DIR/$f"
                    chmod 755 "$RUN_DIR/$f" 2>/dev/null
                fi
            fi
        done
        for f in die_probe s2_usb3_ctl; do
            if [ -f "$ANALOG_HOME/$f" ]; then
                if [ ! -f "/data/local/tmp/$f" ] || ! cmp -s "$ANALOG_HOME/$f" "/data/local/tmp/$f" 2>/dev/null; then
                    cp "$ANALOG_HOME/$f" "/data/local/tmp/$f"
                    chmod 755 "/data/local/tmp/$f" 2>/dev/null
                fi
            fi
        done
    fi
}

# Verified SIGTERM -> SIGKILL stop so stale processes (both /data/dji/analog/* and /vendor/odji_*)
# can never hold usb0bulk10 or /dev/dji_display
daemon_running() {
    if [ -f "$RUN_DIR/sdr_daemon.pid" ]; then
        dp="$(cat "$RUN_DIR/sdr_daemon.pid" 2>/dev/null)"
        [ -n "$dp" ] && kill -0 "$dp" 2>/dev/null && return 0
    fi
    pgrep -f 's2_sdr_daemon' >/dev/null 2>&1
}

disp_running() {
    pgrep -f 'n3_analog_disp' >/dev/null 2>&1
}

# Lock CPU DVFS floor high during live Analog decode to prevent 15-20ms frequency-dip stutters;
# always restored cleanly in stop_daemons() on exit.
CPUFREQ_DIR="/sys/devices/system/cpu/cpu0/cpufreq"
boost_cpu_dvfs() {
    [ -d "$CPUFREQ_DIR" ] || return 0
    if [ ! -f "$RUN_DIR/cpu_dvfs.saved" ]; then
        ogov="$(cat "$CPUFREQ_DIR/scaling_governor" 2>/dev/null || true)"
        omin="$(cat "$CPUFREQ_DIR/scaling_min_freq" 2>/dev/null || true)"
        printf '%s %s\n' "$ogov" "$omin" > "$RUN_DIR/cpu_dvfs.saved" 2>/dev/null || true
    fi
    omax="$(cat "$CPUFREQ_DIR/scaling_max_freq" 2>/dev/null || true)"
    if [ -n "$omax" ] && [ -w "$CPUFREQ_DIR/scaling_min_freq" ]; then
        (echo "$omax" > "$CPUFREQ_DIR/scaling_min_freq") 2>/dev/null || true
    fi
    if [ -w "$CPUFREQ_DIR/scaling_governor" ]; then
        (echo "performance" > "$CPUFREQ_DIR/scaling_governor") 2>/dev/null || true
    fi
}

restore_cpu_dvfs() {
    [ -d "$CPUFREQ_DIR" ] || return 0
    if [ -f "$RUN_DIR/cpu_dvfs.saved" ]; then
        read ogov omin < "$RUN_DIR/cpu_dvfs.saved" 2>/dev/null || true
        if [ -n "$ogov" ] && [ -w "$CPUFREQ_DIR/scaling_governor" ]; then
            (echo "$ogov" > "$CPUFREQ_DIR/scaling_governor") 2>/dev/null || true
        fi
        if [ -n "$omin" ] && [ -w "$CPUFREQ_DIR/scaling_min_freq" ]; then
            (echo "$omin" > "$CPUFREQ_DIR/scaling_min_freq") 2>/dev/null || true
        fi
        rm -f "$RUN_DIR/cpu_dvfs.saved"
    fi
}

stop_daemons() {
    restore_cpu_dvfs
    pkill -f 'n3_analog_disp' 2>/dev/null
    if [ -f "$RUN_DIR/analog.cmd" ] && daemon_running; then
        echo "set-mode digital" >> "$RUN_DIR/analog.cmd" 2>/dev/null
        sleep 0.3
    fi
    if [ -f "$RUN_DIR/sdr_daemon.pid" ]; then
        dp="$(cat "$RUN_DIR/sdr_daemon.pid" 2>/dev/null)"
        [ -n "$dp" ] && kill "$dp" 2>/dev/null
    fi
    pkill -f 's2_sdr_daemon' 2>/dev/null
    i=0
    while [ "$i" -lt 10 ]; do
        if ! disp_running && ! daemon_running; then
            rm -f "$RUN_DIR/sdr_daemon.pid"
            return 0
        fi
        sleep 0.2
        i=$((i + 1))
    done
    if [ -f "$RUN_DIR/sdr_daemon.pid" ]; then
        dp="$(cat "$RUN_DIR/sdr_daemon.pid" 2>/dev/null)"
        [ -n "$dp" ] && kill -9 "$dp" 2>/dev/null
    fi
    pkill -9 -f 'n3_analog_disp' 2>/dev/null
    pkill -9 -f 's2_sdr_daemon' 2>/dev/null
    rm -f "$RUN_DIR/sdr_daemon.pid"
    sleep 0.2
}

wait_glasses_stopped() {
    setprop dji.glasses_service 0
    # If custom LD_PRELOAD dji_glasses is running (via helper or cold-boot supervisor), signal stop!
    if [ -f "$RUN_DIR/menu_helper.pid" ] || [ -f "$RUN_DIR/menu_supervisor.pid" ]; then
        echo 1 > "$RUN_DIR/glasses_stop"
    fi
    pkill -x dji_glasses 2>/dev/null || true
    i=0
    while [ "$i" -lt 30 ]; do
        st="$(getprop init.svc.dji_glasses 2>/dev/null)"
        mb="$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)"
        if [ "$st" = "stopped" ] && [ "$mb" = "0" ]; then
            return 0
        fi
        sleep 0.2
        i=$((i + 1))
    done
    return 1
}

ensure_sparrow2_hook() {
    if "$USB3_CTL" ping >/dev/null 2>&1; then
        return 0
    fi
    # Wait up to 15s if another s2_rf_switch.sh (e.g. an in-flight revert) holds the lock
    w=0
    while [ -d "$RUN_DIR/rf-switch.lock" ] && [ "$w" -lt 30 ]; do
        lpid="$(cat "$RUN_DIR/rf-switch.lock/pid" 2>/dev/null || true)"
        if [ -z "$lpid" ] || ! kill -0 "$lpid" 2>/dev/null; then
            rm -rf "$RUN_DIR/rf-switch.lock" 2>/dev/null
            break
        fi
        sleep 0.5
        w=$((w + 1))
    done
    /system/bin/sh "$ANALOG_HOME/s2_rf_switch.sh" setup
}

restore_glasses_ui() {
    if ([ -f "$RUN_DIR/menu_helper.pid" ] || [ -f "$RUN_DIR/menu_supervisor.pid" ]) && [ -f /vendor/mod_n3_menu.so ] && [ ! -f "$RUN_DIR/no_menu" ]; then
        echo 1 > "$RUN_DIR/glasses_start"
        # Verify helper/supervisor actually brought dji_glasses back; if PID was stale, fall back to stock UI!
        i=0
        while [ "$i" -lt 15 ]; do
            [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" != "0" ] && return 0
            sleep 0.2
            i=$((i + 1))
        done
        rm -f "$RUN_DIR/menu_helper.pid" "$RUN_DIR/glasses_start"
    fi
    setprop dji.glasses_service 1
}

do_recover() {
    # Canonical single-owner recovery state machine:
    #   TEARDOWN_DAEMONS (DVFS + display + SDR daemon) -> RESTORE_SPARROW2 -> VERIFY_UI (0x1c00)
    no_ui=0
    [ "${1:-}" = "--no-ui" ] && no_ui=1
    stop_daemons
    "$USB3_CTL" restore >/dev/null 2>&1 || true
    if [ "$no_ui" -eq 0 ]; then
        restore_glasses_ui
        i=0
        while [ "$i" -lt 25 ]; do
            [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" != "0" ] && break
            sleep 0.2
            i=$((i + 1))
        done
        if [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = "0" ]; then
            setprop dji.glasses_service 1
        fi
    fi
}

do_stop() {
    do_recover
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
        stop_daemons
        ensure_sparrow2_hook || { echo "ERROR: Sparrow2 volatile bring-up failed"; exit 1; }
        wait_glasses_stopped || { echo "ERROR: dji_glasses did not stop in time"; setprop dji.glasses_service 1; exit 1; }
        rm -f "$RUN_DIR/sdr-shm.bin" "$RUN_DIR/analog.cmd" "$RUN_DIR/analog.status"
        boost_cpu_dvfs
        nohup "$DAEMON_BIN" </dev/null >"$RUN_DIR/sdr_daemon.log" 2>&1 &
        echo "$!" > "$RUN_DIR/sdr_daemon.pid"
        sleep 0.8
        echo "set-mode analog band $BAND ch $CH freq $FREQ" >> "$RUN_DIR/analog.cmd"
        if [ "$DUR" -gt 0 ] 2>/dev/null; then
            trap 'trap "" INT TERM; do_stop; exit 130' INT TERM
            "$DISP_BIN" --shm "$RUN_DIR/sdr-shm.bin" --band "$BAND" --ch "$CH" --duration "$DUR" >"$RUN_DIR/analog_disp.log" 2>&1
            trap - INT TERM
            do_stop
        else
            # Supervised background session with all stdio detached so `adb shell` returns immediately!
            nohup /system/bin/sh -c '"$1" --shm "$2" --band "$3" --ch "$4" >"$5" 2>&1; /system/bin/sh "$6" stop >/dev/null 2>&1' _ \
                "$DISP_BIN" "$RUN_DIR/sdr-shm.bin" "$BAND" "$CH" "$RUN_DIR/analog_disp.log" "$ANALOG_HOME/n3_analog_launcher.sh" \
                </dev/null >/dev/null 2>&1 &
            # Verify both display process and SHM came online before reporting success
            ok=0
            i=0
            while [ "$i" -lt 25 ]; do
                if disp_running && [ -f "$RUN_DIR/sdr-shm.bin" ]; then
                    ok=1
                    break
                fi
                if ! disp_running && [ "$i" -gt 4 ]; then
                    break
                fi
                sleep 0.2
                i=$((i + 1))
            done
            if [ "$ok" -eq 1 ]; then
                echo "ANALOG_STARTED band=$BAND ch=$CH freq=$FREQ"
            else
                echo "ERROR: Analog renderer failed to start:"
                tail -n 10 "$RUN_DIR/analog_disp.log" 2>/dev/null
                tail -n 10 "$RUN_DIR/sdr_daemon.log" 2>/dev/null
                do_stop >/dev/null 2>&1
                exit 1
            fi
        fi
        ;;
    start-menu)
        # Foreground mode called by n3_menu_supervisor.sh: stops daemons + restores Sparrow2 on exit,
        # but leaves dji_glasses restoration to the supervisor (eliminates double-restart race).
        BAND="${1:-R}"
        CH="${2:-5}"
        FREQ="${3:-5806}"
        sync_runtime
        stop_daemons
        ensure_sparrow2_hook || { echo "ERROR: Sparrow2 volatile bring-up failed"; exit 1; }
        wait_glasses_stopped || { echo "ERROR: dji_glasses did not stop in time"; exit 1; }
        rm -f "$RUN_DIR/sdr-shm.bin" "$RUN_DIR/analog.cmd" "$RUN_DIR/analog.status"
        boost_cpu_dvfs
        trap 'trap "" INT TERM; stop_daemons; "$USB3_CTL" restore >/dev/null 2>&1; exit 130' INT TERM
        "$DAEMON_BIN" >"$RUN_DIR/sdr_daemon.log" 2>&1 &
        echo "$!" > "$RUN_DIR/sdr_daemon.pid"
        sleep 0.8
        echo "set-mode analog band $BAND ch $CH freq $FREQ" >> "$RUN_DIR/analog.cmd"
        "$DISP_BIN" --shm "$RUN_DIR/sdr-shm.bin" --band "$BAND" --ch "$CH" >"$RUN_DIR/analog_disp.log" 2>&1
        trap - INT TERM
        stop_daemons
        "$USB3_CTL" restore >/dev/null 2>&1
        echo "ANALOG_MENU_SESSION_ENDED"
        ;;
    stop)
        do_stop
        ;;
    recover)
        do_recover "${1:-}"
        echo "ANALOG_RECOVERED"
        ;;
    tune)
        BAND="${1:-R}"
        CH="${2:-5}"
        FREQ="${3:-5806}"
        if ! daemon_running; then
            echo "ERROR: Analog mode is not running. Click Start 5.8 GHz Analog first."
            exit 1
        fi
        echo "set-mode analog band $BAND ch $CH freq $FREQ" >> "$RUN_DIR/analog.cmd"
        echo "TUNED band=$BAND ch=$CH freq=$FREQ"
        ;;
    synth)
        DUR="${1:-6}"
        sync_runtime
        stop_daemons
        trap 'trap "" EXIT INT TERM; restore_glasses_ui' EXIT INT TERM
        wait_glasses_stopped || { echo "ERROR: dji_glasses did not stop in time"; exit 1; }
        "$DISP_BIN" --synth-test --duration "$DUR" 2>&1
        echo "SYNTH_DONE"
        ;;
    synth-menu)
        # Foreground synthetic color bars called by n3_menu_supervisor.sh (supervisor owns UI restore)
        DUR="${1:-6}"
        sync_runtime
        stop_daemons
        wait_glasses_stopped || { echo "ERROR: dji_glasses did not stop in time"; exit 1; }
        "$DISP_BIN" --synth-test --duration "$DUR" 2>&1
        echo "SYNTH_MENU_DONE"
        ;;
    scan)
        sync_runtime
        stop_daemons
        ensure_sparrow2_hook || { echo "ERROR: Sparrow2 volatile bring-up failed"; exit 1; }
        /data/local/tmp/s2_usb3_ctl bw 4 >/dev/null 2>&1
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
