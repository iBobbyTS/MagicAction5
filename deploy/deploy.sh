#!/bin/bash
# 部署全套到相机（ADB serial 固定，切勿指到 Pocket 4P）
# 用法: ./deploy.sh [serial]   默认 123456789ABCDEF
set -e
cd "$(dirname "$0")"
SER="${1:-123456789ABCDEF}"
adb -s "$SER" get-state >/dev/null

echo "== 1/4 build gui plugin"
( cd ../gui && ./build.sh )
echo "== 2/4 push files"
adb -s "$SER" push ../gui/libmagiclapse_gui.so /data/magiclapse/libmagiclapse_gui.so
adb -s "$SER" push ../daemon/magiclapse.py        /data/magiclapse/magiclapse.py
adb -s "$SER" push ../daemon/magiclapse.service   /etc/systemd/system/magiclapse.service
echo "== 3/4 restart daemon"
adb -s "$SER" shell "systemctl daemon-reload && systemctl enable magiclapse.service >/dev/null 2>&1 || true; systemctl restart magiclapse.service"
echo "== 4/4 restart gui (loads plugin)"
adb -s "$SER" shell "systemctl restart gui.service"
sleep 6
echo "== verify"
adb -s "$SER" shell "cat /run/magiclapse-gui/status.json"
echo
echo "注意: 插件经 /etc/disp0_plugins_config.json 指向（首次安装需改配置，见 docs/ACTION5_REPRODUCTION.md）"
