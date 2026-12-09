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
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 -fPIC -fvisibility=hidden -shared \
    -o libmagiclapse_gui.so plugin.c ui.c ui_interval.c ui_bracket.c ui_raw.c ui_video_color.c ui_video_fps.c ui_log_preview.c sha256.c -ldl
echo "built: $(pwd)/libmagiclapse_gui.so"
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O3 -fPIC -shared \
    -o ../daemon/libmagiclapse_dlog.so ../daemon/dlog_native.c -ldl -lm -pthread
echo "built: $(cd ../daemon && pwd)/libmagiclapse_dlog.so"
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 -fPIC -fvisibility=hidden -shared \
    -o ../daemon/libmagiclapse_live_photo.so ../daemon/live_photo_capture.c ../daemon/photo_burst_capture.c \
    ../daemon/heif_direct_app.c ../daemon/heif_direct_raw.c ../daemon/heif_raw_blocks.c ../daemon/heif_burst.c \
    ../daemon/photo_burst_meter.c ../daemon/photo_preview_drain.c \
    ../daemon/photo_preview_perf.c ../daemon/photo_preview_perf.S ../daemon/heif_shutter.c \
    ../daemon/live_photo_cache.c ../daemon/live_photo_codec.c -ldl -pthread
echo "built: $(cd ../daemon && pwd)/libmagiclapse_live_photo.so"
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 \
    -o ../daemon/magiclapse-live-mux ../daemon/live_photo_mux.c ../daemon/live_photo_movie.c -ldl
echo "built: $(cd ../daemon && pwd)/magiclapse-live-mux"
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 -fPIC -shared \
    -o ../daemon/libmagiclapse_heif.so ../daemon/heif_capture.c ../daemon/heif_jpeg.c ../daemon/heif_raw_blocks.c \
    ../daemon/heif_hdr.c -ldl -lm
echo "built: $(cd ../daemon && pwd)/libmagiclapse_heif.so"
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 -fPIC -fvisibility=hidden -shared \
    -o ../daemon/libmagiclapse_integer_sensor.so ../daemon/integer_fps_sensor.c ../daemon/heif_native_capture.c \
    ../daemon/heif_direct_qmmf.c ../daemon/heif_direct_dma.c \
    ../daemon/heif_disk_spool.c ../daemon/heif_burst.c ../daemon/heif_raw_blocks.c ../daemon/photo_preview_drain.c -ldl -pthread
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 -fPIC -fvisibility=hidden -fno-omit-frame-pointer -shared \
    -o ../daemon/libmagiclapse_integer_video.so ../daemon/integer_fps_video.c ../daemon/integer_fps_save.c -ldl
