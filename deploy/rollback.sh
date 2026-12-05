#!/bin/bash
# 回滚到原厂 GUI（一条命令级，见 docs/ACTION5_TRACK.md §10）
# 效果: disp0 插件配置恢复原厂 + 停用 magiclapse daemon + 重启 gui
set -e
SER="${1:-123456789ABCDEF}"
adb -s "$SER" get-state >/dev/null
adb -s "$SER" shell 'if [ -f /data/magiclapse/dlog-runtime.sh ]; then sh /data/magiclapse/dlog-runtime.sh rollback; fi'
adb -s "$SER" shell "\
  if [ -f /etc/systemd/system/magiclapse-preview.service ]; then systemctl disable --now magiclapse-preview.service || exit; fi; \
  cp /data/local/tmp/disp0_plugins_config.json.bak /etc/disp0_plugins_config.json && \
  systemctl restart gui.service && \
  systemctl disable --now magiclapse.service"
echo "done — rear GUI back to factory image loader"
