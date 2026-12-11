#!/bin/sh
# Replace the existing camera modules while keeping their service configuration.
set -eu
unit=dji_camera3.service
recorder=qmmf-server.service
root=/data/magicaction5
lib="$root/libmagicaction5_photo_app.so"
candidate=$lib.candidate
sensor="$root/libmagicaction5_qmmf_capture.so"
replace_sensor=${1:-0}
timer=magicaction5-photo-runtime-update-restore
check_idle() {
    timeout 4 /usr/bin/python3 -I -B "$root/camera_control.py" --check-idle
}
buffers_ready() {
    available=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)
    contiguous=$(awk '/^CmaFree:/ { print $2 }' /proc/meminfo)
    [ "$available" -ge 1700000 ] &&
        { [ "$contiguous" -ge 131072 ] || /bin/sh "$root/video-log-runtime.sh" camera-dma-released; }
}
start_apps() {
    timeout 15 systemctl start "$recorder"
    timeout 15 systemctl start "$unit"
}

test "$(getprop ro.product.name)" = qcs8550_ac204
for entry in \
    da7713234f19353054fd9faede2fa9feb211a99564ba4352d796d538cf9c859f:/usr/lib/libdcam_camera_service_server.so \
    3e4c81ecde3b9fed05066fa683e468a8e3ba4134e1a0e3ffab0b463598e94ea6:/usr/lib/libgst_frwk_base.so \
    47446eafb62c854b64473e9c7666fe364964153e189ea666d8366e35521586f0:/usr/lib/libdcam_frwk_gst_eng.so \
    4c7c83e8ed5b2771fe05d53b5c2893c6802d5ce274e4e0a75d2f96bf259ab6a9:/usr/lib/gstreamer-1.0/libgstdjiqmmfsrc.so \
    a3711978fcb9ee3e9a7a0a3aa6a3357fc195b1861716b058438a54bd2e589db0:/usr/lib/libdcam_cs_topmode_common_still.so \
    585520cf4e8620fdd4560e0647c19b344e5885d8dd0e78ff663915d4555c4a09:/usr/lib/libdcam_topmode_comm.so \
    7e4a76b751655948e717cad49bd530193b92fb5c74564b54c63a6785d03c874d:/usr/lib/libdcam_camdev.so \
    d072ae7993dea3d58f65cf1dc2aac458190880cffa6bac70aab8d6573e9908b3:/usr/lib/libdcam_base.so \
    08dc8ead069a96dded0c000a5d75e09e0989784d80212f16e52ef2abf696c08d:/usr/lib/libdcam_state_util.so \
    82b0c3b71065616cbb2de6cc2ad3b355222a6250020252080b24086fb9c61184:/usr/lib/libdcam_cs_cbb.so \
    8d406edecd75d3cb36f7480a4026df29359c75479b80dec50130eb13b13dde96:/usr/lib/libdcam_storage_dev.so \
    6a916de84dbd928b2fa378eb7d866bdecca097671901093bcf605a586919aba2:/usr/lib/libdcam_fnm.so \
    5fbd1e1d231aca5dac564b7ee51f08edae8a34751aaf14bfe900fef04f424b23:/usr/lib/libdcam_demuxer.so \
    5de6a7ac3ebaa22f4449ad815c1046ce43f0bd5c8c4ff967e73e186c30bdc3e3:/usr/lib/libdcam_muxer.so \
    0c563816644441057a9fa0a63f0b1611541cbca7531e18c6779dd1066d43ccb5:/usr/lib/libdcam_fnm_ent2.so \
    a3e4603ff6ee0cff5f38bf9fcdc41a4bcaa8a776c1ac866fd28b47daf14f6038:/usr/lib/libdcam_media_file_mgr_service.so; do
    digest=$(sha256sum "${entry#*:}")
    if [ "${digest%% *}" != "${entry%%:*}" ]; then
        printf 'Unexpected camera library: %s\n' "${entry#*:}" >&2
        exit 1
    fi
done
test ! -L "$root" && test ! -L "$lib" && test ! -L "$candidate" && test -x "$lib" && test -x "$candidate"
test ! -e /run/magicaction5-photo/live.frames.tmp
case "$replace_sensor" in 0|1) ;; *) exit 2 ;; esac
systemctl is-active --quiet "$unit"
systemctl is-active --quiet "$recorder"
pid=$(systemctl show -P MainPID "$unit")
test "$pid" -gt 1
test "$(cat /run/magicaction5-photo/live.pid)" = "$pid"
grep -Fq " $lib" "/proc/$pid/maps"
! grep -Fq " $lib (deleted)" "/proc/$pid/maps"
check_idle
if [ "$replace_sensor" = 0 ] && cmp -s "$lib" "$candidate"; then
    rm -f "$candidate"
    exit 0
fi

old_recorder=$(systemctl show -P MainPID "$recorder")
sensor_backup=
if [ "$replace_sensor" = 1 ]; then
    test ! -L "$sensor" && test ! -L "$sensor.candidate"
    test -x "$sensor" && test -x "$sensor.candidate" && test "$old_recorder" -gt 1
    grep -Fq " $sensor" "/proc/$old_recorder/maps"
    ! grep -Fq " $sensor (deleted)" "/proc/$old_recorder/maps"
    for entry in \
        0a7849e665894a0d228cef5b54e7d6663abb1d73b5403736887f80a1755c80db:/usr/lib/libqmmf_recorder_service.so \
        a9af3babc6333e812d85473f9f65e19e110fc94bfdfe2d04dd066d8c37f7652f:/usr/lib/libqmmf_recorder_client.so \
        88e1f68458e2f13afc0c9dfed669b673603d6bd7511316d391ca6a9b79d85340:/usr/lib/libqmmf_camera_adaptor.so \
        85b358c31b43804faa69ed1df3398fa1c269ae69a7a826336e02f2111e073fb3:/usr/lib/libqmmf_memory_interface.so \
        015e5ba2e0c99671cfe8a61ef8bb98555f57a0911d1fee9501ffa9764154658b:/usr/lib/libgbm.so \
        2f57a20c89b79f3e9d88921f8536facd5d1621119f2645918cacf226501231f9:/usr/lib/hw/com.qti.chi.override.so; do
        digest=$(sha256sum "${entry#*:}")
        test "${digest%% *}" = "${entry%%:*}"
    done
    sensor_backup=$(mktemp "$root/.sensor-restore.XXXXXX")
    cp "$sensor" "$sensor_backup"
    chmod 755 "$sensor_backup"
fi
backup=$(mktemp "$root/.photo-app-restore.XXXXXX")
cp "$lib" "$backup"
chmod 755 "$backup"
systemd-run --quiet --unit="$timer" --on-active=95s --timer-property=AccuracySec=1s \
    /bin/sh -c 'set -e
        if [ -n "$5" ]; then
            timeout 12 systemctl stop "$4"
            timeout 15 systemctl stop "$3"
            mv -f "$5" "$6"
        fi
        mv -f "$1" "$2"
        timeout 15 systemctl start "$3"
        timeout 15 systemctl restart "$4"' \
    restore "$backup" "$lib" "$recorder" "$unit" "$sensor_backup" "$sensor"
systemctl is-active --quiet "$timer.timer"
timeout 12 systemctl stop "$unit"
if [ "$replace_sensor" = 1 ] || ! buffers_ready; then
    # The recorder may retain capture buffers after the app stops.
    timeout 12 systemctl stop "$recorder"
    for i in 1 2 3 4 5 6; do
        if buffers_ready; then break; fi
        sleep 1
    done
fi
if ! buffers_ready; then
    printf 'Live Photo buffers not ready: MemAvailable=%s KiB, CmaFree=%s KiB\n' "$available" "$contiguous" >&2
    start_apps
    systemctl stop "$timer.timer"
    rm -f "$backup" "$candidate"
    if [ -n "$sensor_backup" ]; then rm -f "$sensor_backup" "$sensor.candidate"; fi
    exit 1
fi
if [ "$replace_sensor" = 1 ]; then mv -f "$sensor.candidate" "$sensor"; fi
mv -f "$candidate" "$lib"
start_apps
for i in 1 2 3 4 5 6; do
    fresh=$(systemctl show -P MainPID "$unit")
    if [ "$replace_sensor" = 1 ]; then
        fresh_recorder=$(systemctl show -P MainPID "$recorder")
        if ! { [ "$fresh_recorder" -gt 1 ] && [ "$fresh_recorder" != "$old_recorder" ] &&
               grep -Fq " $sensor" "/proc/$fresh_recorder/maps"; }; then
            sleep 1
            continue
        fi
    fi
    if [ "$fresh" -gt 1 ] && [ "$fresh" != "$pid" ] &&
        [ "$(cat /run/magicaction5-photo/live.pid 2>/dev/null || true)" = "$fresh" ] &&
        grep -Fq " $lib" "/proc/$fresh/maps" && check_idle; then
        systemctl stop "$timer.timer"
        rm -f "$backup"
        if [ -n "$sensor_backup" ]; then rm -f "$sensor_backup"; fi
        printf 'Live Photo loaded in camera service PID %s\n' "$fresh"
        exit 0
    fi
    sleep 1
done
systemctl stop "$timer.timer"
timeout 32 systemctl start "$timer.service"
exit 1
