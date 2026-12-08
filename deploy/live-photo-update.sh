#!/bin/sh
# Replace the existing camera modules while keeping their service configuration.
set -eu
unit=dji_camera3.service
recorder=qmmf-server.service
root=/data/magiclapse
lib=$root/libmagiclapse_live_photo.so
candidate=$lib.candidate
sensor=$root/libmagiclapse_integer_sensor.so
replace_sensor=${1:-0}
timer=magiclapse-live-update-restore
check_idle() {
    timeout 4 /usr/bin/python3 -I -B "$root/camera_control.py" --check-idle
}
buffers_ready() {
    available=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)
    contiguous=$(awk '/^CmaFree:/ { print $2 }' /proc/meminfo)
    [ "$available" -ge 1700000 ] && [ "$contiguous" -ge 131072 ]
}
start_apps() {
    timeout 15 systemctl start "$recorder"
    timeout 15 systemctl start "$unit"
}

test "$(getprop ro.product.name)" = qcs8550_ac204
test "$(sha256sum /usr/lib/libgst_frwk_base.so | cut -d' ' -f1)" = 3e4c81ecde3b9fed05066fa683e468a8e3ba4134e1a0e3ffab0b463598e94ea6
test ! -L "$root" && test ! -L "$lib" && test ! -L "$candidate" && test -x "$lib" && test -x "$candidate"
test ! -e /run/magiclapse-photo/live.frames.tmp
case "$replace_sensor" in 0|1) ;; *) exit 2 ;; esac
systemctl is-active --quiet "$unit"
systemctl is-active --quiet "$recorder"
pid=$(systemctl show -P MainPID "$unit")
test "$pid" -gt 1
test "$(cat /run/magiclapse-photo/live.pid)" = "$pid"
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
        4c7c83e8ed5b2771fe05d53b5c2893c6802d5ce274e4e0a75d2f96bf259ab6a9:/usr/lib/gstreamer-1.0/libgstdjiqmmfsrc.so; do
        digest=$(sha256sum "${entry#*:}")
        test "${digest%% *}" = "${entry%%:*}"
    done
    sensor_backup=$(mktemp "$root/.sensor-restore.XXXXXX")
    cp "$sensor" "$sensor_backup"
    chmod 755 "$sensor_backup"
fi
backup=$(mktemp "$root/.live-photo-restore.XXXXXX")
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
        [ "$(cat /run/magiclapse-photo/live.pid 2>/dev/null || true)" = "$fresh" ] &&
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
