#!/bin/bash
# 部署全套到相机（ADB serial 固定，切勿指到 Pocket 4P）
# 用法: ./deploy.sh [serial] [--rear-gui-only|--photo-runtime-only]，默认 123456789ABCDEF
set -eo pipefail
cd "$(dirname "$0")"
SER="${1:-123456789ABCDEF}"
MODE="${2:-}"
if [ "$MODE" = --live-photo-only ]; then MODE=--photo-runtime-only; fi
if [ "$#" -gt 2 ] || { [ -n "$MODE" ] && [ "$MODE" != --rear-gui-only ] && [ "$MODE" != --photo-runtime-only ]; }; then
    echo "usage: $0 [serial] [--rear-gui-only|--photo-runtime-only]" >&2
    exit 2
fi
adb -s "$SER" get-state >/dev/null
if [ "$(adb -s "$SER" shell getprop ro.product.name | tr -d '\r')" != qcs8550_ac204 ]; then
    echo 'Unexpected camera product' >&2
    exit 1
fi

install_payload() {
    local source="$1" live="$2" permissions="${3:-644}" staged checksum
    staged="$live.staged.$$"
    checksum=$(shasum -a 256 "$source" | cut -d' ' -f1)
    if adb -s "$SER" shell "sha256sum '$live' 2>/dev/null | grep -q '^$checksum '"; then
        return 0
    fi
    adb -s "$SER" push "$source" "$staged"
    adb -s "$SER" shell "sha256sum '$staged' | grep -q '^$checksum ' &&
        chmod '$permissions' '$staged' && mv '$staged' '$live'"
}

gui_config() {
    adb -s "$SER" shell -T "/usr/bin/python3 -I -B - $1" < gui-config.py
}

# Existing systemd overrides and loaded mappings keep their original paths.
# A fresh installation uses the names matching the host build artifacts.
photo_app=/data/magiclapse/libmagiclapse_photo_app.so
qmmf_capture=/data/magiclapse/libmagiclapse_qmmf_capture.so
if adb -s "$SER" shell 'test -f /data/magiclapse/libmagiclapse_live_photo.so && test ! -L /data/magiclapse/libmagiclapse_live_photo.so'; then
    photo_app=/data/magiclapse/libmagiclapse_live_photo.so
fi
if adb -s "$SER" shell 'test -f /data/magiclapse/libmagiclapse_integer_sensor.so && test ! -L /data/magiclapse/libmagiclapse_integer_sensor.so'; then
    qmmf_capture=/data/magiclapse/libmagiclapse_integer_sensor.so
fi
update_photo_runtime() {
    local source=../daemon/libmagiclapse_photo_app.so live="$photo_app"
    local sensor_source=../daemon/libmagiclapse_qmmf_capture.so sensor="$qmmf_capture"
    local checksum sensor_checksum replace_sensor=0
    checksum=$(shasum -a 256 "$source" | cut -d' ' -f1)
    sensor_checksum=$(shasum -a 256 "$sensor_source" | cut -d' ' -f1)
    # The preview drain guard runs at both ends of the existing QMMF call.
    if adb -s "$SER" shell "p=\$(systemctl show -P MainPID qmmf-server.service) &&
        test \"\$p\" -gt 1 && test ! -L '$sensor' && grep -Fq ' $sensor' /proc/\$p/maps" &&
        ! adb -s "$SER" shell "sha256sum '$sensor' | grep -q '^$sensor_checksum '"; then
        replace_sensor=1
    fi
    if [ "$replace_sensor" = 0 ] &&
        adb -s "$SER" shell "sha256sum '$live' 2>/dev/null | grep -q '^$checksum '"; then
        return 0
    fi
    install_payload "$source" "$live.candidate" 755
    if [ "$replace_sensor" = 1 ]; then
        install_payload "$sensor_source" "$sensor.candidate" 755
    fi
    adb -s "$SER" shell -T "sh -s -- $replace_sensor" < photo-runtime-update.sh
}

install_capture_daemon() {
    local root=/data/magiclapse relative
    # Install all daemon imports before replacing any of the service entry points.
    adb -s "$SER" shell '
        set -e
        cd /data/magiclapse
        for dir in photo photo/bracket photo/heic photo/live_photo photo/raw video video/color video/frame_rate; do
            test ! -L "$dir"
            mkdir -p "$dir"
        done
    '
    for relative in camera_control.py control_socket.py \
        photo/interval.py photo/media.py photo/preview.py photo/resources.py photo/session.py photo/settings.py \
        photo/bracket/photo_bracket.py photo/bracket/burst_profiles.py photo/heic/heif_dng.py photo/heic/heif_service.py \
        photo/live_photo/live_photo_pair.py photo/live_photo/live_photo_service.py \
        photo/raw/preview_compactor.py photo/raw/selection.py \
        video/color/video_color.py video/frame_rate/integer_fps_profiles.py; do
        install_payload "../daemon/$relative" "$root/$relative"
    done
    install_payload ../daemon/photo/heic/heif_grid.py "$root/heif_grid.py"
    install_payload ../daemon/photo/raw/preview_compactor.py "$root/preview_compactor.py"
    install_payload ../daemon/magiclapse.py "$root/magiclapse.py"
}

clear_standby_debug_bit() {
    local property=persist.dji.gst_frwk.debug before after value
    before=$(adb -s "$SER" shell getprop "$property")
    before=${before%$'\r'}
    case "$before" in
        '') echo 'Standby debug property is unset'; return ;;
    esac
    if ! [[ "$before" =~ ^(0[xX][0-9a-fA-F]{1,15}|0[0-7]{0,18}|[1-9][0-9]{0,17})$ ]]; then
        echo 'Unrecognized standby debug property' >&2
        return 1
    fi
    value=$((before))
    if (( (value & 0x40000) == 0 )); then
        printf 'Standby debug bit already clear (%s)\n' "$before"
        return 0
    fi
    printf -v after '0x%x' "$((value & ~0x40000))"
    adb -s "$SER" shell "[ \"\$(getprop '$property')\" = '$before' ] &&
        setprop '$property' '$after' && [ \"\$(getprop '$property')\" = '$after' ]"
    video_log_start_mode=refresh
    printf 'Standby debug bit cleared (%s → %s)\n' "$before" "$after"
}

reload_front_gui() {
    local old_pid pid status attempt
    old_pid=$(adb -s "$SER" shell 'systemctl show -P MainPID sub_gui.service')
    adb -s "$SER" shell 'timeout 12 systemctl restart sub_gui.service'
    for ((attempt=0; attempt<20; attempt++)); do
        pid=$(adb -s "$SER" shell 'systemctl show -P MainPID sub_gui.service')
        status=$(adb -s "$SER" shell 'cat /run/magiclapse-gui-front/status.json 2>/dev/null') || status=''
        if [[ "$pid" =~ ^[0-9]+$ && "$pid" -gt 1 && "$pid" != "$old_pid" &&
              "$status" == *"\"pid\":$pid,"* && "$status" == *'"attached":1,'* &&
              "$status" == *'"error":0,'* ]]; then
            return 0
        fi
        sleep 0.5
    done
    echo 'Front GUI plugin did not attach' >&2
    return 1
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

echo "== 1/5 build GUI and recording color profiles"
( cd ../gui && ./build.sh )
if [ "$MODE" = --photo-runtime-only ]; then
    adb -s "$SER" shell -T 'sh -s preflight' < video-log-runtime.sh
    adb -s "$SER" shell "test ! -L /data/magiclapse && test -f '$photo_app'"
    install_capture_daemon
    install_payload ../daemon/libmagiclapse_heif.so /data/magiclapse/libmagiclapse_heif.so 755
    install_payload ../daemon/magiclapse-live-mux /data/magiclapse/magiclapse-live-mux 755
    install_payload video-log-runtime.sh /data/magiclapse/dlog-runtime.sh
    update_photo_runtime
    adb -s "$SER" shell 'systemctl try-restart magiclapse-preview.service magiclapse.service'
    exit 0
fi
if [ "$MODE" = --rear-gui-only ]; then
    adb -s "$SER" shell 'grep -qF "\"control\": 1" /run/magiclapse/status.json' || {
        echo 'Run a full deployment once to install the shared command socket' >&2
        exit 1
    }
    adb -s "$SER" shell 'grep -qF /data/magiclapse/libmagiclapse_gui.so /etc/disp0_plugins_config.json'
    install_payload ../gui/libmagiclapse_gui.so /data/magiclapse/libmagiclapse_gui.so 755
    reload_rear_gui
    exit 0
fi

echo "== 2/5 check firmware, idle camera, and original GUI configurations"
adb -s "$SER" shell -T 'sh -s preflight' < video-log-runtime.sh
adb -s "$SER" shell 'test ! -e /run/magiclapse-native-heif/shutter' || {
    echo 'Wait for the current HEIC photo to finish writing' >&2
    exit 1
}
adb -s "$SER" shell '
    rear=$(cat /sys/class/backlight/panel0-backlight/brightness)
    test "$rear" -gt 0 && exit 0
    test "$(cat /sys/devices/platform/soc/soc:bootmode/bootmode)" = 0 &&
    test "$(cat /sys/class/backlight/panel1-backlight/brightness)" -gt 0 &&
    before=$(cat /sys/class/drm/sde-crtc-1/retire_frame_event) &&
    sleep 1 &&
    after=$(cat /sys/class/drm/sde-crtc-1/retire_frame_event) &&
    case "$before:$after" in RETIRE_FRAME_TIME=*:RETIRE_FRAME_TIME=*) test "$before" != "$after";; *) false;; esac
' || {
    echo 'Wake a display before deploying on an idle camera' >&2
    exit 1
}
adb -s "$SER" shell -T 'timeout 4 /usr/bin/python3 -I -B - --check-idle' < ../daemon/camera_control.py
adb -s "$SER" shell -T '/usr/bin/python3 -I -B - --check-device' < ../daemon/photo/raw/preview_compactor.py
gui_config check
video_log_hash=$(shasum -a 256 ../daemon/libmagiclapse_video_log_native.so | cut -d' ' -f1)
if ! adb -s "$SER" shell "sha256sum /data/magiclapse/libmagiclapse_video_log_native.so 2>/dev/null | grep -q '^$video_log_hash '"; then
    adb -s "$SER" shell 'test ! -e /run/magiclapse-dlog/armed && test ! -e /run/magiclapse-dlog/pending' || {
        echo 'Select a stock color before replacing the loaded recording color library' >&2
        exit 1
    }
fi
video_log_start_mode=start
clear_standby_debug_bit

echo "== 3/5 install both GUI plugins and camera services"
adb -s "$SER" shell 'test ! -L /data/magiclapse && mkdir -p /data/magiclapse /data/local/tmp'
install_payload ../gui/libmagiclapse_gui.so /data/magiclapse/libmagiclapse_gui.so 755
install_payload ../gui/libmagiclapse_gui.so /data/magiclapse/libmagiclapse_gui_front.so 755
install_capture_daemon
install_payload ../daemon/video/frame_rate/integer_fps_profiles.py /data/magiclapse/integer_fps_profiles.py
install_payload ../daemon/magiclapse-live-mux /data/magiclapse/magiclapse-live-mux 755
install_payload ../daemon/libmagiclapse_heif.so /data/magiclapse/libmagiclapse_heif.so 755
if adb -s "$SER" shell 'pid=$(systemctl show -P MainPID dji_camera3.service) &&
    test "$pid" -gt 1 && test "$(cat /run/magiclapse-photo/live.pid 2>/dev/null)" = "$pid"'; then
    update_photo_runtime
else
    install_payload ../daemon/libmagiclapse_photo_app.so "$photo_app" 755
fi
install_payload ../daemon/libmagiclapse_qmmf_capture.so "$qmmf_capture" 755
install_payload ../daemon/libmagiclapse_integer_video.so /data/magiclapse/libmagiclapse_integer_video.so 755
install_payload ../daemon/libmagiclapse_video_log_native.so /data/magiclapse/libmagiclapse_video_log_native.so 755
install_payload video-log-runtime.sh /data/magiclapse/dlog-runtime.sh
install_payload photo-app-runtime.sh /data/magiclapse/live-photo-runtime.sh
install_payload integer-fps-runtime.sh /data/magiclapse/integer-fps-runtime.sh
install_payload ../daemon/magiclapse.service /etc/systemd/system/magiclapse.service
install_payload ../daemon/magiclapse-preview.service /etc/systemd/system/magiclapse-preview.service
gui_config install

echo "== 4/5 start photo features and recording color profiles"
adb -s "$SER" shell 'systemctl daemon-reload &&
    (systemctl is-enabled --quiet magiclapse.service || systemctl enable magiclapse.service) &&
    systemctl restart magiclapse.service && systemctl is-active --quiet magiclapse.service'
adb -s "$SER" shell 'set -e; umask 077; p=/data/magiclapse/preview-compaction.enabled;
    test ! -L "$p"; if [ -e "$p" ]; then test -f "$p"; else : > "$p"; fi;
    systemctl restart magiclapse-preview.service; systemctl is-active --quiet magiclapse-preview.service'
adb -s "$SER" shell "sh /data/magiclapse/dlog-runtime.sh $video_log_start_mode"
adb -s "$SER" shell 'sh /data/magiclapse/live-photo-runtime.sh start'
adb -s "$SER" shell 'sh /data/magiclapse/integer-fps-runtime.sh start'
adb -s "$SER" shell 'set -e
    p=/data/magiclapse/native-heif.enabled
    created=0
    test ! -L "$p"
    if [ -e "$p" ]; then
        test -f "$p" && test "$(stat -c "%u:%a:%s" "$p")" = 0:600:0
    else
        (umask 077; set -C; : > "$p")
        created=1
    fi
    for attempt in $(seq 1 18); do
        pid=$(systemctl show -P MainPID qmmf-server.service)
        if [ "$pid" -gt 1 ] &&
           [ "$(cat /run/magiclapse-native-heif/disk.pid 2>/dev/null || true)" = "$pid" ] &&
           grep -q "\"native_heif_ready\": 1" /run/magiclapse/status.json; then
            exit 0
        fi
        sleep 1
    done
    if [ "$created" = 1 ]; then rm -f "$p"; fi
    echo "Native HEIC did not become ready" >&2
    exit 1'
adb -s "$SER" shell 'set -e;
    umask 077; p=/data/magiclapse/dlog.enabled;
    test ! -L "$p"; if [ -e "$p" ]; then test -f "$p"; else : > "$p"; fi'

echo "== 5/5 reload both displays"
reload_rear_gui
reload_front_gui
echo 'Action 5 deployment complete'
