#!/bin/bash
# 恢复前后屏原厂插件，停用附加拍摄功能。
set -e
cd "$(dirname "$0")"
SER="${1:-123456789ABCDEF}"
adb -s "$SER" get-state >/dev/null
[ "$(adb -s "$SER" shell getprop ro.product.name | tr -d '\r')" = qcs8550_ac204 ]
adb -s "$SER" shell -T 'sh -s check-layout' < video-log-runtime.sh
adb -s "$SER" shell -T '/usr/bin/python3 -I -B - check' < gui-config.py
adb -s "$SER" shell -T 'timeout 4 /usr/bin/python3 -I -B - --check-idle' < ../daemon/camera_control.py
adb -s "$SER" shell 'test ! -e /run/magicaction5-native-heif/shutter' || {
    echo 'Wait for the current HEIC photo to finish writing' >&2
    exit 1
}
adb -s "$SER" shell -T 'sh -s rollback' < camera-boot.sh
adb -s "$SER" shell 'set -e;
    systemctl stop magicaction5-integer-fps-restore.timer 2>/dev/null || :;
    if [ -f /data/magicaction5/integer-fps-runtime.sh ]; then sh /data/magicaction5/integer-fps-runtime.sh rollback; fi;
    rm -f /data/magicaction5/native-heif.enabled;
    rm -f /data/magicaction5/video-log.enabled /data/magicaction5/preview-compaction.enabled;
    systemctl stop magicaction5-photo-app-restore.timer 2>/dev/null || :;
    if [ -f /data/magicaction5/photo-app-runtime.sh ]; then sh /data/magicaction5/photo-app-runtime.sh rollback; fi;
    systemctl stop magicaction5-video-log-boot.service magicaction5-video-log-restore.timer 2>/dev/null || :;
    if [ -f /data/magicaction5/video-log-runtime.sh ]; then sh /data/magicaction5/video-log-runtime.sh rollback; fi;
    if [ -f /etc/systemd/system/magicaction5-preview.service ]; then systemctl disable --now magicaction5-preview.service; fi'
adb -s "$SER" shell -T '/usr/bin/python3 -I -B - rollback' < gui-config.py
adb -s "$SER" shell 'set -e;
    timeout 12 systemctl restart gui.service;
    timeout 12 systemctl restart sub_gui.service;
    if [ -f /etc/systemd/system/magicaction5.service ]; then systemctl disable --now magicaction5.service; fi'
echo 'Stock display plugins restored and MagicAction5 services stopped'
