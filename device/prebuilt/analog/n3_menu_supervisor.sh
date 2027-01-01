#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# n3_menu_supervisor.sh — Supervises native Settings > Analog menu trigger
# and bridges Settings > Analog > Launch Analog <-> Sparrow2 Analog FPV.
#
# Two-context SELinux-clean architecture (zero extra /vendor files):
#   1. `n3_menu_supervisor.sh helper` runs in u:r:dji_services:s0 and ONLY stops/starts
#      `LD_PRELOAD=/vendor/mod_n3_menu.so /system/bin/dji_glasses -g -f` and the head
#      tracking reader on request.
#   2. `n3_menu_supervisor.sh` (default) runs in u:r:su:s0, watches `menu_trigger`,
#      runs the launcher with a guarded UI when available, and asks the
#      helper to restart the menu only when the UI is no longer bound.

ANALOG_HOME="/data/dji/analog"
RUN_DIR="/data/local/tmp/odji"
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

# DJI's player service can freeze while it lets go of a dji_glasses that was just stopped: it waits for
# its own lock, and DJI's album plays nothing until a restart (1 of 15 stops, goggles, 2026-12-27).
# Restart it while the UI is down. Never under the Analog picture (disp.pid). Same in n3_analog_launcher.sh.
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

launch_glasses_with_menu() {
    MENU_PRELOADED=0
    if [ -f "$NO_MENU" ] || [ ! -f /vendor/mod_n3_menu.so ]; then
        media_player_refresh
        setprop dji.glasses_service 1
        return
    fi
    stop_glasses_clean
    media_player_refresh
    ctx="$(cat /proc/self/attr/current 2>/dev/null || true)"
    case "$ctx" in
        *start_dji_system*|*dji_services*)
            LD_PRELOAD=/vendor/mod_n3_menu.so /system/bin/dji_glasses -g -f >/data/dji/glasses_menu.log 2>&1 &
            MENU_PRELOADED=1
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
    while [ -d "$RUN_DIR/rf-switch.lock" ] &&
          [ "$(cat "$RUN_DIR/rf-switch.lock/boot_id" 2>/dev/null)" = "$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)" ]; do
        [ "$i" != 0 ] || log "Radio reset in progress; dji_glasses waits for it"
        if [ "$i" -ge 600 ]; then
            log "Radio switch still running after 120 s; not starting dji_glasses"
            return 1
        fi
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
    # A refused start must not keep the launch lock: the launcher's own UI start
    # (glasses_up_menu) has no age rule for it and fails while it is there.
    wait_radio_reset || { rm -f "$LAUNCH_LOCK"; return 1; }
    launch_glasses_with_menu
    i=0
    while [ "$i" -lt 50 ] && [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" != 1 ]; do
        sleep 0.2
        i=$((i + 1))
    done
    if [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = 1 ]; then
        note_glasses_bound
    else
        # The UI did not bind: without this the goggles stay with no UI until a
        # reboot. Stop the preloaded instance this call started (never a stock one
        # init is still bringing up), then hand the UI back to init.
        log "Warning: menu UI did not bind 0x1c00 in 10 s; falling back to stock UI"
        if [ "${MENU_PRELOADED:-0}" = 1 ]; then
            pkill -x dji_glasses 2>/dev/null || true
            i=0
            while [ "$i" -lt 15 ] && pgrep -x dji_glasses >/dev/null 2>&1; do
                sleep 0.2
                i=$((i + 1))
            done
            pkill -9 -x dji_glasses 2>/dev/null || true
        fi
        setprop dji.glasses_service 1
    fi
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

# Head tracking (n3_head_rx.c). su can neither use DJI's message bus nor see the reader, so the helper looks after
# it, and after a power-on the supervisor. Shell builtins only until there is something to do: this runs in every pass.
HEAD_RX=/vendor/odji_n3_head_rx
HEAD_BOOT="$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
HEAD_PAUSE=0
HEAD_TOLD=""
# Is the reader that wrote head_on ("<boot id> <pid>") still there? /proc hides other users' processes: then the
# number alone has to do.
head_alive() {
    rb=""; rp=""; comm=""
    read rb rp 2>/dev/null < "$RUN_DIR/head_on"
    [ "$rb" = "$HEAD_BOOT" ] && kill -0 "$rp" 2>/dev/null || return 1
    [ -r "/proc/$rp/comm" ] || return 0
    read comm 2>/dev/null < "/proc/$rp/comm"
    [ "$comm" = odji_n3_head_rx ]
}
head_run() {
    # A new reader needs a moment to put its number into head_on, and a stop that cannot work must not start four
    # programs a second.
    HEAD_PAUSE=20
    # The log may belong to another user, and a shell that cannot open it would not run the reader.
    out="$RUN_DIR/head_rx.log"
    (: >> "$out") 2>/dev/null || out=/dev/null
    "$HEAD_RX" "$@" </dev/null >> "$out" 2>&1 &
}
head_tick() {
    if [ -f "$RUN_DIR/head_start" ]; then
        rm -f "$RUN_DIR/head_start"
        if [ -x "$HEAD_RX" ]; then
            log "Starting the head tracking reader"
            head_run
        else
            log "Head tracking asked for, but there is no $HEAD_RX"
        fi
    elif [ ! -f "$RUN_DIR/head_on" ] || head_alive; then
        HEAD_PAUSE=0
    elif [ "$HEAD_PAUSE" -gt 0 ]; then
        HEAD_PAUSE=$((HEAD_PAUSE - 1))
    elif [ -x "$HEAD_RX" ]; then
        # Once for each marker, not for each try.
        [ "$HEAD_TOLD" = "$rb $rp" ] || log "Head tracking was left on without a reader; stopping it"
        HEAD_TOLD="$rb $rp"
        head_run --stop
    fi
}

# ---- Role 1: dji_services helper (owns dji_glasses stop/start and the head tracking reader) ----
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
        head_tick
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
/system/bin/sh "$ANALOG_HOME/n3_analog_launcher.sh" cleanup-stale >> "$LOG" 2>&1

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

# Start in Analog: the renderer keeps the empty file $ANALOG_HOME/boot_analog while a session runs on a channel of the
# grid, and Leave Analog or the launcher's stop removes it. So it is still there after the goggles were switched off in
# Analog. With boot_analog=1 in analog.conf the cold boot then asks for a start on the channel in choice.conf, which
# the renderer saves on every change, as Settings > Analog > Start Analog would. The marker is used up first: the
# renderer makes it again only once the new session runs, so a start that fails, or ends the boot, is not tried again
# at the next one (persist.sh also skips this script after three short boots in a row).
# Such a boot skips the menu attach: the session stops DJI's UI anyway and brings it back with the menu when it ends,
# as after Start Analog. Returns 0 when it asked for the start.
BOOT_MARK="$ANALOG_HOME/boot_analog"
# A session that ended while the goggles stay on (the receiver gave up, the guard was lost, the start failed): DJI's
# picture is back, so a later power-off is not one in Analog. At a power-off DJI's UI does not come back, so the
# marker stays for the next boot.
boot_mark_drop() {
    [ -f "$BOOT_MARK" ] || return 0
    mv -f "$BOOT_MARK" "$BOOT_MARK.used" 2>/dev/null || rm -f "$BOOT_MARK"
    log "Start in Analog: $1; the next boot starts in DJI's picture"
}
# Holding BACK while the goggles start skips Start in Analog once (DJI's picture and the menu instead). The renderer
# reads the key state and needs BACK down for 0.6 s in a row, so a tap does not skip. It reads until DJI's UI has
# been up GLASSES_SETTLE_SEC, when the start could stop it anyway, and for at least BACK_WINDOW_MS: so the wait costs
# nothing. Returns 0 when BACK was held. If the buttons cannot be read, or the renderer is older than the check, it
# says so and does not skip.
BACK_WINDOW_MS=3000
BACK_WINDOW_MAX_MS=15000
back_window_ms() {
    age="$(glasses_bound_age)"
    case "$age" in ''|*[!0-9]*) echo "$BACK_WINDOW_MS"; return ;; esac
    w=$(( (GLASSES_SETTLE_SEC - age) * 1000 ))
    [ "$w" -ge "$BACK_WINDOW_MS" ] || w="$BACK_WINDOW_MS"
    [ "$w" -le "$BACK_WINDOW_MAX_MS" ] || w="$BACK_WINDOW_MAX_MS"
    echo "$w"
}
# The mode's name stands in the binary. busybox grep reads it in about 0.1 s; toybox grep stops at the first NUL,
# and tr took seconds during boot (2026-12-29).
has_back_check() {
    if command -v busybox >/dev/null 2>&1; then
        busybox grep -qaF -e '--back-held' "$1" 2>/dev/null
    else
        tr '\0' '\n' <"$1" 2>/dev/null | grep -qx -- '--back-held'
    fi
}
back_held() {
    case "$(cat /proc/self/attr/current 2>/dev/null)" in
        *":su:"*) bin="$ANALOG_HOME/n3_analog_disp" ;;
        *) bin=/vendor/odji_n3_analog_disp; [ -x "$bin" ] || bin="$ANALOG_HOME/n3_analog_disp" ;;
    esac
    # An older renderer has no such mode and would start in full: ask only one that has it.
    has_back_check "$bin" || { log "Start in Analog: renderer has no BACK check"; return 1; }
    w="$(back_window_ms)"
    log "Start in Analog: checking BACK for ${w} ms (UI up $(glasses_bound_age)s)"
    "$bin" --back-held "$w" >/dev/null 2>&1
    rc=$?
    case "$rc" in
        0) return 0 ;;
        1) log "Start in Analog: BACK not held" ;;
        2) log "Start in Analog: could not read the buttons; not checking for a held BACK" ;;
        *) log "Start in Analog: BACK check failed (rc=$rc)" ;;
    esac
    return 1
}
# choice.conf holds "<band> <channel>", both counted from 0, as mod_n3_menu.c and the renderer write it. The bands and
# frequencies are mod_n3_menu.c's k_bands and k_freqs (tests/test_start_in_analog.py keeps them equal).
boot_band() {
    case "$1" in 0) echo R ;; 1) echo F ;; 2) echo E ;; 3) echo B ;; 4) echo A ;; esac
}
boot_mhz() {
    n="$2"
    case "$1" in
        0) set -- 5658 5695 5732 5769 5806 5843 5880 5917 ;;
        1) set -- 5740 5760 5780 5800 5820 5840 5860 5880 ;;
        2) set -- 5705 5685 5665 5645 5885 5905 5925 5945 ;;
        3) set -- 5733 5752 5771 5790 5809 5828 5847 5866 ;;
        4) set -- 5865 5845 5825 5805 5785 5765 5745 5725 ;;
        *) return 1 ;;
    esac
    shift "$n"
    echo "$1"
}
boot_analog_start() {
    [ -f "$BOOT_MARK" ] || return 1
    mv -f "$BOOT_MARK" "$BOOT_MARK.used" 2>/dev/null || rm -f "$BOOT_MARK"
    # The last line counts, as in the renderer's own reading of analog.conf
    [ "$(grep '^boot_analog=' "$ANALOG_HOME/analog.conf" 2>/dev/null | tail -n 1)" = boot_analog=1 ] || return 1
    line="$(cat "$ANALOG_HOME/choice.conf" 2>/dev/null)"
    set -f; set -- $line; set +f   # split into fields, never expand a * in the file
    [ "$#" = 2 ] || { log "Start in Analog: unreadable choice.conf; not starting"; return 1; }
    case "$1" in [0-4]) ;; *) log "Start in Analog: bad band '$1' in choice.conf"; return 1 ;; esac
    case "$2" in [0-7]) ;; *) log "Start in Analog: bad channel '$2' in choice.conf"; return 1 ;; esac
    band="$(boot_band "$1")"; ch=$(( $2 + 1 )); mhz="$(boot_mhz "$1" "$2")"
    [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = 1 ] || { log "Start in Analog: UI not bound; not starting"; return 1; }
    if back_held; then log "Start in Analog: BACK held; starting in DJI's picture this time"; return 1; fi
    log "Start in Analog: switched off in Analog; starting $band$ch ($mhz MHz) again"
    echo "start $band $ch $mhz" > "$TRIGGER"
    return 0
}

# Cold boot (start_dji_system): attach the menu as soon as the stock UI has been
# up for GLASSES_SETTLE_SEC. The settle in stop_glasses_clean is the only fixed
# wait; it used to run after another 4 s sleep and from a late start point.
ctx="$(cat /proc/self/attr/current 2>/dev/null || true)"
case "$ctx" in
    *start_dji_system*)
        # Requests from before the power-on. head_on stays: head_tick clears it.
        rm -f "$RUN_DIR/head_start" "$RUN_DIR/head_stop"
        if charge_only_boot; then
            log "Charge-only boot: not attaching the Analog menu"
            [ "$(cat "$PIDFILE" 2>/dev/null)" != "$$" ] || rm -f "$PIDFILE"
            exit 0
        fi
        if [ ! -f "$NO_MENU" ] && [ -f /vendor/mod_n3_menu.so ]; then
            wait_stock_ui
            if boot_analog_start; then
                MENU_PENDING=1
            else
                log "Cold-boot attaching Settings > Analog menu (UI up $(glasses_bound_age)s)..."
                launch_glasses_with_menu_once
                log "Cold-boot menu attach done"
            fi
        else
            # No menu this boot, so no start either: the marker must not wait for a later boot with the menu.
            boot_mark_drop "no Settings > Analog menu this boot"
        fi
        ;;
esac

# Main trigger watch loop (~0% CPU)
# MENU_PENDING=1: a Start in Analog boot whose UI has not had the menu attached yet (boot_analog_start).
MENU_PENDING="${MENU_PENDING:-0}"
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
        case "$ctx" in *start_dji_system*) head_tick ;; esac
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
                if [ "$MENU_PENDING" = 1 ]; then
                    MENU_PENDING=0
                    log "Start in Analog: session ended with DJI's UI still up; attaching Settings > Analog menu"
                    launch_glasses_with_menu_once
                fi
                boot_mark_drop "session ended with DJI's UI still up"
                continue
            fi
            MENU_PENDING=0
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
                    if [ -d "$RUN_DIR/rf-switch.lock" ] &&
                       [ "$(cat "$RUN_DIR/rf-switch.lock/boot_id" 2>/dev/null)" = "$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)" ]; then
                        log "Radio switch running; helper starts the UI after it"
                    else
                        log "Warning: menu helper did not restore 0x1c00 in 5s — falling back to stock UI"
                        rm -f "$RUN_DIR/menu_helper.pid" "$CMD_START"
                        setprop dji.glasses_service 1
                    fi
                fi
            else
                launch_glasses_with_menu_once
            fi
            rm -f "$MENU_SESSION"
            if [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = 1 ]; then
                boot_mark_drop "session ended and DJI's picture is back"
            fi
        fi
    fi
    sleep 0.4
done
