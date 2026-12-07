#!/bin/sh
# Replace just the existing Live Photo module and preserve the active camera service configuration.
set -eu
unit=dji_camera3.service
recorder=qmmf-server.service
root=/data/magiclapse
lib=$root/libmagiclapse_live_photo.so
candidate=$lib.candidate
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
systemctl is-active --quiet "$unit"
systemctl is-active --quiet "$recorder"
pid=$(systemctl show -P MainPID "$unit")
test "$pid" -gt 1
test "$(cat /run/magiclapse-photo/live.pid)" = "$pid"
grep -Fq " $lib" "/proc/$pid/maps"
! grep -Fq " $lib (deleted)" "/proc/$pid/maps"
check_idle
if cmp -s "$lib" "$candidate"; then
    rm -f "$candidate"
    exit 0
fi

backup=$(mktemp "$root/.live-photo-restore.XXXXXX")
cp "$lib" "$backup"
chmod 755 "$backup"
systemd-run --quiet --unit="$timer" --on-active=95s --timer-property=AccuracySec=1s \
    /bin/sh -c 'set -e; mv -f "$1" "$2"; systemctl start "$3"; systemctl restart "$4"' \
    restore "$backup" "$lib" "$recorder" "$unit"
systemctl is-active --quiet "$timer.timer"
timeout 12 systemctl stop "$unit"
if ! buffers_ready; then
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
    exit 1
fi
mv -f "$candidate" "$lib"
start_apps
for i in 1 2 3 4 5 6; do
    fresh=$(systemctl show -P MainPID "$unit")
    if [ "$fresh" -gt 1 ] && [ "$fresh" != "$pid" ] &&
        [ "$(cat /run/magiclapse-photo/live.pid 2>/dev/null || true)" = "$fresh" ] &&
        grep -Fq " $lib" "/proc/$fresh/maps" && check_idle; then
        systemctl stop "$timer.timer"
        rm -f "$backup"
        printf 'Live Photo loaded in camera service PID %s\n' "$fresh"
        exit 0
    fi
    sleep 1
done
systemctl stop "$timer.timer"
timeout 32 systemctl start "$timer.service"
exit 1
