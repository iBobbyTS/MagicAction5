#!/bin/bash
# 部署全套到相机（ADB serial 固定，切勿指到 Pocket 4P）
# 用法: ./deploy.sh [serial] [--rear-gui-only|--photo-runtime-only]，默认 123456789ABCDEF
set -eo pipefail
cd "$(dirname "$0")"
SER="${1:-123456789ABCDEF}"
MODE="${2:-}"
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

photo_app=/data/magicaction5/libmagicaction5_photo_app.so
qmmf_capture=/data/magicaction5/libmagicaction5_qmmf_capture.so
update_photo_runtime() {
    local source=../daemon/libmagicaction5_photo_app.so live="$photo_app"
    local sensor_source=../daemon/libmagicaction5_qmmf_capture.so sensor="$qmmf_capture"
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
    local root=/data/magicaction5 relative
    # Install all daemon imports before replacing any of the service entry points.
    adb -s "$SER" shell '
        set -e
        cd /data/magicaction5
        for dir in photo photo/bracket photo/heic photo/live_photo photo/raw video video/color video/frame_rate; do
            test ! -L "$dir"
            mkdir -p "$dir"
        done
    '
    for relative in camera_control.py control_socket.py \
        photo/interval.py photo/interval_power.py photo/media.py photo/preview.py photo/resources.py photo/session.py photo/settings.py \
        photo/bracket/photo_bracket.py photo/bracket/burst_profiles.py photo/heic/heif_dng.py photo/heic/heif_service.py \
        photo/live_photo/live_photo_pair.py photo/live_photo/live_photo_service.py \
        photo/raw/preview_compactor.py photo/raw/selection.py \
        video/color/video_color.py video/color/preview_hdr.py video/color/preview_lut.py video/color/video_settings_markers.py \
        video/frame_rate/integer_fps_profiles.py; do
        install_payload "../daemon/$relative" "$root/$relative"
    done
    install_payload ../daemon/photo/heic/heif_grid.py "$root/heif_grid.py"
    install_payload ../daemon/photo/raw/preview_compactor.py "$root/preview_compactor.py"
    # Vendor cubes stay local. Without a verified pair use the existing assist.
    # The optional *.plf tables are the full-resolution sources for the
    # low-rate video; without them the proxy stays exactly as the camera
    # recorded it.
    if [ -n "${MAGICACTION5_LUT_DIR:-}" ]; then
        for profile in dlog clog2; do
            install_payload "$MAGICACTION5_LUT_DIR/$profile.vig" "$root/video/color/$profile.vig" 600
            if [ -f "$MAGICACTION5_LUT_DIR/$profile.plf" ]; then
                install_payload "$MAGICACTION5_LUT_DIR/$profile.plf" "$root/video/color/$profile.plf" 600
            fi
        done
        if [ -f "$MAGICACTION5_LUT_DIR/clog2-hdr.vig" ]; then
            install_payload "$MAGICACTION5_LUT_DIR/clog2-hdr.vig" "$root/video/color/clog2-hdr.vig" 600
        fi
        if [ -f "$MAGICACTION5_LUT_DIR/dlog-from-clog2.vig" ]; then
            install_payload "$MAGICACTION5_LUT_DIR/dlog-from-clog2.vig" "$root/video/color/dlog-from-clog2.vig" 600
        fi
    fi
    install_payload ../daemon/magicaction5.py "$root/magicaction5.py"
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
        status=$(adb -s "$SER" shell 'cat /run/magicaction5-gui-front/status.json 2>/dev/null') || status=''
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
    local state=/run/magicaction5-gui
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
if [ -n "$MODE" ]; then
    adb -s "$SER" shell 'test -f /etc/systemd/system/qmmf-server.service.d/95-magic-action5-video-log.conf &&
        test -f /etc/initscripts/data-init.ma5-original' || {
        echo "Run a full deployment to migrate the camera startup first" >&2
        exit 1
    }
fi
if [ "$MODE" = --photo-runtime-only ]; then
    adb -s "$SER" shell 'test -S /run/magicaction5/command.sock &&
        test -f /data/magicaction5/libmagicaction5_photo_app.so &&
        systemctl is-active --quiet magicaction5.service' || {
        echo 'Run a full MagicAction5 deployment before using a partial update' >&2
        exit 1
    }
    adb -s "$SER" shell -T 'sh -s preflight' < video-log-runtime.sh
    adb -s "$SER" shell "test ! -L /data/magicaction5 && test -f '$photo_app'"
    install_capture_daemon
    install_payload ../daemon/libmagicaction5_heif.so /data/magicaction5/libmagicaction5_heif.so 755
    install_payload ../daemon/magicaction5-live-mux /data/magicaction5/magicaction5-live-mux 755
    install_payload video-log-runtime.sh /data/magicaction5/video-log-runtime.sh
    update_photo_runtime
    adb -s "$SER" shell 'systemctl try-restart magicaction5-preview.service magicaction5.service'
    exit 0
fi
if [ "$MODE" = --rear-gui-only ]; then
    adb -s "$SER" shell 'test -S /run/magicaction5/command.sock &&
        grep -qF "\"control\": 1" /run/magicaction5/status.json' || {
        echo 'Run a full deployment once to install the shared command socket' >&2
        exit 1
    }
    adb -s "$SER" shell 'grep -qF /data/magicaction5/libmagicaction5_gui.so /etc/disp0_plugins_config.json'
    install_payload ../gui/libmagicaction5_gui.so /data/magicaction5/libmagicaction5_gui.so 755
    reload_rear_gui
    exit 0
fi

echo "== 2/5 check firmware, idle camera, and original GUI configurations"
adb -s "$SER" shell -T 'sh -s preflight' < video-log-runtime.sh
adb -s "$SER" shell -T 'sh -s check' < camera-boot.sh
adb -s "$SER" shell 'test ! -e /run/magicaction5-native-heif/shutter' || {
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
video_log_hash=$(shasum -a 256 ../daemon/libmagicaction5_video_log_native.so | cut -d' ' -f1)
if ! adb -s "$SER" shell "sha256sum /data/magicaction5/libmagicaction5_video_log_native.so 2>/dev/null | grep -q '^$video_log_hash '"; then
    adb -s "$SER" shell 'test ! -e /run/magicaction5-video-log/armed' || {
        echo 'Select a stock color before replacing the loaded recording color library' >&2
        exit 1
    }
fi
video_log_start_mode=start
clear_standby_debug_bit

echo "== 3/5 install both GUI plugins and camera services"
adb -s "$SER" shell 'test ! -L /data/magicaction5 && mkdir -p /data/magicaction5 /data/local/tmp'
install_payload ../gui/libmagicaction5_gui.so /data/magicaction5/libmagicaction5_gui.so 755
install_payload ../gui/libmagicaction5_gui.so /data/magicaction5/libmagicaction5_gui_front.so 755
install_capture_daemon
install_payload ../daemon/video/frame_rate/integer_fps_profiles.py /data/magicaction5/integer_fps_profiles.py
install_payload ../daemon/magicaction5-live-mux /data/magicaction5/magicaction5-live-mux 755
install_payload ../daemon/libmagicaction5_heif.so /data/magicaction5/libmagicaction5_heif.so 755
if adb -s "$SER" shell 'pid=$(systemctl show -P MainPID dji_camera3.service) &&
    test "$pid" -gt 1 && test "$(cat /run/magicaction5-photo/live.pid 2>/dev/null)" = "$pid"'; then
    update_photo_runtime
else
    install_payload ../daemon/libmagicaction5_photo_app.so "$photo_app" 755
fi
install_payload ../daemon/libmagicaction5_qmmf_capture.so "$qmmf_capture" 755
install_payload ../daemon/libmagicaction5_integer_video.so /data/magicaction5/libmagicaction5_integer_video.so 755
install_payload ../daemon/libmagicaction5_video_log_native.so /data/magicaction5/libmagicaction5_video_log_native.so 755
install_payload video-log-runtime.sh /data/magicaction5/video-log-runtime.sh
install_payload photo-app-runtime.sh /data/magicaction5/photo-app-runtime.sh
install_payload integer-fps-runtime.sh /data/magicaction5/integer-fps-runtime.sh
install_payload ../daemon/magicaction5.service /etc/systemd/system/magicaction5.service
install_payload ../daemon/magicaction5-preview.service /etc/systemd/system/magicaction5-preview.service
gui_config install

echo "== 4/5 start photo features and recording color profiles"
adb -s "$SER" shell 'systemctl daemon-reload &&
    (systemctl is-enabled --quiet magicaction5.service || systemctl enable magicaction5.service) &&
    systemctl restart magicaction5.service && systemctl is-active --quiet magicaction5.service'
adb -s "$SER" shell 'set -e; umask 077; p=/data/magicaction5/preview-compaction.enabled;
    test ! -L "$p"; if [ -e "$p" ]; then test -f "$p"; else : > "$p"; fi;
    systemctl restart magicaction5-preview.service; systemctl is-active --quiet magicaction5-preview.service'
adb -s "$SER" shell "sh /data/magicaction5/video-log-runtime.sh $video_log_start_mode"
adb -s "$SER" shell 'sh /data/magicaction5/photo-app-runtime.sh start'
adb -s "$SER" shell 'sh /data/magicaction5/integer-fps-runtime.sh start'
adb -s "$SER" shell 'set -e
    p=/data/magicaction5/native-heif.enabled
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
           [ "$(cat /run/magicaction5-native-heif/disk.pid 2>/dev/null || true)" = "$pid" ] &&
           grep -q "\"native_heif_ready\": 1" /run/magicaction5/status.json; then
            exit 0
        fi
        sleep 1
    done
    if [ "$created" = 1 ]; then rm -f "$p"; fi
    echo "Native HEIC did not become ready" >&2
    exit 1'
adb -s "$SER" shell -T 'sh -s install' < camera-boot.sh
adb -s "$SER" shell 'rm -f /data/magicaction5/video-log.enabled'

echo "== 5/5 reload both displays"
reload_rear_gui
reload_front_gui
echo 'Action 5 deployment complete'
