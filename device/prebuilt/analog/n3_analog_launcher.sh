#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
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

# Epoch seconds with milliseconds in TS. EPOCHREALTIME is a shell builtin (no
# fork); without it the stamp has whole seconds.
now_ts() {
    TS="${EPOCHREALTIME:-}"
    if [ -n "$TS" ]; then TS="${TS%???}"; else TS="$(date +%s 2>/dev/null)"; fi
}

# One timed line per start step, into analog_start.log or menu_supervisor.log.
step() {
    now_ts
    echo "[analog] $TS $1"
}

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

# The renderer's and the receiver's logs of the last sessions, in old_logs/<number>/, the highest number the newest.
# A start moves them there, so a process of the session before that still writes goes on in its own file. A long one
# keeps its beginning and its end, so all of them together stay under 4 MB. What cannot be kept is dropped: no failure
# here may stop a start.
OLD_LOGS="$RUN_DIR/old_logs"
OLD_LOGS_KEEP=8
OLD_LOG_MAX=262144    # bytes of each, what the PC app's report takes of a log
keep_old_logs() {
    last=1000
    for d in "$OLD_LOGS"/*; do
        n="${d##*/}"
        case "$n" in [1-9][0-9][0-9][0-9]|[1-9][0-9][0-9][0-9][0-9]) ;; *) continue ;; esac
        [ "$n" -le "$last" ] || last="$n"
    done
    if [ -s "$RUN_DIR/analog_disp.log" ] || [ -s "$RUN_DIR/sdr_daemon.log" ]; then
        last=$((last + 1))
        mkdir -p "$OLD_LOGS/$last" 2>/dev/null
        for f in analog_disp.log sdr_daemon.log; do
            old="$OLD_LOGS/$last/$f"
            mv -f "$RUN_DIR/$f" "$old" 2>/dev/null </dev/null || continue
            size="$(stat -c %s "$old" 2>/dev/null)"
            [ "${size:-0}" -gt "$OLD_LOG_MAX" ] || continue
            { dd if="$old" bs=65536 count=1; printf '\n[... cut ...]\n'; tail -c 196000 "$old"; } >"$old.cut" 2>/dev/null &&
                mv -f "$old.cut" "$old" 2>/dev/null || rm -f "$old" "$old.cut" 2>/dev/null
        done
    fi
    for d in "$OLD_LOGS"/*; do
        n="${d##*/}"
        case "$n" in [1-9][0-9][0-9][0-9]|[1-9][0-9][0-9][0-9][0-9]) ;; *) continue ;; esac
        [ "$n" -gt $((last - OLD_LOGS_KEEP)) ] || rm -rf "$d" 2>/dev/null
    done
    # Both are opened to append, so one that could not be moved must go.
    rm -f "$RUN_DIR/analog_disp.log" "$RUN_DIR/sdr_daemon.log" 2>/dev/null
    return 0
}

# Bundle stamp (audit P2-3). analog.stamp carries "set=<sha256>" over the five
# binaries the native menu copies to /vendor; the menu install copies it to
# /vendor/odji_analog.stamp in the same transaction. Menu sessions run the
# /vendor copies, PC sessions the /data ones, and both run these /data
# scripts, so a /data-only update leaves the menu on older binaries.
# A mismatch only warns: the Sparrow2 reset and UI-bound refusals live in
# these /data scripts, which are current either way, and refusing would make
# the menu unusable until the PC reinstalls it. "WARN:" and not "ERROR:",
# because the PC treats an ERROR: line in the start log as a failed start.
DATA_STAMP="$ANALOG_HOME/analog.stamp"
VENDOR_STAMP="/vendor/odji_analog.stamp"
STAMPED_BINS="die_probe mod_n3_menu.so n3_analog_disp n3_head_rx n3_lk_load s2_sdr_daemon s2_usb3_ctl"
stamp_field() {
    sed -n "s/^$2=\([0-9a-f]\{64\}\)\$/\1/p" "$1" 2>/dev/null | head -n 1
}
vendor_has_analog_bins() {
    [ -e /vendor/odji_s2_sdr_daemon ] || [ -e /vendor/odji_n3_analog_disp ] || [ -e /vendor/mod_n3_menu.so ]
}
# Prints absent, match, unstamped, nodata or mismatch.
vendor_stamp_state() {
    if ! vendor_has_analog_bins; then
        echo absent
        return 0
    fi
    vs="$(stamp_field "$VENDOR_STAMP" set)"
    ds="$(stamp_field "$DATA_STAMP" set)"
    if [ -z "$vs" ]; then
        echo unstamped
    elif [ -z "$ds" ]; then
        echo nodata
    elif [ "$vs" = "$ds" ]; then
        echo match
    else
        echo mismatch
    fi
}
check_vendor_stamp() {
    st="$(vendor_stamp_state)"
    case "$st" in absent|match) return 0 ;; esac
    case "$CUR_CTX" in
        *":su:"*) who="Settings > Analog sessions run them" ;;
        *) who="this menu session runs them" ;;
    esac
    vs="$(stamp_field "$VENDOR_STAMP" set)"
    ds="$(stamp_field "$DATA_STAMP" set)"
    vshort="$(printf '%.12s' "${vs:-none}")"
    dshort="$(printf '%.12s' "${ds:-none}")"
    case "$st" in
        unstamped)
            echo "WARN: /vendor analog binaries carry no stamp (installed before stamps) and cannot be matched to /data bundle (stamp $dshort); $who; reinstall the native menu" >&2 ;;
        nodata)
            echo "WARN: /data bundle has no analog.stamp; cannot match /vendor analog binaries (stamp $vshort); reinstall the analog bundle and the native menu" >&2 ;;
        *)
            differ=""
            for n in $STAMPED_BINS; do
                [ "$(stamp_field "$VENDOR_STAMP" "$n")" = "$(stamp_field "$DATA_STAMP" "$n")" ] || differ="$differ $n"
            done
            echo "WARN: /vendor analog binaries (stamp $vshort) do not match /data bundle (stamp $dshort; differ:${differ:- unknown}); $who; reinstall the native menu" >&2 ;;
    esac
    return 1
}

# Verified SIGTERM -> SIGKILL stop so stale processes (both /data/dji/analog/* and /vendor/odji_*)
# can never hold usb0bulk10 or /dev/dji_display
daemon_running() {
    if [ -f "$RUN_DIR/sdr_daemon.pid" ]; then
        dp="$(cat "$RUN_DIR/sdr_daemon.pid" 2>/dev/null)"
        [ -n "$dp" ] && kill -0 "$dp" 2>/dev/null && return 0
    fi
    pgrep -f '[s]2_sdr_daemon' >/dev/null 2>&1
}

# The menu's session starts a receiver again that ended by itself (receiver_watch). rx_state says so to the renderer
# and to the guard's watcher: watched, restarting, or stopped once it has given up. No file: nobody does (PC start).
receiver_expected() {
    daemon_running && return 0
    case "$(cat "$RUN_DIR/rx_state" 2>/dev/null)" in watched|restarting) return 0 ;; esac
    return 1
}
# In one step: a reader never finds half a word or an empty file. Only a menu session calls this.
rx_state_set() {
    tmp="$RUN_DIR/rx_state.tmp"
    if printf '%s\n' "$1" >"$tmp" 2>/dev/null && mv -f "$tmp" "$RUN_DIR/rx_state" 2>/dev/null; then
        return 0
    fi
    rm -f "$tmp" 2>/dev/null
    # "stopped" that cannot be written (a full /data): without the file nobody waits for a restart that never comes.
    [ "$1" != "stopped" ] || rm -f "$RUN_DIR/rx_state" 2>/dev/null
    return 1
}

# Menu sessions run /vendor/odji_n3_analog_disp, whose 15-character process
# name never matches n3_analog_disp: track the renderer by pid first.
DISP_PID="$RUN_DIR/disp.pid"
disp_running() {
    if [ -f "$DISP_PID" ]; then
        rp="$(cat "$DISP_PID" 2>/dev/null)"
        [ -n "$rp" ] && kill -0 "$rp" 2>/dev/null && return 0
    fi
    pgrep -x n3_analog_disp >/dev/null 2>&1
}

disp_kill() {
    if [ -f "$DISP_PID" ]; then
        rp="$(cat "$DISP_PID" 2>/dev/null)"
        [ -n "$rp" ] && kill "$@" "$rp" 2>/dev/null
    fi
    pkill "$@" -x n3_analog_disp 2>/dev/null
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

# Pause the media server, which steals CPU cores while Analog is active, unless its recorder
# is wanted (media_wanted). Bind markers to boot_id so a crash+reboot never alters stock state.
# sys_perf_log keeps running. Starting it again restarts DJI's DDR trace, and all four
# kernel panics on record came 0.09-0.41 s after that (docs/ANALOG_RESEARCH.md 32.2).
# PERF_MARK is only left by older versions, which did stop it.
PERF_MARK="$RUN_DIR/sys_perf_log.saved"
MEDIA_MARK="$RUN_DIR/media_server.saved"
bg_services_restore() {
    boot="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
    if [ -s "$MEDIA_MARK" ]; then
        saved_m="$(cat "$MEDIA_MARK" 2>/dev/null)"
        if [ -n "$boot" ] && [ "${saved_m%:*}" = "$boot" ]; then
            if setprop dji.media_server 1 2>/dev/null; then
                tries=0
                while [ "$tries" -lt 50 ]; do
                    if [ "$(getprop init.svc.dji_media_server)" = running ]; then
                        [ "$(cat "$MEDIA_MARK" 2>/dev/null)" != "$saved_m" ] || rm -f "$MEDIA_MARK"
                        break
                    fi
                    sleep 0.1
                    tries=$((tries + 1))
                done
            fi
        elif [ -n "$boot" ]; then
            rm -f "$MEDIA_MARK"
        fi
    fi
    if [ -s "$PERF_MARK" ]; then
        saved_p="$(cat "$PERF_MARK" 2>/dev/null)"
        if [ -n "$boot" ] && [ "${saved_p%:*}" = "$boot" ]; then
            if setprop ctl.start sys_perf_log 2>/dev/null; then
                tries=0
                while [ "$tries" -lt 50 ]; do
                    if [ "$(getprop init.svc.sys_perf_log)" = running ]; then
                        [ "$(cat "$PERF_MARK" 2>/dev/null)" != "$saved_p" ] || rm -f "$PERF_MARK"
                        break
                    fi
                    sleep 0.1
                    tries=$((tries + 1))
                done
            fi
        elif [ -n "$boot" ]; then
            rm -f "$PERF_MARK"
        fi
    fi
    return 0
}

media_pause() {
    boot="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
    [ -n "$boot" ] && [ ! -f "$MEDIA_MARK" ] && [ "$(getprop dji.media_server)" = 1 ] || return 0
    if echo "$boot:$$" > "$MEDIA_MARK" 2>/dev/null && setprop dji.media_server 0 2>/dev/null; then
        tries=0
        stopped_m=0
        while [ "$tries" -lt 15 ]; do
            if [ "$(getprop init.svc.dji_media_server)" = stopped ]; then
                echo "Analog RX: paused dji_media_server"
                stopped_m=1
                break
            fi
            sleep 0.1
            tries=$((tries + 1))
        done
        if [ "$stopped_m" -eq 0 ]; then
            setprop dji.media_server 1 2>/dev/null || true
            rm -f "$MEDIA_MARK"
        fi
    else
        rm -f "$MEDIA_MARK"
    fi
}

# DJI's recorder is a part of dji_media_server. The service stays on when the renderer knows that recorder: the
# /vendor copy may be older than this script. su cannot reach the recorder. Of the starts only start-menu waits for
# its renderer, and so can watch the service.
disp_has_djirec() { tr '\0' '\n' <"$DISP_BIN" 2>/dev/null | grep -q 'djirec\.active'; }
media_wanted() {
    [ "${cmd:-}" = start-menu ] || return 1
    case "$CUR_CTX" in *start_dji_system*|*dji_services*) ;; *) return 1 ;; esac
    [ ! -e "$RUN_DIR/no_dji_rec" ] || return 1
    disp_has_djirec
}

MEDIA_KEPT=0
MEDIA_PID=""
bg_services_pause() {
    [ "$(getprop ro.product.device)" = e3t_zv300 ] || return 0
    [ "$(getprop dji.prop.external_version)" = 01.00.09.00 ] || return 0
    [ "${N3_KEEP_MEDIA:-0}" != 1 ] && [ "$(getprop init.svc.dji_media_server)" = running ] || return 0
    if media_wanted; then
        MEDIA_KEPT=1
        MEDIA_PID="$(pidof dji_media_server 2>/dev/null)"
        echo "Analog RX: dji_media_server stays on for DJI's recorder (pid ${MEDIA_PID:-unknown})"
        return 0
    fi
    media_pause
}

# A service that starts again takes VIDEO0, which the renderer holds. So once the kept one is gone, or
# has another pid, it stays paused like in every other session. init starts a crashed service again at
# once, so its state alone does not show a crash.
media_kept_alive() {
    if [ -n "$MEDIA_PID" ]; then
        [ -d "/proc/$MEDIA_PID" ]
    else
        [ "$(getprop init.svc.dji_media_server)" = running ]
    fi
}
media_watch() {
    [ "$MEDIA_KEPT" = 1 ] && ! media_kept_alive || return 0
    # A recovery or the UI's start holds the lock: look again at the next turn.
    flock -n 9 || return 0
    media_pause
    if [ -f "$MEDIA_MARK" ]; then
        MEDIA_KEPT=0
        echo "WARN: dji_media_server ended during Analog; it stays paused until Analog ends" >&2
    fi
    flock -u 9
} 9< "$RUN_DIR"

# ---- The receiver ends while the renderer goes on (issue 81: signal 37 of the kernel's real-time monitor) ----
# Only the receiver starts again. This never resets Sparrow2: DJI's UI may be bound, and the radio still has our
# hooks. A receiver that needs a reset asks for it itself (guard_reset_watch).
RX_PID=       # the receiver, a child of this shell; empty: none is watched
RX_TRIES=0    # restarts since the last RX_GOOD_S seconds of picture
RX_WAIT=0     # turns of 0.2 s until the next one; 0: none is due
RX_TICK=0
RX_GOOD=0
RX_LAST=-1
RX_SEEN=0     # 1: this session had a picture
RX_BW=        # and its bandwidth as set-bw takes it
RX_WATCHED_SET=1   # 0: rx_state has to say "watched" (at the start or after a restart), and that is not written yet
RX_RESTARTING_SET=1   # 0: a restart is due, and rx_state does not say "restarting" yet
RX_STOPPED_SET=1   # 0: no restart is left, and rx_state does not say "stopped" yet
RX_TRIES_MAX=3
RX_GOOD_S=60

# $1: exit status as wait gives it. 165 is signal 37.
exit_text() {
    if [ "$1" -gt 128 ]; then echo "rc=$1 (signal $(($1 - 128)))"; else echo "rc=$1"; fi
}
# Into this session's log and into the receiver's own, which is kept after the session.
receiver_say() {
    echo "$1" >&2
    echo "[launcher] $1" >>"$RUN_DIR/sdr_daemon.log"
}
# The last set-mode in analog.cmd: the start's, the menu's or the PC app's.
last_set_mode() {
    grep '^set-mode ' "$RUN_DIR/analog.cmd" 2>/dev/null | tail -n 1
}
# Somebody ends this session: whatever happened to the receiver, it stays off.
session_ending() {
    [ ! -e "$RUN_DIR/disp_stop" ] || return 0
    if [ -e "$START_LOCK/stop" ] && ! lockdir_stale "$START_LOCK"; then return 0; fi
    case "$(last_set_mode)" in "set-mode digital"*) return 0 ;; esac
    return 1
}
# Under the recovery lock, so never beside a stop or a radio reset. 1: not now, ask again at the next turn.
receiver_restart() {
    flock -n 9 || return 1
    # The radio setup that the last receiver had started goes on without it.
    if session_ending || { [ -d "$RUN_DIR/rf-switch.lock" ] && ! lockdir_stale "$RUN_DIR/rf-switch.lock"; }; then
        flock -u 9
        return 1
    fi
    # The radio keeps the bandwidth it streams with; the menu's choice may already be the one for the next start.
    rx_frames="$(sed -n 's/^frames=//p' "$RUN_DIR/analog.status" 2>/dev/null)"
    case "$rx_frames" in
        ''|0|*[!0-9]*) ;;
        *)
            RX_SEEN=1
            case "$(sed -n 's/^bw=//p' "$RUN_DIR/analog.status" 2>/dev/null)" in 20) RX_BW=5 ;; 10) RX_BW=4 ;; esac
            ;;
    esac
    # shellcheck disable=SC2046  # set-mode analog band R ch 5 freq 5806
    set -- $(last_set_mode)
    [ "${3:-}" = band ] && [ "${5:-}" = ch ] && [ "${7:-}" = freq ] && [ -n "${8:-}" ] ||
        set -- set-mode analog band "$BAND" ch "$CH" freq "$FREQ"
    rm -f "$RUN_DIR/sdr-shm.bin"
    RX_TICK=0
    RX_GOOD=0
    RX_LAST=-1
    # A session without a picture so far keeps the limit of three radio setups.
    rx_how=resume
    [ "$RX_SEEN" = 1 ] || rx_how=again
    start_daemon_and_tune "$rx_how" "$4" "$6" "$8" "$RX_BW"
    receiver_say "Receiver started again (try $RX_TRIES of $RX_TRIES_MAX, $4$6 $8 MHz, bw ${RX_BW:-as configured})"
    flock -u 9
    return 0
} 9< "$RUN_DIR"
# About once a second after a restart: the first new pictures end "restarting", RX_GOOD_S of them in a row the count.
# frames counts what the receiver puts out, snow included, and is written at least twice a second. So it says that the
# receiver lives, not that a drone is on air, and one look without progress starts the row again.
receiver_health() {
    [ "$RX_TRIES" -gt 0 ] || [ "$RX_WATCHED_SET" -eq 0 ] || return 0
    RX_TICK=$((RX_TICK + 1))
    [ "$RX_TICK" -ge 5 ] || return 0
    RX_TICK=0
    rx_frames="$(sed -n 's/^frames=//p' "$RUN_DIR/analog.status" 2>/dev/null)"
    case "$rx_frames" in ''|*[!0-9]*) rx_frames=-1 ;; esac
    if [ "$RX_LAST" -ge 0 ] && [ "$rx_frames" -gt "$RX_LAST" ]; then
        RX_GOOD=$((RX_GOOD + 1))
        # A write that fails (a full /data) is tried again with the next new pictures, until it is there.
        if [ "$RX_GOOD" -ge 1 ] && [ "$RX_WATCHED_SET" -eq 0 ]; then
            rx_state_set watched && RX_WATCHED_SET=1
        fi
        if [ "$RX_TRIES" -gt 0 ] && [ "$RX_GOOD" -ge "$RX_GOOD_S" ]; then
            RX_TRIES=0
            receiver_say "Receiver fine for $RX_GOOD_S s after its restart"
        fi
    elif [ "$RX_LAST" -ge 0 ]; then   # it stood still, went back, or cannot be read any more
        RX_GOOD=0
    fi
    RX_LAST="$rx_frames"
}
# Every 0.2 s while the renderer runs, and once after it.
receiver_watch() {
    # Given up, but the write failed (a full /data). It is tried again until it is there, and nothing starts any more.
    if [ "$RX_STOPPED_SET" -eq 0 ]; then
        session_ending && return 0
        rx_state_set stopped && RX_STOPPED_SET=1
        return 0
    fi
    if [ -n "$RX_PID" ]; then
        if kill -0 "$RX_PID" 2>/dev/null; then
            receiver_health
            return 0
        fi
        wait "$RX_PID"
        rx_rc=$?
        RX_PID=
        if session_ending; then
            echo "Analog: receiver ended with the session, $(exit_text "$rx_rc")"
            return 0
        fi
        receiver_say "WARN: the receiver ended by itself, $(exit_text "$rx_rc")"
        if [ "$RX_TRIES" -ge "$RX_TRIES_MAX" ]; then
            RX_STOPPED_SET=0
            rx_state_set stopped && RX_STOPPED_SET=1
            receiver_say "ERROR: Receiver stopped: it ended again after $RX_TRIES_MAX restarts"
            return 0
        fi
        RX_TRIES=$((RX_TRIES + 1))
        # 0.6, 1.6 and 3 s
        case "$RX_TRIES" in 1) RX_WAIT=3 ;; 2) RX_WAIT=8 ;; *) RX_WAIT=15 ;; esac
        RX_WATCHED_SET=0
        RX_RESTARTING_SET=0
        rx_state_set restarting && RX_RESTARTING_SET=1
        return 0
    fi
    [ "$RX_WAIT" -gt 0 ] || return 0
    [ "$RX_RESTARTING_SET" -eq 1 ] || session_ending || { rx_state_set restarting && RX_RESTARTING_SET=1; }
    RX_WAIT=$((RX_WAIT - 1))
    [ "$RX_WAIT" -eq 0 ] || return 0
    receiver_restart || RX_WAIT=1
}

# Wait for the renderer $1 of this session, and look after what it needs meanwhile.
wait_renderer() {
    while kill -0 "$1" 2>/dev/null; do
        media_watch
        receiver_watch
        sleep 0.2   # a service that starts again takes VIDEO0 after 0.6 s
    done
    [ -z "$RX_PID" ] || receiver_watch   # it may have ended together with the renderer
    wait "$1"
}

# Only sessions that actually paused the running remote agent own its
# restoration. Bind the marker to this boot so a reboot cannot revive a
# service that stock firmware intentionally left off.
GFSK_MARK="$RUN_DIR/gfsk.saved"
gfsk_restore() {
    [ -s "$GFSK_MARK" ] || return 0
    saved="$(cat "$GFSK_MARK" 2>/dev/null)"
    boot="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
    [ -n "$boot" ] || return 1
    if [ "${saved%:*}" != "$boot" ]; then
        rm -f "$GFSK_MARK"
        return 0
    fi
    setprop dji.gfsk_agent_service 1 || return 1
    tries=0
    while [ "$tries" -lt 50 ]; do
        if [ "$(getprop init.svc.dji_gfsk_agent)" = running ]; then
            [ "$(cat "$GFSK_MARK" 2>/dev/null)" != "$saved" ] || rm -f "$GFSK_MARK"
            return 0
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    echo "GFSK restore pending" >&2
    return 1
}

# init stops dji_gfsk_agent with SIGKILL. After a power-on the agent answers DJI's
# GFSK firmware version check at ~9 s and has finished its setup by ~11 s (system.log
# and kernel log, 2026-12-15), so it is left alone for the first 20 s. The limit was a
# whole minute; a session started sooner then ran without the guarded UI.
GFSK_MIN_BOOT_SEC=20
gfsk_pause() {
    [ "${N3_KEEP_GFSK:-0}" != 1 ] || return 0
    [ "$(getprop ro.product.device)" = e3t_zv300 ] || return 0
    [ "$(getprop dji.prop.external_version)" = 01.00.09.00 ] || return 0
    [ "$(getprop init.svc.dji_gfsk_agent)" = running ] || return 0
    [ "$(getprop dji.gfsk_agent_service)" = 1 ] || return 0
    up_s="$(boot_age_s)"
    [ -n "$up_s" ] && [ "$up_s" -ge "$GFSK_MIN_BOOT_SEC" ] || return 0
    boot="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
    [ -n "$boot" ] || return 0
    [ ! -f "$GFSK_MARK" ] || return 0
    echo "$boot:$$" > "$GFSK_MARK" || return 0
    if setprop dji.gfsk_agent_service 0; then
        tries=0
        while [ "$tries" -lt 10 ]; do
            if [ "$(getprop init.svc.dji_gfsk_agent)" = stopped ]; then
                echo "Analog RX: paused GFSK agent"
                return 0
            fi
            sleep 0.1
            tries=$((tries + 1))
        done
    fi
    gfsk_restore
}

# Services this session paused can be woken behind its back: s2_rf_switch.sh
# setup brings dji_gfsk_agent back, and starting dji_glasses for guarded mode
# brings back dji_gfsk_agent and dji_media_server (2026-12-14 flight logs).
# Stop again only what this session's own boot-bound marker says it paused;
# the markers stay, so the normal restore paths bring them back at the end.
mark_is_ours() {
    [ -s "$1" ] || return 1
    m="$(cat "$1" 2>/dev/null)"
    [ "${m%:*}" = "$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)" ]
}
wait_svc_stopped() {
    t=0
    while [ "$t" -lt "$2" ]; do
        [ "$(getprop "init.svc.$1")" = stopped ] && return 0
        sleep 0.1
        t=$((t + 1))
    done
    return 1
}
services_repause() {
    if mark_is_ours "$GFSK_MARK" &&
       { [ "$(getprop dji.gfsk_agent_service)" != 0 ] || [ "$(getprop init.svc.dji_gfsk_agent)" = running ]; }; then
        setprop dji.gfsk_agent_service 0 2>/dev/null
        if wait_svc_stopped dji_gfsk_agent 20; then
            echo "Analog RX: GFSK agent woke up ($1); paused again"
        else
            echo "WARN: GFSK agent woke up ($1) and did not stop again" >&2
        fi
    fi
    if mark_is_ours "$MEDIA_MARK" &&
       { [ "$(getprop dji.media_server)" != 0 ] || [ "$(getprop init.svc.dji_media_server)" = running ]; }; then
        setprop dji.media_server 0 2>/dev/null
        if wait_svc_stopped dji_media_server 20; then
            echo "Analog RX: dji_media_server woke up ($1); paused again"
        else
            echo "WARN: dji_media_server woke up ($1) and did not stop again" >&2
        fi
    fi
    return 0
}

# djirec.active (boot id, then the clip) says that our worker started DJI's recorder. That one goes on
# without the worker, so a mark that is still there means: stop it before the DJI UI comes back.
djirec_stop() {
    mb=""
    read -r mb 2>/dev/null < "$RUN_DIR/djirec.active"
    # A reboot or a stopped service has ended the recording.
    if [ "$mb" != "$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)" ] ||
       [ "$(getprop init.svc.dji_media_server)" = stopped ]; then
        rm -f "$RUN_DIR/djirec.active"
        return 0
    fi
    case "$CUR_CTX" in
        *start_dji_system*|*dji_services*) ;;
        *)
            echo "WARN: DJI's recorder may still be recording, and su cannot stop it; restart the goggles" >&2
            return 0
            ;;
    esac
    # An older renderer would take the unknown option for a normal start.
    if disp_has_djirec; then
        # The renderer goes first: it would take the kill for a failed recorder and start its own.
        : > "$RUN_DIR/disp_stop" 2>/dev/null || true
        disp_kill
        pkill -9 -x n3_avc 2>/dev/null   # had its 6 s
        echo "Analog: stopping DJI's recorder"
        "$DISP_BIN" --djirec-stop >>"$RUN_DIR/analog_disp.log" 2>&1   # ends itself after 12 s at most
    fi
    [ ! -e "$RUN_DIR/djirec.active" ] || echo "WARN: DJI's recorder could not be stopped" >&2
    return 0
}

stop_daemons() {
    rm -f "$RUN_DIR/avc.request" "$RUN_DIR/dvr.request" "$RUN_DIR/guard_reset" "$RUN_DIR/guard_handoff" "$RUN_DIR/rx_state" "$RUN_DIR/rx_state.tmp"
    j=0
    n=30
    [ ! -e "$RUN_DIR/djirec.active" ] || n=60   # DJI's recorder needs longer to close a clip
    while pgrep -x n3_avc >/dev/null 2>&1 && [ "$j" -lt "$n" ]; do
        sleep 0.1
        j=$((j+1))
    done
    [ ! -e "$RUN_DIR/djirec.active" ] || djirec_stop
    restore_cpu_dvfs
    : > "$RUN_DIR/disp_stop" 2>/dev/null || true
    disp_kill
    if [ -f "$RUN_DIR/analog.cmd" ] && daemon_running; then
        printf 'set-mode digital\n' >> "$RUN_DIR/analog.cmd" 2>/dev/null
        # Kept fixed: the daemon acts on set-mode digital on its own loop and
        # publishes no acknowledgement this script could wait for.
        sleep 0.3
    fi
    if [ -f "$RUN_DIR/sdr_daemon.pid" ]; then
        dp="$(cat "$RUN_DIR/sdr_daemon.pid" 2>/dev/null)"
        [ -n "$dp" ] && kill "$dp" 2>/dev/null
    fi
    pkill -f '[s]2_sdr_daemon' 2>/dev/null
    i=0
    while [ "$i" -lt 10 ]; do
        if ! disp_running && ! daemon_running; then
            rm -f "$RUN_DIR/sdr_daemon.pid" "$RUN_DIR/disp_stop" "$RUN_DIR/bw5_active" "$DISP_PID"
            return 0
        fi
        sleep 0.2
        i=$((i + 1))
    done
    echo "WARN: Analog renderer/daemon still running 2 s after SIGTERM; sending SIGKILL" >&2
    if [ -f "$RUN_DIR/sdr_daemon.pid" ]; then
        dp="$(cat "$RUN_DIR/sdr_daemon.pid" 2>/dev/null)"
        [ -n "$dp" ] && kill -9 "$dp" 2>/dev/null
    fi
    disp_kill -9
    pkill -9 -f '[s]2_sdr_daemon' 2>/dev/null
    # SIGKILL is asynchronous: allow up to the old fixed 0.2 s for both to go
    # (releasing usb0bulk10 and /dev/dji_display) before the pid files go.
    i=0
    while { disp_running || daemon_running; } && [ "$i" -lt 2 ]; do
        sleep 0.1
        i=$((i + 1))
    done
    if disp_running || daemon_running; then
        echo "WARN: Analog renderer/daemon still present 0.2 s after SIGKILL" >&2
    fi
    rm -f "$RUN_DIR/sdr_daemon.pid" "$RUN_DIR/disp_stop" "$RUN_DIR/bw5_active" "$DISP_PID"
}

LEASE="$RUN_DIR/analog-on"
ACK="$RUN_DIR/analog-ack"

# Guarded mode keeps dji_glasses running for the 5D keys. Opt out without a
# /vendor write with N3_NO_GUARD=1 or /data/local/tmp/odji/no_guard.
guard_eligible() {
    [ "${N3_NO_GUARD:-0}" != 1 ] || return 1
    [ ! -e "$RUN_DIR/no_guard" ] || return 1
    # Sessions with the 20 MHz bench flag stay unguarded: their recovery is a radio reset. 20 MHz picked in the
    # menu runs guarded too; there the receiver asks for the reset (guard_reset) and waits for guard_reset_watch.
    [ ! -e "$RUN_DIR/bw5_experimental" ] || return 1
    [ -f /vendor/mod_n3_menu.so ] && [ ! -f "$RUN_DIR/no_menu" ] || return 1
    [ "$(getprop ro.product.device)" = e3t_zv300 ] || return 1
    [ "$(getprop dji.prop.external_version)" = 01.00.09.00 ] || return 1
}

# $1: acknowledgement wait in 0.1 s ticks. A freshly started dji_glasses
# needs several seconds before GRAP0 and both input hooks have been seen.
guard_enter() {
    unset N3_GUARDED
    guard_eligible || return 1
    [ "$(grep -c 0x1c00 /proc/net/unix)" = 1 ] || return 1
    boot="$(cat /proc/sys/kernel/random/boot_id)" || return 1
    [ -n "$boot" ] || return 1
    rm -f "$ACK"
    echo "$boot:$$" > "$LEASE.tmp" && mv "$LEASE.tmp" "$LEASE" || return 1
    tries=0
    while [ "$tries" -lt "${1:-12}" ]; do
        if cmp -s "$LEASE" "$ACK"; then
            export N3_GUARDED=1
            echo "Analog: GRAP0 and input guard acknowledged"
            return 0
        fi
        sleep 0.1
        tries=$((tries+1))
    done
    rm -f "$LEASE"
    return 1
}

guard_leave() {
    unset N3_GUARDED
    [ -f "$LEASE" ] || [ -f "$ACK" ] || return 0
    rm -f "$LEASE"
    tries=0
    while [ -e "$ACK" ] && [ "$tries" -lt 15 ]; do
        sleep 0.1
        tries=$((tries+1))
    done
    if [ -e "$ACK" ]; then
        # WARN, not ERROR: the UI is stopped below and the caller goes on; the PC app
        # reads an ERROR: line in the start log as a failed start (audit S8).
        echo "WARN: guard did not release, requesting UI restart" >&2
        wait_glasses_stopped || return 1
        rm -f "$ACK"
    fi
}

prepare_live() {
    step "start: preparing"
    stop_daemons
    guard_leave || return 1
    gfsk_restore
    bg_services_restore
    rm -f "$RUN_DIR/dvr.request" "$RUN_DIR/avc.status" "$RUN_DIR/avc.request" "$RUN_DIR/disp_stop"
    gfsk_pause
    GUARD_WANTED=0
    if [ "$(getprop init.svc.dji_gfsk_agent)" = stopped ] &&
       [ "$(getprop dji.gfsk_agent_service)" = 0 ] && guard_eligible; then
        GUARD_WANTED=1
    fi
    # Sparrow2 is reset only while dji_glasses is stopped (AGENT_KT rule 6).
    # The UI stays down until the stream is healthy: see guarded_attach.
    step "stopping dji_glasses"
    wait_glasses_stopped || return 1
    step "dji_glasses stopped; preparing Sparrow2"
    ensure_sparrow2_hook || return 1
    step "Sparrow2 ready"
    services_repause "after Sparrow2 setup"
    boost_cpu_dvfs
    bg_services_pause
    step "background services paused"
}

# Wait for $1 one-second samples in a row in which the daemon's field counter
# advanced, giving up after $2 seconds (0: for as long as the session lives).
# Sparrow2's start-of-stream site=5 and the daemon's reset-and-retry both fall
# inside this wait; on 2026-12-13 a menu session needed five resets (~3 min).
stream_healthy() {
    need="${1:-4}"
    limit="${2:-45}"
    i=0
    good=0
    last=-1
    while [ "$limit" -eq 0 ] || [ "$i" -lt "$limit" ]; do
        receiver_expected || return 1   # also while it starts again
        [ ! -e "$RUN_DIR/disp_stop" ] || return 1
        [ "$i" -lt 3 ] || disp_running || return 1
        f="$(sed -n 's/^frames=//p' "$RUN_DIR/analog.status" 2>/dev/null)" || f=-1
        case "$f" in ''|*[!0-9]*) f=-1 ;; esac
        if [ "$f" -gt "$last" ] && [ "$last" -ge 0 ] && [ ! -d "$RUN_DIR/rf-switch.lock" ]; then
            good=$((good + 1))
            [ "$good" -lt "$need" ] || return 0
        else
            good=0
        fi
        last="$f"
        sleep 1
        i=$((i + 1))
    done
    return 1
}

# Guarded mode: bring dji_glasses back with the input guard only once the
# Analog stream is healthy. A Sparrow2 reset is refused while the UI is bound,
# so the startup reset-and-retry must have finished before this point.
# A live dji_glasses does not disturb an established stream (2026-12-13).
# The session starts exactly like a legacy one (renderer up, UI stopped) and
# any failure leaves it that way. n3_analog_disp turns guarded on its own once
# the lease and the menu guard's acknowledgement match.
session_live() {
    receiver_expected && disp_running && [ ! -e "$RUN_DIR/disp_stop" ]
}

# Called with the recovery lock held, once the stream is healthy. If the
# session ended meanwhile, recovery owns the UI: leave it alone.
guarded_attach() {
    [ "${GUARD_WANTED:-0}" = 1 ] || return 0
    session_live || return 0
    if glasses_up_menu && guard_enter 100 && cmp -s "$LEASE" "$ACK" && session_live; then
        echo "Analog: guarded UI attached"
        services_repause "after guarded attach"
        return 0
    fi
    session_live || return 0
    echo "Analog: guarded attach failed; UI stays stopped"
    guard_leave
    wait_glasses_stopped
}

# Guarded reset handoff (s2_sdr_daemon run_rf_switch). The daemon never resets
# Sparrow2 under a bound UI; it creates guard_reset instead. Take the UI down
# under the recovery lock, keeping the renderer running (guard_handoff tells it
# the guard loss is expected), let the daemon's next recovery attempt reset the
# radio, then re-attach once the stream is healthy again.
guard_reset_watch() {
    while session_live; do
        if [ -e "$RUN_DIR/guard_reset" ]; then
            flock -x 9 || return 1
            if session_live; then
                echo "Analog: daemon needs a Sparrow2 reset; taking the guarded UI down"
                : > "$RUN_DIR/guard_handoff"
                guard_leave
                wait_glasses_stopped || echo "WARN: dji_glasses did not stop for the reset" >&2
            fi
            rm -f "$RUN_DIR/guard_reset"
            flock -u 9
            if ! stream_healthy 4 0; then
                rm -f "$RUN_DIR/guard_handoff"
                return 0
            fi
            flock -x 9 || return 1
            guarded_attach
            rm -f "$RUN_DIR/guard_handoff"
            flock -u 9
        fi
        sleep 1
    done
    rm -f "$RUN_DIR/guard_handoff"
}

# Run beside the renderer. The wait for a healthy stream has no time limit
# and holds no lock, so a stop (PC, menu or renderer exit) is never delayed;
# only the UI start and guard entry run under the recovery lock.
attach_guard_async() {
    [ "${GUARD_WANTED:-0}" = 1 ] || return 0
    # A fresh shell, not a ( ... ) & subshell: mksh keeps saved copies of the
    # caller's stdout in a subshell (fds 12/13 -> adb's output pipe on
    # 2026-12-14), and this watcher lives for the whole session, so `start`
    # would never return. exec drops those close-on-exec copies.
    nohup /system/bin/sh "$ANALOG_HOME/n3_analog_launcher.sh" guard-watch "$cmd" \
        </dev/null >"$RUN_DIR/guard_attach.log" 2>&1 &
}

# Body of the detached watcher started by attach_guard_async.
guard_watch_main() {
    echo "Analog: waiting for a healthy stream before attaching the UI"
    stream_healthy 4 0 || { echo "Analog: session ended before the stream was healthy"; return 0; }
    flock -x 9 || return 1
    guarded_attach
    flock -u 9
    # dji_glasses can re-enable them a few seconds into its start-up as well.
    # Under the recovery lock, so it can never undo a concurrent stop's restore.
    if [ -f "$LEASE" ]; then
        sleep 5
        flock -x 9 || return 1
        ! session_live || services_repause "5 s after guarded attach"
        flock -u 9
    fi
    guard_reset_watch
} 9< "$RUN_DIR"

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
        echo "dji_glasses bound ${age}s ago; settling $((GLASSES_SETTLE_SEC - age))s before stopping it"
        sleep $((GLASSES_SETTLE_SEC - age))
    fi
    return 0
}

wait_glasses_stopped() {
    rm -f "$RUN_DIR/glasses_start"   # a pending UI request must not undo this stop
    wait_glasses_settled
    setprop dji.glasses_service 0
    # If custom LD_PRELOAD dji_glasses is running (via helper or cold-boot supervisor), signal stop!
    if [ -f "$RUN_DIR/menu_helper.pid" ] || { [ "$cmd" != start-menu ] && [ "$cmd" != synth-menu ] && [ -f "$RUN_DIR/menu_supervisor.pid" ]; }; then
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
    echo "WARN: dji_glasses not stopped after 6 s (init.svc=$st, 0x1c00 sockets=$mb)" >&2
    return 1
}

hook_live() {
    timeout 3 "$USB3_CTL" ping >/dev/null 2>&1
}
# match, other or absent: is the radio on the bus the one s2_rf_switch.sh hooked?
hook_mark() {
    /system/bin/sh "$ANALOG_HOME/s2_rf_switch.sh" hook-mark 2>/dev/null
}

# DJI's player service can freeze while it lets go of a dji_glasses that was just stopped: it waits for
# its own lock, and DJI's album plays nothing until a restart (1 of 15 stops, goggles, 2026-12-27).
# Restart it while the UI is down. Never under the Analog picture (disp.pid). Same in n3_menu_supervisor.sh.
media_player_refresh() {
    [ "$(getprop ro.product.device)" = e3t_zv300 ] || return 0
    [ "$(getprop init.svc.dji_media_player)" = running ] || return 0
    [ "$(grep -c 0x1c00 /proc/net/unix)" = 0 ] && [ ! -f "$RUN_DIR/disp.pid" ] || return 0
    setprop dji.media_player 0
    tries=0
    while [ "$(getprop init.svc.dji_media_player)" != stopped ] && [ "$tries" -lt 20 ]; do
        sleep 0.1
        tries=$((tries + 1))
    done
    setprop dji.media_player 1
    tries=0
    while [ "$(getprop init.svc.dji_media_player)" != running ] && [ "$tries" -lt 20 ]; do
        sleep 0.1
        tries=$((tries + 1))
    done
    return 0
}

# Start dji_glasses with the menu library at most once, under the same
# O_EXCL lock as n3_menu_supervisor.sh, and wait for its 0x1c00 socket.
LAUNCH_LOCK="$RUN_DIR/glasses_launch.lock"
glasses_up_menu() {
    [ "$(grep -c 0x1c00 /proc/net/unix)" = 1 ] && return 0
    [ -f /vendor/mod_n3_menu.so ] && [ ! -f "$RUN_DIR/no_menu" ] || return 1
    case "$CUR_CTX" in
        *start_dji_system*|*dji_services*)
            boot="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
            now="$(date +%s 2>/dev/null || echo 0)"
            if (set -C; echo "$boot $now" > "$LAUNCH_LOCK") 2>/dev/null; then
                if [ "$(grep -c 0x1c00 /proc/net/unix)" = 0 ] && wait_rf_switch_lock; then
                    setprop dji.glasses_service 0
                    media_player_refresh
                    LD_PRELOAD=/vendor/mod_n3_menu.so /system/bin/dji_glasses -g -f \
                        >/data/dji/glasses_menu.log 2>&1 </dev/null &
                fi
                launched=1
            else
                launched=0
            fi
            ;;
        *)
            # A supervisor running start-menu/synth-menu is blocked on us.
            if [ -f "$RUN_DIR/menu_helper.pid" ] ||
               { [ "$cmd" != start-menu ] && [ "$cmd" != synth-menu ] && [ -f "$RUN_DIR/menu_supervisor.pid" ]; }; then
                echo 1 > "$RUN_DIR/glasses_start"
            else
                return 1
            fi
            launched=0
            ;;
    esac
    i=0
    while [ "$i" -lt 60 ]; do
        if [ "$(grep -c 0x1c00 /proc/net/unix)" = 1 ]; then
            [ "$launched" -eq 0 ] || rm -f "$LAUNCH_LOCK"
            note_glasses_bound
            return 0
        fi
        sleep 0.2
        i=$((i + 1))
    done
    [ "$launched" -eq 0 ] || rm -f "$LAUNCH_LOCK"
    rm -f "$RUN_DIR/glasses_start"
    echo "WARN: dji_glasses with the menu did not bind 0x1c00 within 12 s" >&2
    return 1
}

# A lock dir is stale when it was left by another boot, its owner pid is dead,
# or it has had no owner pid for 30 s. An empty pid alone is NOT stale: the
# owner may be between mkdir and writing it (audit P0-8).
lockdir_stale() {
    ld="$1"
    [ -d "$ld" ] || return 1
    ob="$(cat "$ld/boot_id" 2>/dev/null || true)"
    op="$(cat "$ld/pid" 2>/dev/null || true)"
    [ -n "$ob" ] && [ "$ob" != "$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)" ] && return 0
    if [ -n "$op" ]; then
        # su may not signal a start_dji_system process, but then it is alive.
        why="$(kill -0 "$op" 2>&1)" && return 1
        case "$why" in *denied*|*permitted*) return 1 ;; esac
        return 0
    fi
    age=$(( $(date +%s) - $(stat -c %Y "$ld" 2>/dev/null || date +%s) ))
    [ "$age" -ge 30 ]
}

wait_rf_switch_lock() {
    # Wait up to 30s if another s2_rf_switch.sh (e.g. an in-flight setup/revert) holds the lock
    w=0
    while [ -d "$RUN_DIR/rf-switch.lock" ] && [ "$w" -lt 150 ]; do
        if lockdir_stale "$RUN_DIR/rf-switch.lock"; then
            rm -rf "$RUN_DIR/rf-switch.lock" 2>/dev/null
            return 0
        fi
        sleep 0.2
        w=$((w + 1))
    done
    if [ -d "$RUN_DIR/rf-switch.lock" ]; then
        echo "WARN: rf-switch.lock still held by pid $(cat "$RUN_DIR/rf-switch.lock/pid" 2>/dev/null) after 30 s" >&2
        return 1
    fi
    return 0
}

# One Analog start or stop at a time (PC and Settings > Analog can ask together).
# A start holds it from the "already active" check until the session is launched, a stop
# for its whole recovery. Both reset Sparrow2, and a stop then starts the UI.
START_LOCK="$RUN_DIR/start.lock"
START_LOCK_HELD=0
start_lock_take() {
    mkdir "$START_LOCK" 2>/dev/null || return 1
    cat /proc/sys/kernel/random/boot_id > "$START_LOCK/boot_id.tmp" 2>/dev/null &&
        mv -f "$START_LOCK/boot_id.tmp" "$START_LOCK/boot_id"
    echo "$$" > "$START_LOCK/pid.tmp" && mv -f "$START_LOCK/pid.tmp" "$START_LOCK/pid"
    START_LOCK_HELD=1
}
start_lock_acquire() {
    start_lock_take && return 0
    if lockdir_stale "$START_LOCK"; then
        rm -rf "$START_LOCK" 2>/dev/null
        start_lock_take && return 0
    fi
    return 1
}
# $1 = start: wait for a stop to finish, but not for another start.
# $1 = stop: wait for either.
start_lock_wait() {
    w=0
    unmarked=0
    while ! start_lock_acquire; do
        # A lock without the mark is another start only if it stays so for three looks: a stop
        # marks it just after taking it, and may release it between our attempt and this look.
        if [ "$1" = stop ] || [ -e "$START_LOCK/stop" ] || [ ! -d "$START_LOCK" ]; then
            unmarked=0
        else
            unmarked=$((unmarked + 1))
            [ "$unmarked" -lt 3 ] || return 1
        fi
        [ "$w" -lt 375 ] || return 1
        sleep 0.2
        w=$((w + 1))
    done
    [ "$1" != stop ] || : > "$START_LOCK/stop"
}
start_lock_release() {
    [ "$START_LOCK_HELD" = 1 ] || return 0
    [ "$(cat "$START_LOCK/pid" 2>/dev/null)" = "$$" ] && rm -rf "$START_LOCK" 2>/dev/null
    START_LOCK_HELD=0
}

# The daemon creates sdr_daemon.ready once it has recorded where analog.cmd
# ends; anything appended after that is read. A fixed sleep lost the first
# set-mode whenever the daemon started slower than it (audit: 0.8 s race).
# The goggles' toybox grep stops at the first NUL of a line, so grepping the ELF
# directly never matches and every start looked like an old daemon (bench, 2026-12-14).
daemon_has_ready_marker() { tr '\0' '\n' <"$DAEMON_BIN" 2>/dev/null | grep -q "sdr_daemon.ready"; }

# $1: bg (detached from this shell), fg, or fg once more in a running session: resume, or again if that had no
# picture yet; then $5 is its set-bw value or empty.
# $2..$4: band, channel, MHz.
start_daemon_and_tune() {
    rm -f "$RUN_DIR/sdr_daemon.ready"
    RX_PID=
    # Logs are appended to (>>): every process writes at the end, whoever opened the file, and none over the others.
    if [ "$1" = bg ]; then
        # This shell ends before the receiver, so a small one waits for it and logs how it ended. The paths go in as
        # variables: pkill -f must find the receiver, not that shell.
        rm -f "$RUN_DIR/sdr_daemon.pid"
        ODJI_RX="$DAEMON_BIN" ODJI_RX_PID="$RUN_DIR/sdr_daemon.pid" nohup /system/bin/sh -c '
            "$ODJI_RX" &
            echo "$!" > "$ODJI_RX_PID"
            wait "$!"
            rc=$?
            sig=
            [ "$rc" -le 128 ] || sig=" (signal $((rc - 128)))"
            echo "[launcher] The receiver ended, rc=$rc$sig"' </dev/null >>"$RUN_DIR/sdr_daemon.log" 2>&1 &
        i=0
        while [ ! -s "$RUN_DIR/sdr_daemon.pid" ] && [ "$i" -lt 20 ]; do
            sleep 0.1
            i=$((i + 1))
        done
    else
        rx_resume=
        [ "$1" != resume ] || rx_resume=--resume
        # Without the recovery lock of a restart: the receiver would keep it for as long as it lives.
        "$DAEMON_BIN" $rx_resume 9<&- >>"$RUN_DIR/sdr_daemon.log" 2>&1 &
        RX_PID="$!"
        echo "$RX_PID" > "$RUN_DIR/sdr_daemon.pid"
    fi
    if daemon_has_ready_marker; then
        # The marker goes down right after the daemon snapshots analog.cmd, before
        # any USB work, so this normally ends within a few hundred ms.
        i=0
        while [ ! -e "$RUN_DIR/sdr_daemon.ready" ] && [ "$i" -lt 100 ]; do
            daemon_running || break
            sleep 0.1
            i=$((i + 1))
        done
        [ -e "$RUN_DIR/sdr_daemon.ready" ] || echo "WARN: s2_sdr_daemon not ready after ${i}00 ms; sending set-mode anyway" >&2
    else
        # A daemon from before the marker never writes it. Menu sessions run
        # /vendor/odji_s2_sdr_daemon (dji_services cannot exec /data), so a
        # /vendor copy older than this launcher waited out the full 10 s
        # (flight, 2026-12-14). It snapshots analog.cmd at once; keep its old wait.
        echo "WARN: $DAEMON_BIN predates sdr_daemon.ready; reinstall the native menu so /vendor matches this launcher" >&2
        sleep 0.8
    fi
    [ -z "${5:-}" ] || echo "set-bw $5" >> "$RUN_DIR/analog.cmd"
    echo "set-mode analog band $2 ch $3 freq $4" >> "$RUN_DIR/analog.cmd"
}

ensure_sparrow2_hook() {
    # A stock radio never answers: asking it only costs the ping timeout.
    if [ "$(hook_mark)" = match ] && hook_live; then
        return 0
    fi
    wait_rf_switch_lock
    /system/bin/sh "$ANALOG_HOME/s2_rf_switch.sh" setup
}

restore_glasses_ui() {
    guard_leave || return 1
    [ "$(grep -c 0x1c00 /proc/net/unix)" != 1 ] || return 0
    glasses_up_menu && return 0
    # No menu helper answered: fall back to the stock UI.
    media_player_refresh
    setprop dji.glasses_service 1
}

# A signal during recovery used to run the caller's trap, which calls do_recover
# again: the new call blocks on flock -x 9 while this same shell holds the lock
# from the first, so recovery never finished. Ignore INT/TERM/HUP while it runs,
# then put the default action back (every caller either had the default or exits
# right after).
do_recover() {
    trap '' INT TERM HUP
    do_recover_locked "$@"
    recover_rc=$?
    trap - INT TERM HUP
    return "$recover_rc"
}

do_recover_locked() {
    # Canonical single-owner recovery state machine:
    #   TEARDOWN_DAEMONS (DVFS + display + SDR daemon) -> RESTORE_SPARROW2 -> VERIFY_UI (0x1c00)
    no_ui=0
    force_revert=0
    for arg in "$@"; do
        case "$arg" in
            --no-ui) no_ui=1 ;;
            --revert) force_revert=1 ;;
        esac
    done
    # The detached display watcher and a PC Stop can arrive together.
    # Only one of them may reset RF or restart the UI.
    flock -x 9 || return 1
    rc=0
    if daemon_running || [ -f "$GFSK_MARK" ] || [ -d "$RUN_DIR/rf-switch.lock" ]; then
        force_revert=1
    fi
    stop_daemons
    # sys_perf_log and the media server never touch Sparrow2: restore them
    # before anything that can fail or take long, so no exit path leaves
    # them paused.
    bg_services_restore
    if ! wait_rf_switch_lock; then
        echo "WARN: a radio switch is still running; DJI UI left stopped" >&2
        gfsk_restore || true
        flock -u 9
        return 1
    fi
    # A successful 'restore' command can leave the RAM image responding to ping.
    if [ "$force_revert" -eq 1 ] || hook_live; then
        # Never reset Sparrow2 under a live dji_glasses (AGENT_KT rule 6).
        guard_leave || rc=1
        if wait_glasses_stopped; then
            /system/bin/sh "$ANALOG_HOME/s2_rf_switch.sh" revert || rc=1
            # Skip the ping only when another device is on the bus than the one
            # that was hooked: the reset went through. The first check above
            # always pings, so a hooked radio is never left behind.
            if [ "$(hook_mark)" != other ] && hook_live; then
                echo "ERROR: Analog receiver still active after revert" >&2
                rc=1
            fi
            [ "$(getprop init.svc.dji_sdrs_agent)" = running ] || rc=1
        else
            echo "ERROR: dji_glasses did not stop; Sparrow2 left as is. Reboot restores stock RF." >&2
            rc=1
        fi
    fi
    gfsk_restore || rc=1
    bg_services_restore
    [ ! -e "$MEDIA_MARK" ] && [ ! -e "$PERF_MARK" ] && [ ! -e "$GFSK_MARK" ] || rc=1
    if [ "$no_ui" -eq 1 ]; then
        guard_leave || rc=1
    else
        restore_glasses_ui || rc=1
        i=0
        while [ "$i" -lt 25 ]; do
            [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" != "0" ] && break
            sleep 0.2
            i=$((i + 1))
        done
        if [ "$(grep -c 0x1c00 /proc/net/unix)" = 1 ]; then note_glasses_bound; else rc=1; fi
    fi
    flock -u 9
    return "$rc"
} 9< "$RUN_DIR"

# A session started from Settings > Analog runs inside the menu supervisor, after a
# power-on as start_dji_system: su can neither see nor stop its processes. A stop from
# the PC used to run the recovery beside it, and reported a failure (or success too
# early) while the session was still cleaning up. Ask the session to end instead and
# wait until its supervisor has put the UI back. n3_menu_supervisor.sh owns the marker.
MENU_SESSION="$RUN_DIR/menu_session"
ui_sockets() {
    grep -c 0x1c00 /proc/net/unix 2>/dev/null
}
# Returns 2 when Settings > Analog has started a new session since: its markers and its radio
# are not a failed clean-up. On 2026-12-16 a stop took them for one and reset the radio
# while that session was resetting it too.
menu_session_live() {
    mark_is_ours "$MENU_SESSION" && [ -e "$DISP_PID" ]
}
end_menu_session() {
    echo "Analog: asking the menu session to end"
    t=0
    while [ -e "$MENU_SESSION" ] && [ "$t" -lt 300 ]; do
        # prepare_live drops an older disp_stop: ask only once the renderer is up.
        [ ! -e "$DISP_PID" ] || : > "$RUN_DIR/disp_stop"
        sleep 0.2
        t=$((t + 1))
    done
    rm -f "$RUN_DIR/disp_stop"
    if [ -e "$MENU_SESSION" ]; then
        rm -f "$MENU_SESSION"
        echo "WARN: the menu session did not end within 60 s; recovering from here" >&2
        return 1
    fi
    t=0
    while [ "$(ui_sockets)" != 1 ] && [ "$t" -lt 75 ]; do
        mark_is_ours "$MENU_SESSION" && return 2
        sleep 0.2
        t=$((t + 1))
    done
    [ "$(ui_sockets)" = 1 ] && ! hook_live &&
        [ ! -e "$GFSK_MARK" ] && [ ! -e "$PERF_MARK" ] && [ ! -e "$MEDIA_MARK" ] && return 0
    mark_is_ours "$MENU_SESSION" && return 2
    return 1
}

# The head tracking reader switches DJI's orientation stream off when it sees head_stop, and head_on goes with the
# answer. Analog never fails for it: the reader and n3_menu_supervisor.sh go on trying.
end_head_reader() {
    [ -e "$RUN_DIR/head_on" ] || return 0
    # A restart ends the stream, so a marker of an earlier boot is only a file; the supervisor clears it. The number
    # comes last: without it the marker is not whole and may be of this boot.
    boot="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
    rb=""; rp=""
    read rb rp 2>/dev/null < "$RUN_DIR/head_on"
    [ -z "$boot" ] || [ -z "$rp" ] || [ "$rb" = "$boot" ] || return 0
    echo 1 2>/dev/null > "$RUN_DIR/head_stop"
    i=0
    while [ -e "$RUN_DIR/head_on" ] && [ "$i" -lt 25 ]; do
        sleep 0.2
        i=$((i + 1))
    done
    rm -f "$RUN_DIR/head_stop"
    [ ! -e "$RUN_DIR/head_on" ] || echo "WARN: head tracking did not stop within 5 s; Analog starts anyway" >&2
    return 0
}

do_stop() {
    do_recover "$@" || { echo "ERROR: Analog recovery incomplete"; return 1; }
    echo "ANALOG_STOPPED"
}

cmd="$1"
shift 2>/dev/null || true
case "$cmd" in
    start|start-menu|synth|synth-menu|scan)
        # Exit 3: the radio and the UI belong to someone else; the supervisor leaves both alone.
        if ! start_lock_wait start; then
            echo "ERROR: another Analog start is in progress"
            exit 3
        fi
        trap 'start_lock_release' EXIT
        if disp_running || daemon_running || pgrep -x n3_avc >/dev/null 2>&1; then
            echo "ERROR: Analog session already active"
            exit 3
        fi
        # A session started from Settings > Analog runs as start_dji_system, where su cannot
        # see its processes. Its markers are not a failed clean-up: do_recover below would
        # reset the radio under it. start-menu and synth-menu are that session's own start
        # (n3_menu_supervisor.sh writes MENU_SESSION just before it runs them).
        case "$cmd" in
            start|synth|scan)
                if mark_is_ours "$MENU_SESSION"; then
                    echo "ERROR: Analog session already active"
                    exit 3
                fi
                ;;
        esac
        end_head_reader
        if [ -e "$GFSK_MARK" ] || [ -e "$PERF_MARK" ] || [ -e "$MEDIA_MARK" ] || [ -e "$LEASE" ] || [ -e "$ACK" ]; then
            do_recover || exit 1
        fi
        check_vendor_stamp || true
        ;;
esac

case "$cmd" in
    start)
        BAND="${1:-R}"
        CH="${2:-5}"
        FREQ="${3:-5806}"
        DUR="${4:-0}"
        sync_runtime
        keep_old_logs
        trap 'trap "" INT TERM HUP; do_stop --revert; exit 130' INT TERM HUP
        if ! prepare_live; then
            echo "ERROR: Analog preparation failed"
            do_stop --revert
            exit 1
        fi
        rm -f "$RUN_DIR/sdr-shm.bin" "$RUN_DIR/analog.cmd" "$RUN_DIR/analog.status" "$RUN_DIR/rx_state.tmp" "$RUN_DIR/disp_stop" "$RUN_DIR/rx_state"
        echo "$$" > "$RUN_DIR/session.gen"
        start_daemon_and_tune bg "$BAND" "$CH" "$FREQ"
        if [ "$DUR" -gt 0 ] 2>/dev/null; then
            trap 'trap "" INT TERM HUP; do_stop; exit 130' INT TERM HUP
            attach_guard_async
            start_lock_release
            "$DISP_BIN" --shm "$RUN_DIR/sdr-shm.bin" --band "$BAND" --ch "$CH" --duration "$DUR" >>"$RUN_DIR/analog_disp.log" 2>&1 &
            echo "$!" > "$DISP_PID"
            wait "$!"
            trap - INT TERM HUP
            do_stop
            rm -f "$ANALOG_HOME/boot_analog"   # a timed bench run is no session to start again at boot
        else
            # Supervised background session with all stdio detached so `adb shell` returns immediately!
            nohup /system/bin/sh -c '"$1" --shm "$2" --band "$3" --ch "$4" >>"$5" 2>&1 & echo "$!" > "$7"; wait "$!"; /system/bin/sh "$6" stop --after-exit "$8" >/dev/null 2>&1' _ \
                "$DISP_BIN" "$RUN_DIR/sdr-shm.bin" "$BAND" "$CH" "$RUN_DIR/analog_disp.log" "$ANALOG_HOME/n3_analog_launcher.sh" "$DISP_PID" "$$" \
                </dev/null >/dev/null 2>&1 &
            attach_guard_async
            start_lock_release
            # Verify both display process and SHM came online before reporting success.
            # Allow up to 45s while s2_sdr_daemon or rf-switch recovery is still active.
            ok=0
            i=0
            while [ "$i" -lt 225 ]; do
                if disp_running && [ -s "$RUN_DIR/sdr-shm.bin" ]; then
                    ok=1
                    break
                fi
                if ! disp_running && [ "$i" -gt 4 ]; then
                    break
                fi
                if [ "$i" -ge 25 ] && ! daemon_running && [ ! -d "$RUN_DIR/rf-switch.lock" ]; then
                    break
                fi
                sleep 0.2
                i=$((i + 1))
            done
            if [ "$ok" -eq 1 ]; then
                # The detached renderer supervisor invokes stop even after
                # a crash. Cover a renderer that exited during startup checks.
                if ! disp_running; then
                    trap - INT TERM HUP
                    do_recover
                    echo "ERROR: Analog renderer exited during startup"
                    exit 1
                fi
                trap - INT TERM HUP
                echo "ANALOG_STARTED band=$BAND ch=$CH freq=$FREQ"
            else
                echo "ERROR: Analog renderer failed to start:"
                tail -n 10 "$RUN_DIR/analog_disp.log" 2>/dev/null
                tail -n 10 "$RUN_DIR/sdr_daemon.log" 2>/dev/null
                trap - INT TERM HUP
                # The detached watcher may have finished recovery already.
                # Recheck the daemon, markers and ping under the same lock.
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
        keep_old_logs
        # The signal can come while media_watch or receiver_restart holds the recovery lock, which do_recover needs.
        trap 'trap "" INT TERM HUP; flock -u 9 2>/dev/null; do_recover --no-ui; exit 130' INT TERM HUP
        if ! prepare_live; then
            echo "ERROR: Analog preparation failed"
            do_recover --no-ui
            exit 1
        fi
        rm -f "$RUN_DIR/sdr-shm.bin" "$RUN_DIR/analog.cmd" "$RUN_DIR/analog.status" "$RUN_DIR/rx_state.tmp" "$RUN_DIR/disp_stop" "$RUN_DIR/rx_state"
        echo "$$" > "$RUN_DIR/session.gen"
        start_daemon_and_tune fg "$BAND" "$CH" "$FREQ"
        # Before anybody asks: the guard's watcher and the renderer take no file for "nobody starts it again".
        # A write that fails is tried again by receiver_health.
        [ -z "$RX_PID" ] || rx_state_set watched || RX_WATCHED_SET=0
        attach_guard_async
        start_lock_release
        "$DISP_BIN" --shm "$RUN_DIR/sdr-shm.bin" --band "$BAND" --ch "$CH" >>"$RUN_DIR/analog_disp.log" 2>&1 &
        echo "$!" > "$DISP_PID"
        wait_renderer "$!"
        trap - INT TERM HUP
        do_recover --no-ui || exit 1
        echo "ANALOG_MENU_SESSION_ENDED"
        ;;
    stop)
        ended=1
        keep_mark=0
        if mark_is_ours "$MENU_SESSION"; then
            end_menu_session
            ended=$?
        fi
        if [ "$ended" = 0 ]; then
            echo "ANALOG_STOPPED"
        elif [ "$ended" = 2 ]; then
            echo "ANALOG_RESTARTED"
            keep_mark=1
        else
            trap 'start_lock_release' EXIT
            start_lock_wait stop || echo "WARN: another start or stop is still running; recovering anyway" >&2
            if [ "${1:-}" = --after-exit ] && [ -n "${2:-}" ] &&
               [ "$(cat "$RUN_DIR/session.gen" 2>/dev/null)" != "$2" ]; then
                echo "ANALOG_RESTARTED"   # a newer start owns radio and UI (34.6)
                keep_mark=1
            else
                do_stop
            fi
        fi
        # Stopped on purpose (the PC app, adb): the next boot starts in DJI's picture (Start in Analog). Removed once
        # the renderer is gone, so it cannot make the marker again; a newer session keeps its own.
        [ "$keep_mark" = 1 ] || rm -f "$ANALOG_HOME/boot_analog"
        ;;
    recover)
        do_recover "$@" || exit 1
        echo "ANALOG_RECOVERED"
        ;;
    guard-watch)
        # Started only by attach_guard_async, for a session prepare_live judged guard-eligible.
        GUARD_WANTED=1
        cmd="${1:-start}"
        guard_watch_main
        ;;
    cleanup-stale)
        # Markers carry "<boot_id>:<pid>"; these restores only drop markers of
        # other boots, because a reboot already restarted those services.
        boot="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
        [ -n "$boot" ] || exit 1
        for m in "$GFSK_MARK" "$PERF_MARK" "$MEDIA_MARK" "$LEASE" "$ACK" "$MENU_SESSION"; do
            [ -e "$m" ] || continue
            owner="$(cat "$m" 2>/dev/null)"
            [ "${owner%%:*}" = "$boot" ] || { rm -f "$m"; echo "Removed stale ${m##*/}"; }
        done
        for lock in "$LAUNCH_LOCK" "$RUN_DIR/menu_helper.lock"; do
            [ -e "$lock" ] || continue
            read lb _rest < "$lock" 2>/dev/null
            [ "$lb" = "$boot" ] || { rm -f "$lock"; echo "Removed stale ${lock##*/}"; }
        done
        echo "STALE_CLEANUP_DONE"
        ;;
    tune)
        BAND="${1:-R}"
        CH="${2:-5}"
        FREQ="${3:-5806}"
        # After a power-on su cannot see the receiver of a session started on the goggles.
        if ! daemon_running && ! menu_session_live; then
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
        trap 'trap "" EXIT INT TERM; restore_glasses_ui; start_lock_release' EXIT INT TERM
        guard_enter || wait_glasses_stopped || { echo "ERROR: dji_glasses did not stop in time"; exit 1; }
        "$DISP_BIN" --synth-test --duration "$DUR" 2>&1
        echo "SYNTH_DONE"
        ;;
    synth-menu)
        # Foreground synthetic color bars called by n3_menu_supervisor.sh (supervisor owns UI restore)
        DUR="${1:-6}"
        sync_runtime
        stop_daemons
        guard_enter || wait_glasses_stopped || { echo "ERROR: dji_glasses did not stop in time"; exit 1; }
        "$DISP_BIN" --synth-test --duration "$DUR" 2>&1
        guard_leave
        echo "SYNTH_MENU_DONE"
        ;;
    scan)
        sync_runtime
        stop_daemons
        trap 'trap "" INT TERM HUP; do_recover --revert; exit 130' INT TERM HUP
        gfsk_pause
        if [ "$(hook_mark)" != match ] || ! hook_live; then
            wait_glasses_stopped || { echo "ERROR: dji_glasses did not stop in time"; do_recover --revert; exit 1; }
        fi
        ensure_sparrow2_hook || { echo "ERROR: Sparrow2 volatile bring-up failed"; do_recover --revert; exit 1; }
        # USB3_CTL follows CUR_CTX above: the bundle copy in /data/dji/analog for su, /vendor in the UI context.
        "$USB3_CTL" bw 4 >/dev/null 2>&1
        for pair in "R1:5658:0x09a8" "R2:5695:0x09cd" "R3:5732:0x09f2" "R4:5769:0x0a17" "R5:5806:0x0a3c" "R6:5843:0x0a61" "R7:5880:0x0a86" "R8:5917:0x0aab"; do
            ch="${pair%%:*}"
            rest="${pair#*:}"
            mhz="${rest%%:*}"
            nf="${rest#*:}"
            line="$("$USB3_CTL" scan "$nf" 2>&1 | head -n 1)"
            echo "$ch $mhz $line"
        done
        trap - INT TERM HUP
        do_recover --revert || exit 1
        ;;
    status)
        sp_ok="NO"
        "$USB3_CTL" ping >/dev/null 2>&1 && sp_ok="YES"
        disp_ok="NO"
        disp_running && disp_ok="YES"
        echo "sparrow2_hook=$sp_ok"
        echo "analog_disp=$disp_ok"
        echo "vendor_stamp=$(vendor_stamp_state)"
        [ ! -f "$RUN_DIR/avc.status" ] || cat "$RUN_DIR/avc.status"
        [ -f "$RUN_DIR/analog.status" ] && cat "$RUN_DIR/analog.status"
        ;;
    *)
        echo "Usage: $0 <start|stop|tune|synth|scan|status>"
        exit 1
        ;;
esac
