#!/bin/bash
# 编译 GUI 插件（aarch64 交叉，需 zig 0.16.0）
# 产物: libmagiclapse_gui.so → 部署到相机 /data/magiclapse/
set -e
cd "$(dirname "$0")"
ZIG="${ZIG:-../.agent-work/tmp/action5-recon/build-tools/zig-0.16.0/zig}"
if [ ! -x "$ZIG" ]; then
    echo "zig not found at $ZIG — set ZIG= env or place zig in PATH" >&2
    exit 1
fi
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 -fPIC -shared \
    -o libmagiclapse_gui.so plugin.c ui.c sha256.c -ldl
echo "built: $(pwd)/libmagiclapse_gui.so"
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O3 -fPIC -shared \
    -o ../daemon/libmagiclapse_dlog.so ../daemon/dlog_profile.c ../daemon/dlog_media.c \
    ../daemon/dlog_transform.c -ldl -lm -pthread
echo "built: $(cd ../daemon && pwd)/libmagiclapse_dlog.so"
