#!/bin/sh
# Run on AC204. The rear GUI recreates the runtime override after a normal start.
set -eu
conf=/run/systemd/system/qmmf-server.service.d/95-magic-action5-dlog.conf
legacy=/run/systemd/system/dji_camera3.service.d/95-magic-action5-dlog.conf
lib=/data/magiclapse/libmagiclapse_video_log_native.so
# Photo-only updates can install this script before a full deployment puts
# the new library in place. Keep the previous preload usable in that case.
if [ ! -e "$lib" ] && [ ! -L "$lib" ]; then
    old_lib=/data/magiclapse/libmagiclapse_dlog.so
    if [ -f "$old_lib" ] && [ ! -L "$old_lib" ]; then lib=$old_lib; fi
fi
fps_sensor="/data/magiclapse/libmagiclapse_qmmf_capture.so"
if [ -f "/data/magiclapse/libmagiclapse_integer_sensor.so" ] && [ ! -L "/data/magiclapse/libmagiclapse_integer_sensor.so" ]; then
    fps_sensor="/data/magiclapse/libmagiclapse_integer_sensor.so"
fi
fps_conf=/etc/systemd/system/qmmf-server.service.d/94-magic-action5-integer-fps.conf
runtime=/run/magiclapse-dlog
enabled=/data/magiclapse/dlog.enabled
mode=${1:-start}
brightness=/sys/class/backlight/panel0-backlight/brightness
retire=/sys/class/drm/sde-crtc-0/retire_frame_event
attempted=/run/magiclapse-dlog-attempted

check_firmware() {
    [ "$(getprop ro.product.name)" = qcs8550_ac204 ]
    for entry in \
        0439c2b5cc867ec914bc16d8ce85a49f6b849822abae780fae149133b3bb5953:/usr/lib/hw/camera.qcom.so \
        021e076ef1e721926f8e3873f5b390ec43dc18e9078e776fb9ff880cf9d9f9cc:/usr/lib/camera/com.qti.tuned.ofilm_ov50h40.bin; do
        result=$(sha256sum "${entry#*:}")
        [ "${result%% *}" = "${entry%%:*}" ]
    done
}

check_resources() {
    [ "$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)" -ge 850000 ] &&
    [ "$(cat /sys/class/thermal/thermal_zone60/type)" = camera-0 ] &&
    [ "$(cat /sys/class/thermal/thermal_zone60/temp)" -lt 65000 ]
}

camera_idle() {
    timeout 4 /usr/bin/python3 -I -B /data/magiclapse/camera_control.py --check-idle
}

camera_dma_pools_ready() {
    [ "$(systemctl show -P MainPID dji_camera3.service)" = 0 ] &&
        [ "$(systemctl show -P MainPID qmmf-server.service)" = 0 ] || return 1
    timeout 3 /usr/bin/python3 -I -B - <<'PY'
from pathlib import Path
import struct

tree = Path("/sys/firmware/devicetree/base")
heap = tree / "soc/qcom,dma-heaps/qcom,dji_cam"
arena = tree / "reserved-memory/dcam_region@8c0000000"
cma = Path("/sys/kernel/debug/cma")

try:
    # The AC204 camera heap has its own 2700 MiB carveout. Global CmaFree
    # does not describe that arena or the EVA and display reservations.
    if ((heap / "qcom,dma-heap-type").read_bytes() != struct.pack(">I", 1) or
            (heap / "memory-region").read_bytes() != (arena / "phandle").read_bytes() or
            struct.unpack(">QQ", (arena / "reg").read_bytes()) != (0x8c0000000, 2700 * 1024**2)):
        raise ValueError

    for buffer in Path("/sys/kernel/dmabuf/buffers").iterdir():
        try:
            exporter = (buffer / "exporter_name").read_text().strip()
        except FileNotFoundError:
            if buffer.is_dir():
                raise
            continue
        if exporter == "qcom,dji_cam":
            raise ValueError

    for pool, count, free_chunk in (("cma-cdsp_eva_re", 1024, 256),
                                    ("cma-linux,cma", 8192, 6912),
                                    ("cma-non_secure_", 41984, 41984)):
        region = cma / pool
        if (int((region / "count").read_text()) != count or
                int((region / "order_per_bit").read_text()) != 0 or
                int((region / "maxchunk").read_text()) < free_chunk):
            raise ValueError
except (OSError, ValueError, struct.error):
    raise SystemExit(1)
PY
}

wait_for_released_camera_buffers() {
    consecutive=0
    for attempt in 1 2 3 4 5 6; do
        available=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)
        contiguous=$(awk '/^CmaFree:/ { print $2 }' /proc/meminfo)
        if [ "$available" -ge 1700000 ] &&
            { [ "$contiguous" -ge 131072 ] || camera_dma_pools_ready; }; then
            consecutive=$((consecutive + 1))
            if [ "$consecutive" -eq 3 ]; then
                if [ "$contiguous" -lt 131072 ]; then
                    printf 'Camera DMA pools ready with CmaFree=%s KiB\n' "$contiguous" >&2
                fi
                return 0
            fi
        else
            consecutive=0
        fi
        sleep 1
    done
    printf 'Camera buffers not ready: MemAvailable=%s KiB, CmaFree=%s KiB\n' "$available" "$contiguous" >&2
    return 1
}

start_camera_apps() {
    timeout 15 systemctl start qmmf-server.service
    timeout 15 systemctl start dji_camera3.service
}

await_boot_viewfinder() {
    previous=
    for attempt in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
        current=
        if [ "$(cat "$brightness")" -gt 0 ]; then
            current=$(cat "$retire") || current=
            if [ -n "$previous" ] && [ -n "$current" ] && [ "$current" != "$previous" ] &&
                check_resources && camera_idle; then
                return 0
            fi
        fi
        previous=$current
        sleep 1
    done
    echo 'MagicAction5 boot: timed out waiting for a live, idle viewfinder' >&2
    return 1
}

if [ "$mode" = preflight ]; then
    check_firmware
    check_resources
    exit 0
fi

if [ "$mode" = camera-dma-released ]; then
    [ "$(getprop ro.product.name)" = qcs8550_ac204 ]
    camera_dma_pools_ready
    exit 0
fi

if [ "$mode" = preview-recover ]; then
    expected=${2:-}
    case "$expected" in ''|*[!0-9]*) exit 2 ;; esac
    [ "$expected" -gt 1 ]
    exec 9>/run/magiclapse-dlog.lock
    flock -xn 9
    check_firmware
    [ "$(systemctl show -P MainPID dji_camera3.service)" = "$expected" ]
    [ "$(readlink "/proc/$expected/exe")" = /usr/bin/dji_camera3 ]

    # A recorder with an outstanding lease can remain stuck after its client
    # exits. Restart the pair with the same DMA release checks as deployment.
    if ! timeout 12 systemctl stop dji_camera3.service ||
       ! timeout 15 systemctl stop qmmf-server.service ||
       ! wait_for_released_camera_buffers; then
        start_camera_apps
        exit 1
    fi
    start_camera_apps
    exit 0
fi

# The display can be awake several seconds before its first frames retire.
# Wait without the runtime lock so a manual deployment can proceed.
if [ "$mode" = boot ]; then
    [ -f "$enabled" ] && [ ! -L "$enabled" ] && [ ! -e "$attempted" ]
    check_firmware
    await_boot_viewfinder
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
    [ -f "$lib" ] && [ -r "$lib" ] && [ ! -L "$lib" ] || return 1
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
        ;;
    *) exit 2 ;;
esac
check_firmware
check_resources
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

ready_stays_live() {
    qmmf_pid=$(systemctl show -P MainPID qmmf-server.service)
    camera_pid=$(systemctl show -P MainPID dji_camera3.service)
    camera_idle || return 1
    for attempt in 1 2 3 4 5; do
        sleep 1
        [ "$(systemctl show -P MainPID qmmf-server.service)" = "$qmmf_pid" ] &&
            [ "$(systemctl show -P MainPID dji_camera3.service)" = "$camera_pid" ] && ready || return 1
    done
    camera_idle || return 1
    if [ "$(cat /run/magiclapse-fps/computational-burst.pid 2>/dev/null || true)" = "$camera_pid" ]; then
        timeout 4 /usr/bin/python3 -I -B - <<'PY'
import sys

sys.path.insert(0, "/data/magiclapse")
from camera_control import Camera
from photo.preview import wait_for_burst_preview

camera = Camera()
if not camera.connect():
    sys.exit(1)
try:
    if camera.photo_idle():
        wait_for_burst_preview()
finally:
    camera.close()
PY
    fi
}

if ready; then
    if [ "$mode" = refresh ]; then
        camera_idle
        timeout 15 systemctl restart dji_camera3.service
        ready_stays_live
    fi
    exit 0
fi
[ ! -e "$runtime/armed" ] && [ ! -e "$runtime/pending" ]
camera_idle
if [ -e "$conf" ]; then grep -qFx '# MagicAction5 D-Log' "$conf"; fi
if [ -e "$legacy" ]; then grep -qFx '# MagicAction5 D-Log' "$legacy"; fi
if [ "$mode" = boot ]; then
    [ "$(cat "$brightness")" -gt 0 ]
    mkdir "$attempted"
fi
mkdir -p "$(dirname "$conf")"
systemd-run --quiet --unit=magiclapse-dlog-restore --on-active=105s --timer-property=AccuracySec=1s \
    /bin/sh /data/magiclapse/dlog-runtime.sh recover
systemctl is-active --quiet magiclapse-dlog-restore.timer
timeout 12 systemctl stop dji_camera3.service
timeout 15 systemctl stop qmmf-server.service
if ! wait_for_released_camera_buffers; then
    # At boot, the persistent overlays can appear after systemd read the
    # original units. Re-read them before starting the existing modules.
    if [ "$mode" = boot ]; then systemctl daemon-reload; fi
    start_camera_apps
    systemctl stop magiclapse-dlog-restore.timer
    exit 1
fi
rm -f "$runtime/ready" "$runtime/clog2-ready"
write_override
remove_override "$legacy"
systemctl daemon-reload
start_camera_apps
for attempt in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16; do
    if ready; then
        if ready_stays_live; then
            systemctl stop magiclapse-dlog-restore.timer
            exit 0
        fi
        break
    fi
    sleep 1
done
systemctl stop magiclapse-dlog-restore.timer
flock -u 9
systemctl start magiclapse-dlog-restore.service
exit 1
