#!/bin/sh
# Run on the camera. This override expires at reboot; the original unit stays intact.
set -eu
conf=/run/systemd/system/dji_camera3.service.d/95-magic-action5-dlog.conf
lib=/data/magiclapse/libmagiclapse_dlog.so
runtime=/run/magiclapse-dlog
if [ "${1:-}" = rollback ]; then
    rm -f "$runtime/ready" "$runtime/armed" "$runtime/pending"
    if [ -f "$conf" ]; then
        grep -qFx '# MagicAction5 D-Log' "$conf"
        rm -f "$conf"
        systemctl daemon-reload
        systemctl restart dji_camera3.service
    fi
    exit 0
fi
[ "$(getprop ro.product.name)" = qcs8550_ac204 ]
for entry in \
    021e076ef1e721926f8e3873f5b390ec43dc18e9078e776fb9ff880cf9d9f9cc:/usr/lib/camera/com.qti.tuned.ofilm_ov50h40.bin \
    47446eafb62c854b64473e9c7666fe364964153e189ea666d8366e35521586f0:/usr/lib/libdcam_frwk_gst_eng.so \
    3e4c81ecde3b9fed05066fa683e468a8e3ba4134e1a0e3ffab0b463598e94ea6:/usr/lib/libgst_frwk_base.so \
    60113f24f8dbe863dc1c0319e4c90c8d3a3463a6e9f194042d0146a521450271:/usr/lib/libdcam_mp4_stream_async_writer.so \
    3667e88aaca785d36ea4c0425cce7e2dc205e17270aea91cea7432f1ef62c166:/usr/lib/libduml_async_remux.so; do
    result=$(sha256sum "${entry#*:}")
    [ "${result%% *}" = "${entry%%:*}" ]
done
[ -r "$lib" ]
[ "$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)" -ge 850000 ]
[ ! -e "$runtime/armed" ] && [ ! -e "$runtime/pending" ]
mkdir -p "$(dirname "$conf")"
if [ -e "$conf" ]; then grep -qFx '# MagicAction5 D-Log' "$conf"; fi
systemd-run --quiet --unit=magiclapse-dlog-restore --on-active=45s --timer-property=AccuracySec=1s \
    /bin/sh /data/magiclapse/dlog-runtime.sh rollback
systemctl is-active --quiet magiclapse-dlog-restore.timer
cat > "$conf" <<'UNIT'
# MagicAction5 D-Log
[Service]
RuntimeDirectory=magiclapse-dlog
RuntimeDirectoryMode=0700
Environment="LD_PRELOAD=/data/magiclapse/libmagiclapse_dlog.so:libdcam_hook.so:libqcom_adapter.so:libdcam_prod_hook.so"
UNIT
systemctl daemon-reload
systemctl restart dji_camera3.service
pid=$(systemctl show -P MainPID dji_camera3.service)
[ "$pid" -gt 1 ]
for attempt in 1 2 3 4 5; do
    if [ -r "$runtime/ready" ] && [ "$(cat "$runtime/ready")" = "$pid" ] &&
       grep -Fq "$lib" "/proc/$pid/maps"; then
        systemctl is-active --quiet dji_camera3.service
        systemctl stop magiclapse-dlog-restore.timer
        exit 0
    fi
    sleep 1
done
systemctl start magiclapse-dlog-restore.service
systemctl stop magiclapse-dlog-restore.timer
exit 1
