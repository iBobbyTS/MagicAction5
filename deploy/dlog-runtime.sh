#!/bin/sh
# Run on AC204. Runtime overrides disappear on reboot.
set -eu
conf=/run/systemd/system/qmmf-server.service.d/95-magic-action5-dlog.conf
legacy=/run/systemd/system/dji_camera3.service.d/95-magic-action5-dlog.conf
lib=/data/magiclapse/libmagiclapse_dlog.so
runtime=/run/magiclapse-dlog

remove_override() {
    if [ -f "$1" ]; then
        grep -qFx '# MagicAction5 D-Log' "$1"
        rm -f "$1"
    fi
}

if [ "${1:-}" = rollback ]; then
    rm -f "$runtime/ready" "$runtime/armed" "$runtime/pending"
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
[ "$(getprop ro.product.name)" = qcs8550_ac204 ]
for entry in \
    0439c2b5cc867ec914bc16d8ce85a49f6b849822abae780fae149133b3bb5953:/usr/lib/hw/camera.qcom.so \
    021e076ef1e721926f8e3873f5b390ec43dc18e9078e776fb9ff880cf9d9f9cc:/usr/lib/camera/com.qti.tuned.ofilm_ov50h40.bin; do
    result=$(sha256sum "${entry#*:}")
    [ "${result%% *}" = "${entry%%:*}" ]
done
[ -r "$lib" ]
[ "$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)" -ge 850000 ]
[ "$(cat /sys/class/thermal/thermal_zone60/type)" = camera-0 ]
[ "$(cat /sys/class/thermal/thermal_zone60/temp)" -lt 65000 ]
[ ! -e "$runtime/armed" ] && [ ! -e "$runtime/pending" ]
if [ -e "$conf" ]; then grep -qFx '# MagicAction5 D-Log' "$conf"; fi
if [ -e "$legacy" ]; then grep -qFx '# MagicAction5 D-Log' "$legacy"; fi
mkdir -p "$(dirname "$conf")"
systemd-run --quiet --unit=magiclapse-dlog-restore --on-active=55s --timer-property=AccuracySec=1s \
    /bin/sh /data/magiclapse/dlog-runtime.sh rollback
systemctl is-active --quiet magiclapse-dlog-restore.timer
rm -f "$runtime/ready"
cat > "$conf" <<'UNIT'
# MagicAction5 D-Log
[Service]
RuntimeDirectory=magiclapse-dlog
RuntimeDirectoryMode=0700
Environment="LD_PRELOAD=/data/magiclapse/libmagiclapse_dlog.so:libqcom_adapter.so"
UNIT
remove_override "$legacy"
systemctl daemon-reload
timeout 12 systemctl stop dji_camera3.service
timeout 15 systemctl restart qmmf-server.service
timeout 15 systemctl start dji_camera3.service
pid=$(systemctl show -P MainPID qmmf-server.service)
[ "$pid" -gt 1 ]
for attempt in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16; do
    if [ -r "$runtime/ready" ] && [ "$(cat "$runtime/ready")" = "$pid" ] &&
       grep -Fq "$lib" "/proc/$pid/maps"; then
        systemctl is-active --quiet qmmf-server.service
        systemctl is-active --quiet dji_camera3.service
        systemctl stop magiclapse-dlog-restore.timer
        exit 0
    fi
    sleep 1
done
systemctl stop magiclapse-dlog-restore.timer
systemctl start magiclapse-dlog-restore.service
exit 1
