#!/system/bin/sh
if [ "$(getprop init.svc.dji_glasses)" != "stopped" ]; then
    setprop dji.glasses_service 0
    i=0
    while [ $i -lt 75 ] && [ "$(getprop init.svc.dji_glasses)" != "stopped" ]; do
        sleep 0.2 2>/dev/null || sleep 1
        i=$((i + 1))
    done
    sleep 1
fi
killall dji_glasses odji_pcd 2>/dev/null || true
rm -f /data/local/tmp/odji/pc-display.lock /data/local/tmp/odji/pc-display.log /data/local/tmp/odji/pc-display-arm
ODJI_PC_DISABLE_REORDER=""
ODJI_PC_TCP_NODELAY=""
ODJI_PC_IN_BUF=""
ODJI_PC_SKIP_SUB=""
ODJI_PC_MAIN_BUF=""
ODJI_PC_TS_MODE=""
ODJI_PC_SINK_LIVEVIEW=""
for arg in "$@"; do
    case "$arg" in
        ODJI_PC_DISABLE_REORDER=*|ODJI_PC_TCP_NODELAY=*|ODJI_PC_IN_BUF=*|ODJI_PC_SKIP_SUB=*|ODJI_PC_MAIN_BUF=*|ODJI_PC_TS_MODE=*|ODJI_PC_SINK_LIVEVIEW=*)
            export "$arg"
            ;;
    esac
done
export ODJI_PC_DISABLE_REORDER ODJI_PC_TCP_NODELAY ODJI_PC_IN_BUF ODJI_PC_SKIP_SUB ODJI_PC_MAIN_BUF ODJI_PC_TS_MODE ODJI_PC_SINK_LIVEVIEW
LD_PRELOAD=/vendor/mod_display_hook.so:/vendor/mod_pc_display_exp.so ODJI_PC_DISPLAY_OMX=1 ODJI_PC_DISPLAY_AUTOSTART=1 ODJI_PC_DISPLAY_ARM=1 ODJI_PC_DISPLAY_RELEASE=1 nohup /system/bin/dji_glasses -g -f >/data/local/tmp/odji/ui.out 2>&1 </dev/null &
