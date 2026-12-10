#!/bin/sh
# Install both sides of the AC204 integer recording path.
set -eu
mode=${1:-start}
root=/data/magiclapse
sensor="$root/libmagiclapse_qmmf_capture.so"
if [ -f "$root/libmagiclapse_integer_sensor.so" ] && [ ! -L "$root/libmagiclapse_integer_sensor.so" ]; then
    sensor="$root/libmagiclapse_integer_sensor.so"
fi
photo_app="$root/libmagiclapse_photo_app.so"
if [ -f "$root/libmagiclapse_live_photo.so" ] && [ ! -L "$root/libmagiclapse_live_photo.so" ]; then
    photo_app="$root/libmagiclapse_live_photo.so"
fi
video="$root/libmagiclapse_integer_video.so"
profiles="$root/integer_fps_profiles.py"
run=/run/magiclapse-fps
qmmf=/etc/systemd/system/qmmf-server.service.d/94-magic-action5-integer-fps.conf
camera=/etc/systemd/system/dji_camera3.service.d/97-magic-action5-integer-fps.conf
live=/etc/systemd/system/dji_camera3.service.d/96-magic-action5-live-photo.conf
marker='# MagicAction5 integer fps'
timer=magiclapse-integer-fps-restore

test "$(getprop ro.product.name)" = qcs8550_ac204
for file in "$qmmf" "$camera"; do
    test ! -L "$file"
    if [ -e "$file" ]; then grep -qFx "$marker" "$file"; fi
done

stop_apps() {
    timeout 15 systemctl stop dji_camera3.service || return
    timeout 15 systemctl stop qmmf-server.service
}

start_apps() {
    systemctl daemon-reload || return
    systemctl reset-failed qmmf-server.service dji_camera3.service || return
    timeout 15 systemctl start qmmf-server.service || return
    timeout 15 systemctl start dji_camera3.service
}

if [ "$mode" = recover ] || [ "$mode" = rollback ]; then
    if [ -f "$qmmf" ] || [ -f "$camera" ]; then
        if [ "$mode" = rollback ]; then
            timeout 8 /usr/bin/python3 -I -B "$profiles" --check-factory-formats
        fi
        if ! stop_apps; then
            start_apps
            exit 1
        fi
        restore_status=0
        timeout 8 /usr/bin/python3 -I -B "$profiles" --restore-factory-formats || restore_status=$?
        # The FPS drop-in runs the same restore in ExecStartPre. Remove it
        # before starting even if the format restore failed.
        status=$restore_status
        rm -f "$qmmf" "$camera" "$run/timing-intent" "$run/project-integer-rate" || status=$?
        sh "$root/dlog-runtime.sh" fps-compose || status=$?
        start_apps || status=$?
        if [ "$status" -ne 0 ]; then
            echo 'Integer FPS rollback incomplete; camera service restart attempted' >&2
            exit "$status"
        fi
    elif [ "$mode" = recover ] && ! systemctl is-active --quiet dji_camera3.service; then
        start_apps
    fi
    exit 0
fi
case "$mode" in start|stage) ;; *) exit 2 ;; esac

mapped() {
    pid=$(systemctl show -P MainPID "$1")
    [ "$pid" -gt 1 ] && grep -Fq " $2" "/proc/$pid/maps" &&
        ! grep -Fq " $2 (deleted)" "/proc/$pid/maps"
}

native_heif_state_matches() {
    local producer=/run/magiclapse-native-heif/producer.pid
    local enabled=/data/magiclapse/native-heif.enabled
    local expected actual
    expected=$(systemctl show -P MainPID qmmf-server.service)
    actual=$(cat "$producer" 2>/dev/null || true)
    if [ -f "$enabled" ]; then
        [ "$actual" = "$expected" ]
    else
        return 0
    fi
}

if [ -f "$qmmf" ] && [ -f "$camera" ] && mapped qmmf-server.service "$sensor" &&
    mapped dji_camera3.service "$video" && native_heif_state_matches; then
    if expected=$(timeout 8 /usr/bin/python3 -I -B "$profiles" --settings-source) &&
        [ "$(cat "$run/settings-source" 2>/dev/null || true)" = "$expected" ]; then
        exit 0
    fi
fi
for payload in "$sensor" "$video" "$profiles" "$live"; do
    test -f "$payload" && test ! -L "$payload"
done
grep -qFx '# MagicAction5 Live Photo' "$live"
sh "$root/dlog-runtime.sh" preflight
timeout 5 /usr/bin/python3 -I -B "$root/camera_control.py" --check-idle
for entry in \
    da7713234f19353054fd9faede2fa9feb211a99564ba4352d796d538cf9c859f:/usr/lib/libdcam_camera_service_server.so \
    9b281c06779c347d223f393e5b932c0f7da5f193c656a3a792ac3aa05df7d167:/usr/bin/dji_camera3 \
    88e1f68458e2f13afc0c9dfed669b673603d6bd7511316d391ca6a9b79d85340:/usr/lib/libqmmf_camera_adaptor.so \
    dc99ba992566b046ad9092a7d6934c78a6f4cd676c282f1db08c91039e4ef64c:/usr/lib/libtimecode.so \
    47446eafb62c854b64473e9c7666fe364964153e189ea666d8366e35521586f0:/usr/lib/libdcam_frwk_gst_eng.so; do
    result=$(sha256sum "${entry#*:}")
    test "${result%% *}" = "${entry%%:*}"
done
timeout 8 /usr/bin/python3 -I -B "$profiles"

write_overrides() {
    mkdir -p "$(dirname "$qmmf")" "$(dirname "$camera")"
    umask 077
    cat > "$qmmf" <<UNIT
$marker
[Service]
Environment="LD_PRELOAD=$sensor:libqcom_adapter.so"
UNIT
    cat > "$camera" <<UNIT
$marker
[Service]
ExecStartPre=/usr/bin/python3 -I -B $profiles --restore-factory-formats
ExecStartPre=/usr/bin/python3 -I -B $profiles
Environment="LD_PRELOAD=$video:$photo_app:libdcam_hook.so:libqcom_adapter.so:libdcam_prod_hook.so"
UNIT
}

if [ "$mode" = stage ]; then
    # A normal boot releases all previous camera buffers before initializing either app.
    # Leave the running services and the current systemd manager configuration alone.
    write_overrides
    exit 0
fi

systemd-run --quiet --unit="$timer" --on-active=90s --timer-property=AccuracySec=1s \
    /bin/sh "$root/integer-fps-runtime.sh" recover
systemctl is-active --quiet "$timer.timer"
stop_apps
for i in 1 2 3 4 5 6; do
    available=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
    contiguous=$(awk '/^CmaFree:/ {print $2}' /proc/meminfo)
    if [ "$available" -ge 1700000 ] && [ "$contiguous" -ge 131072 ]; then break; fi
    sleep 1
done
if [ "$available" -lt 1700000 ] || [ "$contiguous" -lt 131072 ]; then
    printf 'Camera buffers not ready: MemAvailable=%s KiB, CmaFree=%s KiB\n' "$available" "$contiguous" >&2
    sh "$root/integer-fps-runtime.sh" recover
    systemctl stop "$timer.timer"
    exit 1
fi

write_overrides
rm -f "$run/timing-intent" "$run/project-integer-rate"
sh "$root/dlog-runtime.sh" fps-compose
start_apps
for i in 1 2 3 4 5 6 7 8 9 10 11 12; do
    if mapped qmmf-server.service "$sensor" && mapped dji_camera3.service "$video" &&
        timeout 4 /usr/bin/python3 -I -B "$root/camera_control.py" --check-idle; then
        qmmf_pid=$(systemctl show -P MainPID qmmf-server.service)
        app_pid=$(systemctl show -P MainPID dji_camera3.service)
        sleep 5
        if [ "$(systemctl show -P MainPID qmmf-server.service)" = "$qmmf_pid" ] &&
            [ "$(systemctl show -P MainPID dji_camera3.service)" = "$app_pid" ] &&
            timeout 4 /usr/bin/python3 -I -B "$root/camera_control.py" --check-idle; then
            systemctl stop "$timer.timer"
            exit 0
        fi
        break
    fi
    sleep 1
done
sh "$root/integer-fps-runtime.sh" recover
systemctl stop "$timer.timer"
exit 1
