#ifndef ML_HEIF_NATIVE_CAPTURE_H
#define ML_HEIF_NATIVE_CAPTURE_H

#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef ML_HEIF_NATIVE_DIR
#define ML_HEIF_NATIVE_DIR "/run/magicaction5-native-heif/"
#endif
#define ML_HEIF_NATIVE_ENABLE ML_HEIF_NATIVE_DIR "enabled"
#define ML_HEIF_RAW_OUTPUT ML_HEIF_NATIVE_DIR "raw-output"
#define ML_HEIF_NATIVE_SLOT ML_HEIF_NATIVE_DIR "slot.nv12"
#define ML_HEIF_NATIVE_REQUEST ML_HEIF_NATIVE_DIR "request.nv12"
#define ML_HEIF_NATIVE_READY ML_HEIF_NATIVE_DIR "ready.nv12"
#define ML_HEIF_NATIVE_STAMP ML_HEIF_NATIVE_DIR "shutter"
#define ML_HEIF_NATIVE_REBUILD ML_HEIF_NATIVE_DIR "rebuild.lock"
#define ML_HEIF_NATIVE_REJECT ML_HEIF_NATIVE_DIR "reject"
#define ML_HEIF_NATIVE_PID ML_HEIF_NATIVE_DIR "producer.pid"
#define ML_HEIF_NATIVE_PACK_PID ML_HEIF_NATIVE_DIR "pack.pid"
#define ML_HEIF_NATIVE_PACK_REPORT ML_HEIF_NATIVE_DIR "pack-report"
#define ML_HEIF_NATIVE_DISK_PID ML_HEIF_NATIVE_DIR "disk.pid"
#define ML_HEIF_DIRECT_SHUTTER ML_HEIF_NATIVE_DIR "direct.shutter"
#define ML_HEIF_DIRECT_FRAME ML_HEIF_NATIVE_DIR "direct.frame"
#define ML_HEIF_DIRECT_METADATA ML_HEIF_NATIVE_DIR "direct-metadata.jsonl"
#define ML_HEIF_DIRECT_APP ML_HEIF_NATIVE_DIR "direct-app"
#define ML_HEIF_DIRECT_REFRESH ML_HEIF_NATIVE_DIR "direct-refresh"
#define ML_HEIF_BURST_DRAINED ML_HEIF_NATIVE_DIR "burst-drained"
#define ML_HEIF_DIRECT_RAW_FRAME ML_HEIF_NATIVE_DIR "direct-raw.frame"
#define ML_HEIF_DIRECT_GAIN ML_HEIF_NATIVE_DIR "direct-gain.bin"
#define ML_HEIF_DNG_PREVIEW ML_HEIF_NATIVE_DIR "dng-preview.nv21"
#define ML_HEIF_DNG_PREVIEW_TEMP ML_HEIF_NATIVE_DIR "dng-preview.tmp"
#define ML_HEIF_PHOTO_PUBLISHED ML_HEIF_NATIVE_DIR "photo-published"
#define ML_HEIF_DIRECT_RAW_PROFILE ML_HEIF_NATIVE_DIR "direct-raw-profile.json"
#define ML_HEIF_DIRECT_METADATA_LIMIT (96 * 1024)
#define ML_HEIF_DIRECT_GAIN_LIMIT (768 * 1024)
#ifndef ML_HEIF_PHOTO_SPOOL
#define ML_HEIF_PHOTO_SPOOL "/mnt/media_rw/emulated/.magicaction5-photo-spool"
#endif
#define ML_HEIF_DISK_FRAME_NAME "frame.nv12"
#define ML_HEIF_DIRECT_RAW_NAME "direct.raw16"
#define ML_HEIF_DIRECT_RAW ML_HEIF_PHOTO_SPOOL "/" ML_HEIF_DIRECT_RAW_NAME

int ml_heif_shutter_ready(void);
int ml_heif_request_shutter(int single);
int ml_heif_request_direct_shutter(void);
int ml_heif_refresh_preview(const void *format);
static inline int ml_heif_direct_shutter_active(void)
{
    struct stat shutter, direct;
    return !lstat(ML_HEIF_NATIVE_STAMP, &shutter) && !lstat(ML_HEIF_DIRECT_SHUTTER, &direct) &&
           S_ISREG(shutter.st_mode) && shutter.st_uid == geteuid() &&
           (shutter.st_mode & 0777) == 0600 &&
           shutter.st_dev == direct.st_dev && shutter.st_ino == direct.st_ino;
}

struct ml_heif_direct_frame {
    uint64_t timestamp_ns;
    uint32_t width;
    uint32_t height;
};

int ml_heif_stage_direct_frame(int source, const struct ml_heif_direct_frame *frame,
                              uint32_t stride, uint32_t chroma_offset);
void ml_heif_stage_burst_preview(int source, const struct ml_heif_direct_frame *frame,
                                uint32_t stride, uint32_t chroma_offset);
int ml_heif_publish_direct_frame(int ticket, const struct ml_heif_direct_frame *frame);
void ml_heif_reject_direct_frame(const char *reason);

#endif
