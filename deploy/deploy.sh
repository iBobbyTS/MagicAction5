#!/bin/bash
# 部署全套到相机（ADB serial 固定，切勿指到 Pocket 4P）
# 用法: ./deploy.sh [serial] [--rear-gui-only]，默认 123456789ABCDEF
set -e
cd "$(dirname "$0")"
SER="${1:-123456789ABCDEF}"
MODE="${2:-}"
if [ "$#" -gt 2 ] || { [ -n "$MODE" ] && [ "$MODE" != --rear-gui-only ]; }; then
    echo "usage: $0 [serial] [--rear-gui-only]" >&2
    exit 2
fi
adb -s "$SER" get-state >/dev/null
if [ "$(adb -s "$SER" shell getprop ro.product.name | tr -d '\r')" != qcs8550_ac204 ]; then
    echo 'Unexpected camera product' >&2
    exit 1
fi

install_rear_gui() {
    local live=/data/magiclapse/libmagiclapse_gui.so
    local staged="$live.staged.$$"
    local checksum
    checksum=$(shasum -a 256 ../gui/libmagiclapse_gui.so | cut -d' ' -f1)
    adb -s "$SER" push ../gui/libmagiclapse_gui.so "$staged"
    adb -s "$SER" shell "grep -qF '$live' /etc/disp0_plugins_config.json &&
        sha256sum '$staged' | grep -q '^$checksum ' && chmod 755 '$staged' &&
        mv '$staged' '$live'"
}

echo "== 1/4 build gui plugin"
( cd ../gui && ./build.sh )
if [ "$MODE" = --rear-gui-only ]; then
    install_rear_gui
    adb -s "$SER" shell 'systemctl restart gui.service && systemctl is-active gui.service'
    exit 0
fi

echo "== 2/4 push files"
adb -s "$SER" push ../gui/libmagiclapse_gui.so /data/magiclapse/libmagiclapse_gui.so
adb -s "$SER" push ../daemon/magiclapse.py        /data/magiclapse/magiclapse.py
adb -s "$SER" push ../daemon/libmagiclapse_dlog.so /data/magiclapse/libmagiclapse_dlog.so
adb -s "$SER" push dlog-runtime.sh                /data/magiclapse/dlog-runtime.sh
adb -s "$SER" push ../daemon/magiclapse.service   /etc/systemd/system/magiclapse.service
echo "== 3/4 restart daemon"
adb -s "$SER" shell "systemctl daemon-reload && systemctl enable magiclapse.service >/dev/null 2>&1 || true; systemctl restart magiclapse.service"
echo "== 4/4 start D-Log runtime and reload GUI"
adb -s "$SER" shell 'sh /data/magiclapse/dlog-runtime.sh'
adb -s "$SER" shell "systemctl restart gui.service"
sleep 6
echo "== verify"
adb -s "$SER" shell "cat /run/magiclapse-gui/status.json"
echo
echo "注意: 插件经 /etc/disp0_plugins_config.json 指向（首次安装需改配置，见 docs/ACTION5_REPRODUCTION.md）"
