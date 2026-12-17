#!/bin/bash
# 编译 GUI 插件（aarch64 交叉，需 zig 0.16.0）
# 产物: libmagicaction5_gui.so → 部署到相机 /data/magicaction5/
set -e
cd "$(dirname "$0")"
ZIG="${ZIG:-../.agent-work/tmp/action5-recon/build-tools/zig-0.16.0/zig}"
if [ ! -x "$ZIG" ]; then
    echo "zig not found at $ZIG — set ZIG= env or place zig in PATH" >&2
    exit 1
fi
photo=../daemon/photo
heic="$photo/heic"
live_photo="$photo/live_photo"
bracket="$photo/bracket"
color=../daemon/video/color
rate=../daemon/video/frame_rate

"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 -fPIC -fvisibility=hidden -shared \
    -o libmagicaction5_gui.so plugin.c ui.c ui_interval.c ui_interval_settings.c ui_encoding.c ui_thermal.c ui_bracket.c ui_photo_format.c ui_video_color.c ui_video_fps.c ui_log_preview.c sha256.c dng_preview.c dng_playback.c heic_playback.c "$heic/heif_preview.c" -ldl
echo "built: $(pwd)/libmagicaction5_gui.so"
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O3 -fPIC -shared \
    -o ../daemon/libmagicaction5_video_log_native.so "$color/video_log_native.c" -ldl -lm -pthread
echo "built: $(cd ../daemon && pwd)/libmagicaction5_video_log_native.so"
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 -fPIC -fvisibility=hidden -shared \
    -o ../daemon/libmagicaction5_photo_app.so "$live_photo/live_photo_capture.c" "$bracket/photo_burst_capture.c" \
    "$heic/heif_direct_app.c" "$heic/heif_preview.c" "$heic/heif_direct_raw.c" "$heic/heif_raw_blocks.c" "$heic/heif_burst.c" \
    "$bracket/photo_burst_meter.c" "$photo/photo_preview_drain.c" \
    "$photo/photo_preview_perf.c" "$photo/photo_preview_perf.S" "$heic/heif_shutter.c" \
    "$live_photo/live_photo_cache.c" "$live_photo/live_photo_codec.c" "$color/video_log_mux.c" \
    "$color/video_proxy_restore.c" "$color/proxy_restore.c" "$color/video_lrv_switch.c" "$heic/heic_dcf_scan.c" sha256.c -ldl -pthread
echo "built: $(cd ../daemon && pwd)/libmagicaction5_photo_app.so"
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 \
    -o ../daemon/magicaction5-live-mux "$live_photo/live_photo_mux.c" "$live_photo/live_photo_movie.c" -ldl
echo "built: $(cd ../daemon && pwd)/magicaction5-live-mux"
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 -fPIC -shared \
    -o ../daemon/libmagicaction5_heif.so "$heic/heif_capture.c" "$heic/heif_jpeg.c" "$heic/heif_raw_blocks.c" \
    "$heic/heif_hdr.c" "$photo/raw/dng_lossless.c" -ldl -lm
echo "built: $(cd ../daemon && pwd)/libmagicaction5_heif.so"
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 -fPIC -fvisibility=hidden -shared \
    -o ../daemon/libmagicaction5_qmmf_capture.so "$rate/integer_fps_sensor.c" "$heic/heif_native_capture.c" \
    "$heic/heif_direct_qmmf.c" "$heic/heif_direct_dma.c" \
    "$heic/heif_disk_spool.c" "$heic/heif_burst.c" "$heic/heif_raw_blocks.c" "$photo/photo_preview_drain.c" -ldl -pthread
"$ZIG" cc -target aarch64-linux-gnu.2.35 -O2 -fPIC -fvisibility=hidden -fno-omit-frame-pointer -shared \
    -o ../daemon/libmagicaction5_integer_video.so "$rate/integer_fps_video.c" "$rate/integer_fps_save.c" -ldl