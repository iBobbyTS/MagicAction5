#ifndef ML_HEIF_NATIVE_CAPTURE_H
#define ML_HEIF_NATIVE_CAPTURE_H

#ifndef ML_HEIF_NATIVE_DIR
#define ML_HEIF_NATIVE_DIR "/run/magiclapse-native-heif/"
#endif
#define ML_HEIF_NATIVE_ENABLE ML_HEIF_NATIVE_DIR "enabled"
#define ML_HEIF_NATIVE_SLOT ML_HEIF_NATIVE_DIR "slot.nv12"
#define ML_HEIF_NATIVE_REQUEST ML_HEIF_NATIVE_DIR "request.nv12"
#define ML_HEIF_NATIVE_READY ML_HEIF_NATIVE_DIR "ready.nv12"
#define ML_HEIF_NATIVE_STAMP ML_HEIF_NATIVE_DIR "shutter"
#define ML_HEIF_NATIVE_REJECT ML_HEIF_NATIVE_DIR "reject"
#define ML_HEIF_NATIVE_PID ML_HEIF_NATIVE_DIR "producer.pid"
#define ML_HEIF_NATIVE_PACK_PID ML_HEIF_NATIVE_DIR "pack.pid"
#define ML_HEIF_NATIVE_PACK_REPORT ML_HEIF_NATIVE_DIR "pack-report"
#define ML_HEIF_NATIVE_DISK_PID ML_HEIF_NATIVE_DIR "disk.pid"
#ifndef ML_HEIF_NATIVE_DISK_FRAME
#define ML_HEIF_NATIVE_DISK_FRAME "/mnt/media_rw/emulated/.ml-native-snapshot/frame.nv12"
#endif

int ml_heif_request_shutter(int single);

#endif
