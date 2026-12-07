#!/bin/sh
# Run on AC204. The rear GUI recreates the runtime override after a normal start.
set -eu
conf=/run/systemd/system/qmmf-server.service.d/95-magic-action5-dlog.conf
legacy=/run/systemd/system/dji_camera3.service.d/95-magic-action5-dlog.conf
lib=/data/magiclapse/libmagiclapse_dlog.so
fps_sensor=/data/magiclapse/libmagiclapse_integer_sensor.so
fps_conf=/etc/systemd/system/qmmf-server.service.d/94-magic-action5-integer-fps.conf
runtime=/run/magiclapse-dlog
enabled=/data/magiclapse/dlog.enabled
mode=${1:-start}

check_firmware() {
    [ "$(getprop ro.product.name)" = qcs8550_ac204 ]
    for entry in \
        0439c2b5cc867ec914bc16d8ce85a49f6b849822abae780fae149133b3bb5953:/usr/lib/hw/camera.qcom.so \
        021e076ef1e721926f8e3873f5b390ec43dc18e9078e776fb9ff880cf9d9f9cc:/usr/lib/camera/com.qti.tuned.ofilm_ov50h40.bin; do
        result=$(sha256sum "${entry#*:}")
        [ "${result%% *}" = "${entry%%:*}" ]
    done
    [ "$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)" -ge 850000 ]
    [ "$(cat /sys/class/thermal/thermal_zone60/type)" = camera-0 ]
    [ "$(cat /sys/class/thermal/thermal_zone60/temp)" -lt 65000 ]
}

if [ "$mode" = preflight ]; then
    check_firmware
    exit 0
fi

exec 9>/run/magiclapse-dlog.lock
if [ "$mode" = rollback ] || [ "$mode" = recover ]; then
    flock -x 9
else
    flock -xn 9
fi

remove_override() {
    if [ -f "$1" ]; then
        grep -qFx '# MagicAction5 D-Log' "$1"
        rm -f "$1"
    fi
}

write_override() {
    preload="$lib:libqcom_adapter.so"
    if [ -f "$fps_conf" ] && [ -r "$fps_sensor" ]; then
        grep -qFx '# MagicAction5 integer fps' "$fps_conf"
        preload="$fps_sensor:$preload"
    fi
    cat > "$conf" <<UNIT
# MagicAction5 D-Log
[Service]
RuntimeDirectory=magiclapse-dlog
RuntimeDirectoryMode=0700
Environment="LD_PRELOAD=$preload"
UNIT
}

if [ "$mode" = fps-compose ]; then
    if [ -f "$conf" ]; then
        grep -qFx '# MagicAction5 D-Log' "$conf"
        write_override
    fi
    exit 0
fi

if [ "$mode" = rollback ] || [ "$mode" = recover ]; then
    if [ "$mode" = recover ]; then rm -f "$enabled"; fi
    rm -f "$runtime/ready" "$runtime/clog2-ready" "$runtime/armed" "$runtime/pending"
    if [ -f "$conf" ]; then
        remove_override "$conf"
        remove_override "$legacy"
        systemctl daemon-reload
        timeout 12 systemctl stop dji_camera3.service
        timeout 15 systemctl restart qmmf-server.service
        timeout 15 systemctl start dji_camera3.service
    elif [ -f "$legacy" ]; then
        remove_override "$legacy"
        systemctl daemon-reload
        timeout 15 systemctl restart dji_camera3.service
    fi
    exit 0
fi
case "$mode" in
    start|refresh) ;;
    boot)
        [ -f "$enabled" ] && [ ! -L "$enabled" ]
        mkdir /run/magiclapse-dlog-attempted
        brightness=/sys/class/backlight/panel0-backlight/brightness
        retire=/sys/class/drm/sde-crtc-0/retire_frame_event
        [ "$(cat "$brightness")" -gt 0 ]
        previous=$(cat "$retire")
        sleep 1
        [ "$(cat "$brightness")" -gt 0 ] && [ "$(cat "$retire")" != "$previous" ]
        ;;
    *) exit 2 ;;
esac
check_firmware
[ -r "$lib" ] && [ ! -L "$lib" ]

ready() {
    pid=$(systemctl show -P MainPID qmmf-server.service)
    [ "$pid" -gt 1 ] && [ -r "$runtime/ready" ] && [ -f "$runtime/clog2-ready" ] &&
        [ "$(cat "$runtime/ready")" = "$pid" ] &&
        grep -Fq " $lib" "/proc/$pid/maps" &&
        ! grep -Fq " $lib (deleted)" "/proc/$pid/maps" &&
        systemctl is-active --quiet qmmf-server.service &&
        systemctl is-active --quiet dji_camera3.service
}

if ready; then
    if [ "$mode" = refresh ]; then
        timeout 4 /usr/bin/python3 -I -B /data/magiclapse/camera_control.py --check-idle
        timeout 15 systemctl restart dji_camera3.service
        ready
    fi
    exit 0
fi
[ ! -e "$runtime/armed" ] && [ ! -e "$runtime/pending" ]
timeout 4 /usr/bin/python3 -I -B /data/magiclapse/camera_control.py --check-idle
if [ "$mode" = boot ]; then [ "$(cat "$brightness")" -gt 0 ]; fi
if [ -e "$conf" ]; then grep -qFx '# MagicAction5 D-Log' "$conf"; fi
if [ -e "$legacy" ]; then grep -qFx '# MagicAction5 D-Log' "$legacy"; fi
mkdir -p "$(dirname "$conf")"
systemd-run --quiet --unit=magiclapse-dlog-restore --on-active=55s --timer-property=AccuracySec=1s \
    /bin/sh /data/magiclapse/dlog-runtime.sh recover
systemctl is-active --quiet magiclapse-dlog-restore.timer
rm -f "$runtime/ready" "$runtime/clog2-ready"
write_override
remove_override "$legacy"
systemctl daemon-reload
timeout 12 systemctl stop dji_camera3.service
timeout 15 systemctl restart qmmf-server.service
timeout 15 systemctl start dji_camera3.service
for attempt in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16; do
    if ready; then
        systemctl stop magiclapse-dlog-restore.timer
        exit 0
    fi
    sleep 1
done
systemctl stop magiclapse-dlog-restore.timer
flock -u 9
systemctl start magiclapse-dlog-restore.service
exit 1
