#!/bin/bash
# 部署全套到相机（ADB serial 固定，切勿指到 Pocket 4P）
# 用法: ./deploy.sh [serial] [--rear-gui-only]，默认 123456789ABCDEF
set -e
cd "$(dirname "$0")"
SER="${1:-123456789ABCDEF}"
MODE="${2:-}"
if [ "$#" -gt 2 ] || { [ -n "$MODE" ] && [ "$MODE" != --rear-gui-only ]; }; then
    echo "usage: $0 [serial] [--rear-gui-only]" >&2
    exit 2
fi
adb -s "$SER" get-state >/dev/null
if [ "$(adb -s "$SER" shell getprop ro.product.name | tr -d '\r')" != qcs8550_ac204 ]; then
    echo 'Unexpected camera product' >&2
    exit 1
fi

install_rear_gui() {
    local live=/data/magiclapse/libmagiclapse_gui.so
    local staged="$live.staged.$$"
    local checksum
    checksum=$(shasum -a 256 ../gui/libmagiclapse_gui.so | cut -d' ' -f1)
    adb -s "$SER" push ../gui/libmagiclapse_gui.so "$staged"
    adb -s "$SER" shell "grep -qF '$live' /etc/disp0_plugins_config.json &&
        sha256sum '$staged' | grep -q '^$checksum ' && chmod 755 '$staged' &&
        mv '$staged' '$live'"
}

install_payload() {
    local source="$1" live="$2" staged checksum
    staged="$live.staged.$$"
    checksum=$(shasum -a 256 "$source" | cut -d' ' -f1)
    if adb -s "$SER" shell "sha256sum '$live' 2>/dev/null | grep -q '^$checksum '"; then
        return 0
    fi
    adb -s "$SER" push "$source" "$staged"
    adb -s "$SER" shell "sha256sum '$staged' | grep -q '^$checksum ' && mv '$staged' '$live'"
}

reload_rear_gui() {
    local before boot brightness old_pid pid rear retire status reply attempt
    local resume_charger=0 sent=0 previous_retire=''
    local backlight=/sys/class/backlight/panel0-backlight/brightness
    local state=/run/magiclapse-gui
    before=$(adb -s "$SER" shell "printf '%s %s %s\n' \
        \"\$(cat /sys/devices/platform/soc/soc:bootmode/bootmode)\" \
        \"\$(cat '$backlight')\" \"\$(systemctl show -P MainPID gui.service)\"")
    read -r boot brightness old_pid <<< "$before"
    if ! [[ "$boot" =~ ^[0-9]+$ && "$brightness" =~ ^[0-9]+$ && "$old_pid" =~ ^[0-9]+$ ]]; then
        echo 'Unable to read the rear GUI state before restart' >&2
        return 1
    fi
    if [ "$boot" = 1 ] && [ "$brightness" = 0 ]; then
        echo 'Rear GUI plugin staged. Camera is screen-off after charger boot. The plugin loads at the next GUI start.'
        return 0
    fi
    if [ "$boot" = 1 ]; then resume_charger=1; fi

    adb -s "$SER" shell 'timeout 12 systemctl restart gui.service'
    for ((attempt=0; attempt<24; attempt++)); do
        reply=$(adb -s "$SER" shell "systemctl show -P MainPID gui.service &&
            cat '$backlight' &&
            cat /sys/class/drm/sde-crtc-0/retire_frame_event &&
            cat '$state/status.json'" 2>/dev/null) || reply=''
        if [ -n "$reply" ]; then
            { read -r pid; read -r rear; read -r retire; read -r status; } <<< "$reply"
            if [[ "$pid" =~ ^[0-9]+$ && "$pid" -gt 1 && "$pid" != "$old_pid" &&
                  "$status" == *"\"pid\":$pid,"* && "$status" == *'"attached":1,'* &&
                  "$status" == *'"root_ready":1,'* && "$status" == *'"error":0,'* ]]; then
                if [ "$resume_charger" = 1 ] && [ "$sent" = 0 ]; then
                    # Wait for this GUI process to finish entering stock charger standby.
                    if adb -s "$SER" shell "logcat -d -v threadtime -s DUSS4A:I -t 4000 |
                            awk '\$3==$pid && /publish device state\[0\]/ {ready=1} END {exit !ready}' &&
                            test ! -e '$state/command' &&
                            printf 'resume-after-deploy %s\n' '$pid' > '$state/deploy-command.$pid' &&
                            mv '$state/deploy-command.$pid' '$state/command'"; then
                        sent=1
                    fi
                elif [ "$brightness" = 0 ]; then
                    printf '%s\n' "$status"
                    return 0
                elif [[ "$rear" =~ ^[1-9][0-9]*$ && "$retire" == RETIRE_FRAME_TIME=* &&
                        ( "$sent" = 0 || "$status" == *'"cmd_result":1,'* ) ]]; then
                    if [[ -n "$previous_retire" && "$retire" != "$previous_retire" ]]; then
                        printf '%s\n' "$status"
                        return 0
                    fi
                    previous_retire="$retire"
                fi
            fi
        fi
        sleep 0.5
    done
    echo 'Rear GUI did not resume its pre-deploy display state' >&2
    return 1
}

echo "== 1/4 build gui plugin"
( cd ../gui && ./build.sh )
if [ "$MODE" = --rear-gui-only ]; then
    install_rear_gui
    reload_rear_gui
    exit 0
fi

echo "== 2/4 push files"
install_rear_gui
install_payload ../daemon/magiclapse.py /data/magiclapse/magiclapse.py
install_payload ../daemon/libmagiclapse_dlog.so /data/magiclapse/libmagiclapse_dlog.so
install_payload dlog-runtime.sh /data/magiclapse/dlog-runtime.sh
install_payload ../daemon/magiclapse.service /etc/systemd/system/magiclapse.service
echo "== 3/4 restart daemon"
adb -s "$SER" shell 'systemctl daemon-reload &&
    (systemctl is-enabled --quiet magiclapse.service || systemctl enable magiclapse.service) &&
    systemctl restart magiclapse.service'
echo "== 4/4 start D-Log runtime and reload GUI"
adb -s "$SER" shell 'sh /data/magiclapse/dlog-runtime.sh'
reload_rear_gui
echo
echo "注意: 插件经 /etc/disp0_plugins_config.json 指向（首次安装需改配置，见 docs/ACTION5_REPRODUCTION.md）"
