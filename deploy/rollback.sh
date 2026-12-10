#!/bin/bash
# 恢复前后屏原厂插件，停用附加拍摄功能。
set -e
cd "$(dirname "$0")"
SER="${1:-123456789ABCDEF}"
adb -s "$SER" get-state >/dev/null
[ "$(adb -s "$SER" shell getprop ro.product.name | tr -d '\r')" = qcs8550_ac204 ]
adb -s "$SER" shell -T '/usr/bin/python3 -I -B - check' < gui-config.py
adb -s "$SER" shell -T 'timeout 4 /usr/bin/python3 -I -B - --check-idle' < ../daemon/camera_control.py
adb -s "$SER" shell 'test ! -e /run/magiclapse-native-heif/shutter' || {
    echo 'Wait for the current HEIC photo to finish writing' >&2
    exit 1
}
adb -s "$SER" shell 'set -e;
    systemctl stop magiclapse-integer-fps-restore.timer 2>/dev/null || :;
    if [ -f /data/magiclapse/integer-fps-runtime.sh ]; then sh /data/magiclapse/integer-fps-runtime.sh rollback; fi;
    rm -f /data/magiclapse/native-heif.enabled;
    rm -f /data/magiclapse/dlog.enabled /data/magiclapse/preview-compaction.enabled;
    systemctl stop magiclapse-live-photo-restore.timer 2>/dev/null || :;
    if [ -f /data/magiclapse/live-photo-runtime.sh ]; then sh /data/magiclapse/live-photo-runtime.sh rollback; fi;
    systemctl stop magiclapse-dlog-boot.service magiclapse-dlog-restore.timer 2>/dev/null || :;
    if [ -f /data/magiclapse/dlog-runtime.sh ]; then sh /data/magiclapse/dlog-runtime.sh rollback; fi;
    if [ -f /etc/systemd/system/magiclapse-preview.service ]; then systemctl disable --now magiclapse-preview.service; fi'
adb -s "$SER" shell -T '/usr/bin/python3 -I -B - rollback' < gui-config.py
adb -s "$SER" shell 'set -e;
    timeout 12 systemctl restart gui.service;
    timeout 12 systemctl restart sub_gui.service;
    if [ -f /etc/systemd/system/magiclapse.service ]; then systemctl disable --now magiclapse.service; fi'
echo 'Stock display plugins restored and MagicLapse services stopped'
