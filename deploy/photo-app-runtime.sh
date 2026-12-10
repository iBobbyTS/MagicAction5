#!/bin/sh
# Install the native still-photo hooks in dji_camera3.
set -eu
mode=${1:-start}
unit=dji_camera3.service
dir=/etc/systemd/system/$unit.d
conf=$dir/96-magic-action5-live-photo.conf
marker='# MagicAction5 Live Photo'
lib="/data/magiclapse/libmagiclapse_photo_app.so"
if [ -f "/data/magiclapse/libmagiclapse_live_photo.so" ] && [ ! -L "/data/magiclapse/libmagiclapse_live_photo.so" ]; then
    lib="/data/magiclapse/libmagiclapse_live_photo.so"
fi
runtime=/run/magiclapse-photo
timer=magiclapse-live-photo-restore
original=libdcam_hook.so:libqcom_adapter.so:libdcam_prod_hook.so

test "$(getprop ro.product.name)" = qcs8550_ac204
if [ "$mode" = rollback ]; then
    rm -f "$runtime/live.enabled" "$runtime/live.warm"
    if [ -e "$conf" ]; then
        test ! -L "$conf"
        grep -qFx "$marker" "$conf"
        rm -f "$conf"
        systemctl daemon-reload
        timeout 15 systemctl restart "$unit"
    fi
    exit 0
fi
test "$mode" = start

ready() {
    pid=$(systemctl show -P MainPID "$unit")
    [ "$pid" -gt 1 ] && [ -r "$runtime/live.pid" ] &&
        [ "$(cat "$runtime/live.pid")" = "$pid" ] &&
        [ "$(readlink "/proc/$pid/exe")" = /usr/bin/dji_camera3 ] &&
        grep -Fq " $lib" "/proc/$pid/maps" &&
        ! grep -Fq " $lib (deleted)" "/proc/$pid/maps" &&
        systemctl is-active --quiet "$unit"
}

test -f "$lib" && test ! -L "$lib"
test "$(sha256sum /usr/lib/libgst_frwk_base.so | cut -d' ' -f1)" = 3e4c81ecde3b9fed05066fa683e468a8e3ba4134e1a0e3ffab0b463598e94ea6
if [ -e "$conf" ]; then
    test ! -L "$conf"
    grep -qFx "$marker" "$conf"
    if ready; then exit 0; fi
fi
sh /data/magiclapse/dlog-runtime.sh preflight
timeout 5 /usr/bin/python3 -I -B /data/magiclapse/camera_control.py --check-idle
test ! -e "$runtime/live.frames.tmp"
pid=$(systemctl show -P MainPID "$unit")
value=$(tr '\000' '\n' < "/proc/$pid/environ" | sed -n 's/^LD_PRELOAD=//p')
case "$value" in
    "$original"|"$lib:$original") ;;
    *) echo 'Unexpected stock dji_camera3 preload' >&2; exit 1 ;;
esac
mkdir -p "$dir"
test ! -L "$dir" && test ! -L "$conf"
systemd-run --quiet --unit="$timer" --on-active=55s --timer-property=AccuracySec=1s \
    /bin/sh /data/magiclapse/live-photo-runtime.sh rollback
systemctl is-active --quiet "$timer.timer"
cat > "$conf.tmp" <<UNIT
$marker
[Service]
RuntimeDirectory=magiclapse-photo
RuntimeDirectoryMode=0700
RuntimeDirectoryPreserve=restart
Environment="LD_PRELOAD=$lib:$original"
UNIT
mv "$conf.tmp" "$conf"
systemctl daemon-reload
timeout 15 systemctl restart "$unit"
for attempt in 1 2 3 4 5 6 7 8 9 10 11 12; do
    if ready && timeout 4 /usr/bin/python3 -I -B /data/magiclapse/camera_control.py --check-idle; then
        systemctl stop "$timer.timer"
        exit 0
    fi
    sleep 1
done
systemctl stop "$timer.timer"
sh /data/magiclapse/live-photo-runtime.sh rollback
exit 1
