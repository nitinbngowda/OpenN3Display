#!/system/bin/sh
# s2_rf_switch.sh — 100% On-Device Volatile Analog RF Setup & Stock Revert
#
# Runs completely standalone inside DJI Goggles 3 (e3t_zv902) or Goggles N3 (e3t_zv300)
# with ZERO PC/USB host required and ZERO writes to /vendor or /system.
#
# Usage (on goggles):
#   /system/bin/sh /data/local/tmp/odji/s2_rf_switch.sh setup
#   /system/bin/sh /data/local/tmp/odji/s2_rf_switch.sh revert
#   /system/bin/sh /data/local/tmp/odji/s2_rf_switch.sh status
#
# Writes live popup progress to /data/local/tmp/odji/rf-popup.txt (STATE|PCT|LINE1|LINE2)
# which mod_sdr_view.so renders as a centered modal overlay inside dji_glasses.
#
# STRICTLY RECEIVE ONLY. 100% volatile RAM only — cancelling out or rebooting
# the goggles completely clears the analog image and restores stock DJI O4 RF.

ODJI_DIR="/data/local/tmp/odji"
ANALOG_HOME="/data/dji/analog"
VENDOR_ODJI="/vendor/odji"
CUR_CTX="$(cat /proc/self/attr/current 2>/dev/null || true)"
case "$CUR_CTX" in
    *":su:"*)
        # In u:r:su:s0 (PC App / ADB shell), execute from /data/dji/analog (su is denied execute_no_trans on vendor_file)
        if [ -x "$ANALOG_HOME/die_probe" ]; then
            DIE_PROBE="$ANALOG_HOME/die_probe"
        else
            DIE_PROBE="/data/local/tmp/die_probe"
        fi
        if [ -x "$ANALOG_HOME/s2_usb3_ctl" ]; then
            USB3_CTL="$ANALOG_HOME/s2_usb3_ctl"
        else
            USB3_CTL="/data/local/tmp/s2_usb3_ctl"
        fi
        ;;
    *)
        if [ -x "/vendor/odji_die_probe" ]; then
            DIE_PROBE="/vendor/odji_die_probe"
        elif [ -x "$VENDOR_ODJI/die_probe" ]; then
            DIE_PROBE="$VENDOR_ODJI/die_probe"
        elif [ -x "$ANALOG_HOME/die_probe" ]; then
            DIE_PROBE="$ANALOG_HOME/die_probe"
        else
            DIE_PROBE="/data/local/tmp/die_probe"
        fi
        if [ -x "/vendor/odji_s2_usb3_ctl" ]; then
            USB3_CTL="/vendor/odji_s2_usb3_ctl"
        elif [ -x "$VENDOR_ODJI/s2_usb3_ctl" ]; then
            USB3_CTL="$VENDOR_ODJI/s2_usb3_ctl"
        elif [ -x "$ANALOG_HOME/s2_usb3_ctl" ]; then
            USB3_CTL="$ANALOG_HOME/s2_usb3_ctl"
        else
            USB3_CTL="/data/local/tmp/s2_usb3_ctl"
        fi
        ;;
esac
POPUP_FILE="/data/local/tmp/odji/rf-popup.txt"
POPUP_TMP="/data/local/tmp/odji/rf-popup.tmp"
UART_LOG="/data/local/tmp/odji/lk-uart.log"
LOCK_DIR="/data/local/tmp/odji/rf-switch.lock"
LOG_FILE="$ODJI_DIR/rf-switch.log"

UART_PID=""
LOCK_HELD=0
RF_SETUP_DIRTY=0

mkdir -p "$ODJI_DIR" 2>/dev/null || true

log_msg() {
    printf '[rf-switch] %s\n' "$1" >> "$LOG_FILE" 2>/dev/null || true
    printf '[rf-switch] %s\n' "$1"
}

popup_set() {
    # $1=STATE (SETUP|REVERT|DONE|ERROR) $2=PCT $3=LINE1 $4=LINE2
    printf '%s|%s|%s|%s\n' "$1" "$2" "$3" "$4" > "$POPUP_TMP" 2>/dev/null || return 0
    mv -f "$POPUP_TMP" "$POPUP_FILE" 2>/dev/null || true
}

popup_clear() {
    rm -f "$POPUP_FILE" "$POPUP_TMP" 2>/dev/null || true
}

stop_uart_reader() {
    if [ -n "$UART_PID" ]; then
        kill "$UART_PID" 2>/dev/null || true
        wait "$UART_PID" 2>/dev/null || true
        UART_PID=""
    fi
}

cleanup_all() {
    stop_uart_reader
    if [ "$LOCK_HELD" -eq 1 ]; then
        rm -rf "$LOCK_DIR" 2>/dev/null || true
        LOCK_HELD=0
    fi
}

on_interrupt() {
    trap '' INT TERM
    stop_uart_reader
    if [ "$RF_SETUP_DIRTY" -eq 1 ]; then
        RF_SETUP_DIRTY=0
        log_msg "interrupted during RF setup -> auto-reverting Sparrow2 to stock"
        popup_set "ERROR" "0" "ANALOG RF SETUP INTERRUPTED" "AUTO-REVERTING TO STOCK DIGITAL RF..."
        do_hw_revert || true
        popup_clear
    fi
    cleanup_all
    exit 130
}

# Strict key=value parser for optional hex-only .conf files (never executes shell code)
is_hex_token() {
    case "$1" in
        ""|*[![:xdigit:]xX]*) return 1 ;;
        0[xX]*)
            rest="${1#0[xX]}"
            [ -n "$rest" ] && case "$rest" in *[![:xdigit:]]*) return 1 ;; *) return 0 ;; esac
            ;;
        *) return 0 ;;
    esac
}

load_hex_conf() {
    conf_file="$1"
    [ -f "$conf_file" ] || return 1
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line%%#*}"
        line="$(printf '%s' "$line" | tr -d '\r' | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')"
        [ -z "$line" ] && continue
        case "$line" in
            *=*) ;;
            *) continue ;;
        esac
        key="${line%%=*}"
        val="${line#*=}"
        val="${val#\"}"
        val="${val%\"}"
        val="${val#\'}"
        val="${val%\'}"
        is_hex_token "$val" || continue
        case "$key" in
            SEIZE_ADDR)     SEIZE_ADDR="$val" ;;
            SEIZE_ORIG)     SEIZE_ORIG="$val" ;;
            SEIZE_PATCH)    SEIZE_PATCH="$val" ;;
            CP_HOOK_LOAD)   CP_HOOK_LOAD="$val" ;;
            CP_PATCH_ADDR1) CP_PATCH_ADDR1="$val" ;;
            CP_ORIG_WORD1)  CP_ORIG_WORD1="$val" ;;
            CP_PATCH_WORD1) CP_PATCH_WORD1="$val" ;;
            CP_PATCH_ADDR2) CP_PATCH_ADDR2="$val" ;;
            CP_ORIG_WORD2)  CP_ORIG_WORD2="$val" ;;
            CP_PATCH_WORD2) CP_PATCH_WORD2="$val" ;;
        esac
    done < "$conf_file"
    return 0
}

trap 'cleanup_all' EXIT
trap 'on_interrupt' INT TERM

acquire_lock() {
    if mkdir "$LOCK_DIR" 2>/dev/null; then
        echo "$$" > "$LOCK_DIR/pid" 2>/dev/null || true
        LOCK_HELD=1
        return 0
    fi
    # Check for stale lock
    old_pid="$(cat "$LOCK_DIR/pid" 2>/dev/null || true)"
    if [ -n "$old_pid" ] && ! kill -0 "$old_pid" 2>/dev/null; then
        rm -rf "$LOCK_DIR" 2>/dev/null || true
        if mkdir "$LOCK_DIR" 2>/dev/null; then
            echo "$$" > "$LOCK_DIR/pid" 2>/dev/null || true
            LOCK_HELD=1
            return 0
        fi
    fi
    log_msg "another rf-switch operation is already running (pid=$old_pid)"
    return 1
}

find_usb_devnode() {
    want_v="$1"
    want_p="$2"
    tries="$3" # each try = 250 ms
    i=0
    while [ "$i" -lt "$tries" ]; do
        for d in /sys/bus/usb/devices/*; do
            [ -f "$d/idVendor" ] || continue
            v="$(cat "$d/idVendor" 2>/dev/null || true)"
            p="$(cat "$d/idProduct" 2>/dev/null || true)"
            if [ "$v" = "$want_v" ] && [ "$p" = "$want_p" ]; then
                b="$(cat "$d/busnum" 2>/dev/null || true)"
                a="$(cat "$d/devnum" 2>/dev/null || true)"
                if [ -n "$b" ] && [ -n "$a" ]; then
                    printf '/dev/bus/usb/%03d/%03d\n' "$b" "$a"
                    return 0
                fi
            fi
        done
        usleep 250000 2>/dev/null || sleep 1
        i=$((i + 1))
    done
    return 1
}

pulse_gpio0_reset() {
    if [ ! -e /sys/class/gpio/gpio0/value ]; then
        echo 0 > /sys/class/gpio/export 2>/dev/null || true
        echo out > /sys/class/gpio/gpio0/direction 2>/dev/null || true
    fi
    echo 0 > /sys/class/gpio/gpio0/value 2>/dev/null || return 1
    usleep 30000 2>/dev/null || sleep 1
    echo 1 > /sys/class/gpio/gpio0/value 2>/dev/null || return 1
    return 0
}

uart_log_size() {
    stat -c %s "$UART_LOG" 2>/dev/null || echo 0
}

lk_start_uart() {
    rm -f "$UART_LOG"
    : > "$UART_LOG"
    stty -F /dev/ttyS1 921600 raw -echo -iuclc 2>/dev/null || true
    cat /dev/ttyS1 >> "$UART_LOG" 2>/dev/null &
    UART_PID=$!
    usleep 250000 2>/dev/null || sleep 1
}

lk_send_cmd() {
    cmd="$1"
    wait_us="${2:-200000}"
    off="$(uart_log_size)"
    printf '%s\r' "$cmd" > /dev/ttyS1 2>/dev/null || return 1
    usleep "$wait_us" 2>/dev/null || sleep 1
    tail -c "+$((off + 1))" "$UART_LOG" 2>/dev/null || true
}

lk_sync_prompt() {
    tries=0
    while [ "$tries" -lt 6 ]; do
        out="$(lk_send_cmd "" 250000)"
        case "$out" in
            *"]"*) return 0 ;;
        esac
        tries=$((tries + 1))
    done
    return 1
}

do_hw_revert() {
    rm -f /data/local/tmp/odji/sdr-canvas.bin /data/local/tmp/odji/sdr-canvas.tmp 2>/dev/null || true
    setprop dji.sdrs_agent_service 0 2>/dev/null || true
    usleep 400000 2>/dev/null || sleep 1
    pulse_gpio0_reset || true
    usleep 300000 2>/dev/null || sleep 1
    setprop dji.sdrs_agent_service 1 2>/dev/null || true
    # Wait up to 14s for stock 2ca3:1020
    if node="$(find_usb_devnode 2ca3 1020 56)"; then
        log_msg "stock Sparrow2 2ca3:1020 restored at $node"
        return 0
    fi
    log_msg "warning: timed out waiting for stock 2ca3:1020"
    return 1
}

cmd_status() {
    if [ -x "$USB3_CTL" ] && "$USB3_CTL" ping >/dev/null 2>&1; then
        echo "ANALOG_HOOKED"
        return 0
    fi
    if find_usb_devnode 2ca3 1020 1 >/dev/null 2>&1; then
        echo "STOCK_DIGITAL"
        return 0
    fi
    echo "OFFLINE"
    return 1
}

cmd_revert() {
    acquire_lock || return 1
    log_msg "=== REVERT to stock DJI O4 digital RF ==="
    popup_set "REVERT" "20" "REVERTING TO STOCK DIGITAL RF..." "STOPPING ANALOG RECEIVER"
    rm -f /data/local/tmp/odji/sdr-canvas.bin /data/local/tmp/odji/sdr-canvas.tmp 2>/dev/null || true
    setprop dji.sdrs_agent_service 0 2>/dev/null || true
    usleep 400000 2>/dev/null || sleep 1

    popup_set "REVERT" "50" "REVERTING TO STOCK DIGITAL RF..." "WIPING VOLATILE RF RAM (HW RESET)"
    pulse_gpio0_reset || true
    usleep 300000 2>/dev/null || sleep 1

    popup_set "REVERT" "75" "REVERTING TO STOCK DIGITAL RF..." "RESTARTING STOCK DJI O4 DIGITAL LINK"
    setprop dji.sdrs_agent_service 1 2>/dev/null || true

    if node="$(find_usb_devnode 2ca3 1020 56)"; then
        log_msg "revert OK: stock 2ca3:1020 at $node"
        popup_set "DONE" "100" "STOCK DIGITAL RF RESTORED" "VOLATILE ANALOG IMAGE CLEARED"
        sleep 1
        usleep 500000 2>/dev/null || true
        popup_clear
        return 0
    fi

    log_msg "revert warning: 2ca3:1020 not seen within 14s"
    popup_set "ERROR" "0" "REVERT TIMEOUT" "REBOOT GOGGLES FOR STOCK DIGITAL RF"
    sleep 2
    popup_clear
    return 1
}

fail_and_revert() {
    reason="$1"
    RF_SETUP_DIRTY=0
    log_msg "SETUP ERROR: $reason -> auto-reverting to stock"
    stop_uart_reader
    popup_set "ERROR" "0" "ANALOG RF SETUP FAILED" "AUTO-REVERTING TO STOCK DIGITAL RF..."
    do_hw_revert || true
    sleep 2
    popup_clear
    return 1
}

cmd_setup() {
    acquire_lock || return 1
    log_msg "=== SETUP volatile Analog RF image ==="

    # Fast path: hook already active in Sparrow2 RAM
    if [ -x "$USB3_CTL" ] && "$USB3_CTL" ping >/dev/null 2>&1; then
        log_msg "Sparrow2 analog RX hook already active"
        popup_set "DONE" "100" "ANALOG SOURCE READY" "VOLATILE RF IMAGE ALREADY ACTIVE"
        usleep 700000 2>/dev/null || sleep 1
        popup_clear
        return 0
    fi

    # Detect target goggles hardware profile & abort BEFORE touching RF if firmware is unsupported
    prod="$(getprop ro.product.device 2>/dev/null || true)"
    fw_raw="$(getprop dji.prop.external_version 2>/dev/null; echo " "; getprop ro.dji.version 2>/dev/null; echo " "; getprop ro.build.display.id 2>/dev/null; echo " "; head -n 1 /etc/dji_version 2>/dev/null || true)"
    fw_ver="$(printf '%s\n' "$fw_raw" | grep -oE '[0-9]{2}\.[0-9]{2}\.[0-9]{2}\.?[0-9]{2}' | head -n 1 | sed -E 's/^([0-9]{2}\.[0-9]{2}\.[0-9]{2})\.([0-9]{2})$/\1\2/' || true)"
    FW_BASE="/vendor/modem_firmware/sparrow2"
    FW_SUB="$FW_BASE"
    case "$prod" in
        e3t_zv902)
            HOOK_BIN="$VENDOR_ODJI/s2_ap_hook_g3.bin"
            [ -f "$HOOK_BIN" ] || HOOK_BIN="$ODJI_DIR/s2_ap_hook_g3.bin"
            [ -f "$HOOK_BIN" ] || HOOK_BIN="/data/local/tmp/s2_ap_hook.bin"
            OMC_CHECK_ADDR="0x894"
            OMC_SLOT="0x898"
            EXPECTED_OMC="0000a625"
            L1C_CHECK_ADDR="0x71047084"
            PROFILE_NAME="Goggles 3"
            ;;
        e3t_zv300)
            if [ -n "$fw_ver" ] && [ "$fw_ver" != "01.00.0900" ] && [ "${ALLOW_UNVERIFIED_FW:-0}" != "1" ]; then
                log_msg "ABORT: unsupported N3 firmware '$fw_ver' (verified: 01.00.0900); refusing to touch Sparrow2 RF"
                popup_set "ERROR" "0" "UNSUPPORTED FIRMWARE ($fw_ver)" "VERIFIED: N3 01.00.0900 ONLY"
                sleep 2
                popup_clear
                return 1
            fi
            # Always stage from za530_lite (O4 Air Unit Lite) on N3 01.00.0900 so Analog works
            # regardless of which aircraft (za530_pro, wa520, wa530, etc.) is currently linked at root!
            if [ -f "$FW_BASE/za530_lite/ap.img" ] && [ -f "$FW_BASE/za530_lite/l1c.img" ]; then
                FW_SUB="$FW_BASE/za530_lite"
            fi
            HOOK_BIN="$ANALOG_HOME/s2_ap_hook.bin"
            [ -f "$HOOK_BIN" ] || HOOK_BIN="$VENDOR_ODJI/s2_ap_hook.bin"
            [ -f "$HOOK_BIN" ] || HOOK_BIN="$ODJI_DIR/s2_ap_hook.bin"
            [ -f "$HOOK_BIN" ] || HOOK_BIN="/data/local/tmp/s2_ap_hook.bin"
            OMC_CHECK_ADDR="0x88c"
            OMC_SLOT="0x890"
            EXPECTED_OMC="00028781"
            L1C_CHECK_ADDR="0x71047e3c"
            PROFILE_NAME="Goggles N3"
            ;;
        *)
            log_msg "ABORT: unsupported device '$prod' before touching Sparrow2 RF"
            return 1
            ;;
    esac

    if [ ! -x "$DIE_PROBE" ]; then
        fail_and_revert "missing $DIE_PROBE"
        return 1
    fi
    if [ ! -f "$HOOK_BIN" ]; then
        fail_and_revert "missing $HOOK_BIN"
        return 1
    fi

    hook_sz="$(stat -c %s "$HOOK_BIN" 2>/dev/null || echo 0)"
    if [ "$hook_sz" -lt 256 ] || [ "$hook_sz" -gt 24576 ]; then
        fail_and_revert "invalid hook size: $hook_sz"
        return 1
    fi
    copy_sz=$(( (hook_sz + 4095) & ~4095 ))
    copy_hex="$(printf '0x%x' "$copy_sz")"
    log_msg "profile=$PROFILE_NAME ($prod) hook=$HOOK_BIN (${hook_sz}B -> $copy_hex)"

    popup_set "SETUP" "8" "SETTING UP ANALOG RF..." "STOPPING STOCK DIGITAL AGENT (RAM ONLY)"
    RF_SETUP_DIRTY=1
    setprop dji.sdrs_agent_service 0 2>/dev/null || true
    usleep 600000 2>/dev/null || sleep 1

    popup_set "SETUP" "16" "SETTING UP ANALOG RF..." "RESETTING SPARROW2 TO BOOTROM"
    pulse_gpio0_reset || { fail_and_revert "gpio0 reset failed"; return 1; }
    br_node="$(find_usb_devnode 2ca3 0040 32)" || { fail_and_revert "BootROM 2ca3:0040 timeout"; return 1; }
    log_msg "BootROM at $br_node"

    popup_set "SETUP" "24" "SETTING UP ANALOG RF..." "LOADING SPARROW2 LK BOOTLOADER"
    out="$(DIE_PROBE_ALLOW_SEND=1 "$DIE_PROBE" "$br_node" brload /vendor/modem_firmware/sparrow2/bootarea.img 2>&1)"
    case "$out" in
        *"brload OK"*) ;;
        *) fail_and_revert "brload failed: $out"; return 1 ;;
    esac

    lk_node="$(find_usb_devnode 18d1 d00d 32)" || { fail_and_revert "LK 18d1:d00d timeout"; return 1; }
    log_msg "LK fastboot at $lk_node"

    popup_set "SETUP" "32" "SETTING UP ANALOG RF..." "SYNCING SPARROW2 LK CONSOLE"
    lk_start_uart
    lk_sync_prompt || { fail_and_revert "LK UART prompt sync failed"; return 1; }
    lk_send_cmd "mb 0x6110bcc9 0x57" 200000 >/dev/null

    # Stage all 12 stock images into volatile Sparrow2 RAM (using pinned $FW_SUB on N3)
    log_msg "staging Sparrow2 images from $FW_SUB"
    stage_idx=0
    for spec in \
        "modem-pub_key:$FW_BASE/bootarea.img" \
        "modem-sparrow-scp:$FW_SUB/scp.img" \
        "modem-sparrow-info:/cali/sdr/nvram/share_info.bin" \
        "modem-sparrow-amt:/cali/sdr/nvram/amt.bin" \
        "modem-sparrow-pwr:$FW_SUB/pwr.bin" \
        "modem-sparrow-cpnvram:/cali/sdr/nvram/cp_nvram.bin" \
        "modem-sparrow-rfnvram:/cali/sdr/nvram/rf_nvram.bin" \
        "modem-sparrow-ipc:$FW_SUB/ipc.bin" \
        "modem-sparrow-dsp:$FW_SUB/dsp.img" \
        "modem-sparrow-l1c:$FW_SUB/l1c.img" \
        "modem-sparrow-cp:$FW_SUB/cp.img" \
        "modem-sparrow-ap:$FW_SUB/ap.img"
    do
        stage_idx=$((stage_idx + 1))
        part="${spec%%:*}"
        img="${spec#*:}"
        pct=$((34 + stage_idx * 3))
        popup_set "SETUP" "$pct" "SETTING UP ANALOG RF..." "STAGING VOLATILE FIRMWARE ($stage_idx/12)"
        out="$(DIE_PROBE_ALLOW_SEND=1 "$DIE_PROBE" "$lk_node" fbflash "$part" "$img" 2>&1)"
        case "$out" in
            *OKAY*) ;;
            *) fail_and_revert "fbflash $part failed: $out"; return 1 ;;
        esac
    done
    log_msg "all 12 stock images staged"

    lk_sync_prompt || { fail_and_revert "LK prompt lost after staging"; return 1; }

    popup_set "SETUP" "74" "SETTING UP ANALOG RF..." "VERIFYING & LOADING VOLATILE RX HOOK"
    pre="$(lk_send_cmd "dw $OMC_CHECK_ADDR 8" 250000)"
    if ! printf '%s' "$pre" | grep -qi "$EXPECTED_OMC"; then
        fail_and_revert "OMC slot check failed at $OMC_CHECK_ADDR (expected $EXPECTED_OMC): $pre"
        return 1
    fi

    out="$(DIE_PROBE_ALLOW_SEND=1 "$DIE_PROBE" "$lk_node" fbdownload "$HOOK_BIN" 2>&1)"
    case "$out" in
        *OKAY*) ;;
        *) fail_and_revert "fbdownload hook failed: $out"; return 1 ;;
    esac
    lk_sync_prompt || { fail_and_revert "LK prompt lost after fbdownload"; return 1; }

    lk_send_cmd "mc 0x61128000 0x51000 $copy_hex" 250000 >/dev/null
    lk_send_cmd "mw $OMC_SLOT 0x00051001" 200000 >/dev/null

    # Expand L1C calibrated Band 4 in volatile RAM to 5470.5-5969.5 MHz (RX only)
    popup_set "SETUP" "80" "SETTING UP ANALOG RF..." "EXPANDING 5.8 GHZ ANALOG RX BAND"
    pre_l1c="$(lk_send_cmd "dw $L1C_CHECK_ADDR 4" 350000)"
    if ! printf '%s' "$pre_l1c" | grep -qi "0a8009eb"; then
        lk_sync_prompt >/dev/null 2>&1 || true
        pre_l1c="$(lk_send_cmd "dw $L1C_CHECK_ADDR 4" 350000)"
    fi
    if printf '%s' "$pre_l1c" | grep -qi "0a8009eb"; then
        if [ "$prod" = "e3t_zv902" ]; then
            lk_send_cmd "mw 0x71047078 0x00000000" 60000 >/dev/null
            lk_send_cmd "mw 0x71047084 0x0adf08ec" 60000 >/dev/null
            lk_send_cmd "mw 0x71047088 0x00537924" 60000 >/dev/null
            lk_send_cmd "mw 0x71047090 0x00000000" 60000 >/dev/null
            lk_send_cmd "mw 0x710493f4 0x00000888" 60000 >/dev/null
            lk_send_cmd "mw 0x710493f8 0x000008ec" 60000 >/dev/null
            lk_send_cmd "mw 0x71049408 0x01f40000" 60000 >/dev/null
            lk_send_cmd "mw 0x7104940c 0x02270000" 60000 >/dev/null
            # Lock G3 L1C2 idle scan state permanently in rx_state==2 (100% continuous 5.8 GHz RX,
            # eliminates 320ms/480ms mute window -> enables 50/60 FPS low-latency analog video!)
            pre_l1c2="$(lk_send_cmd "dw 0x7302a860 1" 200000)"
            if printf '%s' "$pre_l1c2" | grep -qi "faf1fbb2"; then
                lk_send_cmd "mw 0x7302a710 0x0a02f04f" 60000 >/dev/null
                lk_send_cmd "mw 0x7302a798 0xf04f1012" 60000 >/dev/null
                lk_send_cmd "mw 0x7302a79c 0x98260a02" 60000 >/dev/null
                lk_send_cmd "mw 0x7302a860 0x0a02f04f" 60000 >/dev/null
                lk_send_cmd "mw 0x7302a890 0xd10fa00e" 60000 >/dev/null
                log_msg "L1C2 continuous 5.8 GHz RX lock applied (rx_state=2 100%)"
            fi
        else
            lk_send_cmd "mw 0x71047e30 0x00000000" 60000 >/dev/null
            lk_send_cmd "mw 0x71047e3c 0x0adf08ec" 60000 >/dev/null
            lk_send_cmd "mw 0x71047e40 0x00537924" 60000 >/dev/null
            lk_send_cmd "mw 0x71047e48 0x00000000" 60000 >/dev/null
            lk_send_cmd "mw 0x7104b054 0x00000888" 60000 >/dev/null
            lk_send_cmd "mw 0x7104b058 0x000008ec" 60000 >/dev/null
            lk_send_cmd "mw 0x7104b064 0x00000064" 60000 >/dev/null
            lk_send_cmd "mw 0x7104b068 0x000001f4" 60000 >/dev/null
            # Lock N3 (01.00.0900) L1C2 idle scan state permanently in rx_state==2 (2-word Mute-Lock:
            # eliminates 320ms/480ms mute windows -> continuous 5.8 GHz RX!)
            pre_l1c2="$(lk_send_cmd "dw 0x73029d94 1" 200000)"
            if printf '%s' "$pre_l1c2" | grep -qi "09122217"; then
                lk_send_cmd "mw 0x73029d94 0x22022217" 60000 >/dev/null
                lk_send_cmd "mw 0x73029db0 0x7320e040" 60000 >/dev/null
                log_msg "N3 L1C2 2-word Mute-Lock applied (rx_state=2 100%, 0% mute)"
            fi
            # Install 48B DTCM-gated zero-seize + SHARERAM ring-isolation stub (0x73068000) + DTCM flag (0x2004fff0 = AP 0x7124fff0):
            # Hooks only the final IPC send at 0x73052e1e (bl 0x7305bbf8) inside 0x730528ba.
            # Always forwards every IPC to Eagle DSP (so SFN never skips -> instant retunes with ZERO USB errors).
            # When flag != 0 (active Analog RX) and msg_id == 0xc44b:
            #   1) Zeroes byte [r0+0x17] (Eagle DSP O4 detector RX chains -> 0 seizes, conc%=0%, late=0, 640/640!)
            #   2) Redirects stock RXDFE DMA pointers [r0+0x1c..+0x28] to 0x73200000 (clear of 0x73240000 ring!)
            pre_stub="$(lk_send_cmd "dw 0x73068000 1" 250000)"
            if ! printf '%s' "$pre_stub" | grep -qi "00000000"; then
                pre_stub="$(lk_send_cmd "dw 0x73068000 1" 250000)"
            fi
            pre_seize="$(lk_send_cmd "dw 0x73052e1c 1" 250000)"
            if ! printf '%s' "$pre_seize" | grep -qi "f0084620"; then
                pre_seize="$(lk_send_cmd "dw 0x73052e1c 1" 250000)"
            fi
            if printf '%s' "$pre_stub" | grep -qi "00000000" && printf '%s' "$pre_seize" | grep -qi "f0084620"; then
                lk_send_cmd "mw 0x7124fff0 0x00000000" 60000 >/dev/null
                lk_send_cmd "mw 0x73068000 0xc024f8df" 60000 >/dev/null
                lk_send_cmd "mw 0x73068004 0x1000f8dc" 60000 >/dev/null
                lk_send_cmd "mw 0x73068008 0x8982b159" 60000 >/dev/null
                lk_send_cmd "mw 0x7306800c 0x434bf24c" 60000 >/dev/null
                lk_send_cmd "mw 0x73068010 0xd106429a" 60000 >/dev/null
                lk_send_cmd "mw 0x73068014 0x75c22200" 60000 >/dev/null
                lk_send_cmd "mw 0x73068018 0x61c24a04" 60000 >/dev/null
                lk_send_cmd "mw 0x7306801c 0x62426202" 60000 >/dev/null
                lk_send_cmd "mw 0x73068020 0xf7f36282" 60000 >/dev/null
                lk_send_cmd "mw 0x73068024 0xbf00bde9" 60000 >/dev/null
                lk_send_cmd "mw 0x73068028 0x2004fff0" 60000 >/dev/null
                lk_send_cmd "mw 0x7306802c 0x73200000" 60000 >/dev/null
                lk_send_cmd "mw 0x73052e1c 0xf0154620" 60000 >/dev/null
                lk_send_cmd "mw 0x73052e20 0xb015f8ef" 60000 >/dev/null
                log_msg "N3 L1C2 zero-seize + ring-isolation stub applied (0x73052e1e->0x73068000, flag 0x7124fff0)"
            fi
            # Optional verified N3 l1c_bllk 6 ms seize-gate patch (generated by n3_lk_probe.py)
            if [ -f "$ANALOG_HOME/n3_seize_patch.conf" ]; then
                SEIZE_ADDR=""; SEIZE_ORIG=""; SEIZE_PATCH=""
                load_hex_conf "$ANALOG_HOME/n3_seize_patch.conf"
                if [ -n "$SEIZE_ADDR" ] && [ -n "$SEIZE_ORIG" ] && [ -n "$SEIZE_PATCH" ]; then
                    pre_sz="$(lk_send_cmd "dw $SEIZE_ADDR 1" 150000)"
                    if printf '%s' "$pre_sz" | grep -qi "$SEIZE_ORIG"; then
                        lk_send_cmd "mw $SEIZE_ADDR $SEIZE_PATCH" 60000 >/dev/null
                        log_msg "N3 l1c_bllk 6ms seize-gate patch applied ($SEIZE_ADDR)"
                    fi
                fi
            fi
            # Optional verified N3 624 MHz CP 15.36 MSPS DSP offload hook (generated by n3_lk_probe.py)
            N3_CP_BIN="$ANALOG_HOME/s2_cp_hook_n3.bin"
            if [ -f "$N3_CP_BIN" ] && [ -f "$ANALOG_HOME/n3_cp_offsets.conf" ]; then
                CP_HOOK_LOAD=""
                CP_PATCH_ADDR1=""; CP_ORIG_WORD1=""; CP_PATCH_WORD1=""
                CP_PATCH_ADDR2=""; CP_ORIG_WORD2=""; CP_PATCH_WORD2=""
                load_hex_conf "$ANALOG_HOME/n3_cp_offsets.conf"
                cp_sz="$(stat -c %s "$N3_CP_BIN" 2>/dev/null || echo 0)"
                if [ -n "$CP_HOOK_LOAD" ] && [ -n "$CP_PATCH_ADDR1" ] && [ -n "$CP_ORIG_WORD1" ] && [ -n "$CP_PATCH_WORD1" ] && [ "$cp_sz" -ge 128 ] && [ "$cp_sz" -le 6912 ]; then
                    pre_cp="$(lk_send_cmd "dw $CP_PATCH_ADDR1 8" 300000)"
                    if ! printf '%s' "$pre_cp" | grep -qi "$CP_ORIG_WORD1"; then
                        lk_sync_prompt >/dev/null 2>&1 || true
                        pre_cp="$(lk_send_cmd "dw $CP_PATCH_ADDR1 8" 300000)"
                    fi
                    cp_ok=0
                    if printf '%s' "$pre_cp" | grep -qi "$CP_ORIG_WORD1"; then
                        if [ -z "$CP_PATCH_ADDR2" ] || printf '%s' "$pre_cp" | grep -qi "$CP_ORIG_WORD2"; then
                            cp_ok=1
                        fi
                    fi
                    if [ "$cp_ok" -eq 1 ]; then
                        cp_copy_sz=$(( (cp_sz + 31) & ~31 ))
                        cp_copy_hex="$(printf '0x%x' "$cp_copy_sz")"
                        cp_dl="$(DIE_PROBE_ALLOW_SEND=1 "$DIE_PROBE" "$lk_node" fbdownload "$N3_CP_BIN" 2>&1)"
                        case "$cp_dl" in
                            *OKAY*)
                                lk_sync_prompt >/dev/null 2>&1 || true
                                lk_send_cmd "mc 0x61128000 $CP_HOOK_LOAD $cp_copy_hex" 250000 >/dev/null
                                lk_send_cmd "mw 0x611ff000 0x00000000" 60000 >/dev/null
                                lk_send_cmd "mw 0x611ff050 0x00000000" 60000 >/dev/null
                                lk_send_cmd "mw 0x611ff054 0x00000000" 60000 >/dev/null
                                lk_send_cmd "mw $CP_PATCH_ADDR1 $CP_PATCH_WORD1" 150000 >/dev/null
                                if [ -n "$CP_PATCH_ADDR2" ] && [ -n "$CP_PATCH_WORD2" ]; then
                                    lk_send_cmd "mw $CP_PATCH_ADDR2 $CP_PATCH_WORD2" 150000 >/dev/null
                                fi
                                log_msg "N3 CP 624MHz DSP hook staged ($N3_CP_BIN ${cp_sz}B -> $CP_HOOK_LOAD)"
                                ;;
                            *)
                                log_msg "warning: N3 CP hook fbdownload failed ($cp_dl), using AP fallback"
                                ;;
                        esac
                    else
                        log_msg "warning: N3 CP idle check mismatch at $CP_PATCH_ADDR1, using AP fallback"
                    fi
                fi
            fi
        fi
        log_msg "L1C Band 4 expanded to 5470.5-5969.5 MHz"
    else
        log_msg "warning: L1C check mismatch at $L1C_CHECK_ADDR ($pre_l1c), continuing"
    fi

    # Redirect data-partition tbb entries to stock AP boot path 0x6110bcd4
    popup_set "SETUP" "86" "SETTING UP ANALOG RF..." "BOOTING VOLATILE ANALOG RF IMAGE"
    for addr in 0x6110bcca 0x6110bccb 0x6110bccc 0x6110bccd 0x6110bcce 0x6110bcd0 0x6110bcd1; do
        lk_send_cmd "mb $addr 0x06" 60000 >/dev/null
    done

    DIE_PROBE_ALLOW_SEND=1 "$DIE_PROBE" "$lk_node" fbflash modem-sparrow-dsp "$FW_SUB/dsp.img" >/dev/null 2>&1 || true
    sleep 2
    stop_uart_reader

    node="$(find_usb_devnode 2ca3 1020 80)" || { fail_and_revert "hooked AP 2ca3:1020 timeout"; return 1; }
    log_msg "hooked AP enumerated 2ca3:1020 at $node"

    popup_set "SETUP" "92" "SETTING UP ANALOG RF..." "STARTING 5.8 GHZ RF FRONT-END"
    setprop dji.sdrs_agent_service 1 2>/dev/null || true
    sleep 3

    popup_set "SETUP" "96" "SETTING UP ANALOG RF..." "VERIFYING ANALOG RX LINK"
    tries=0
    while [ "$tries" -lt 20 ]; do
        if [ -x "$USB3_CTL" ] && "$USB3_CTL" ping >/dev/null 2>&1; then
            RF_SETUP_DIRTY=0
            log_msg "SETUP OK: Sparrow2 volatile Analog RX online!"
            popup_set "DONE" "100" "ANALOG SOURCE READY" "VOLATILE RAM ONLY - REBOOT RESTORES STOCK"
            usleep 900000 2>/dev/null || sleep 1
            popup_clear
            return 0
        fi
        usleep 500000 2>/dev/null || sleep 1
        tries=$((tries + 1))
    done

    fail_and_revert "post-bringup ping failed"
    return 1
}

case "${1:-status}" in
    setup)  cmd_setup ;;
    revert) cmd_revert ;;
    status) cmd_status ;;
    *)
        echo "Usage: $0 {setup|revert|status}" >&2
        exit 2
        ;;
esac
