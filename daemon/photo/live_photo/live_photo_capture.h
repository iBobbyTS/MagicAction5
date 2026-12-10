#ifndef MAGICACTION5_LIVE_PHOTO_CAPTURE_H
#define MAGICACTION5_LIVE_PHOTO_CAPTURE_H

#include <stdint.h>

#define ML_LIVE_RECORD_DIR "/run/magicaction5-photo"
#define ML_LIVE_ENABLE ML_LIVE_RECORD_DIR "/live.enabled"
#define ML_LIVE_PID ML_LIVE_RECORD_DIR "/live.pid"
#define ML_LIVE_BURST ML_LIVE_RECORD_DIR "/live.burst"
#define ML_LIVE_WARM ML_LIVE_RECORD_DIR "/live.warm"
#define ML_LIVE_FAILED ML_LIVE_RECORD_DIR "/live.failed"
#define ML_LIVE_ACTIVE ML_LIVE_RECORD_DIR "/live.encoder"
#define ML_LIVE_PART ML_LIVE_RECORD_DIR "/live.frames.tmp"
#define ML_LIVE_READY ML_LIVE_RECORD_DIR "/live.frames"
#define ML_LIVE_HEIC_READY ML_LIVE_RECORD_DIR "/live.heic.frames"
#define ML_LIVE_HEIC_FAILURE ML_LIVE_RECORD_DIR "/live.heic.failure"
#define ML_LIVE_HEIC_ENCODING ML_LIVE_RECORD_DIR "/live.heic.encoding"
#define ML_LIVE_SPOOL_LIMIT (6U * 1024U * 1024U)

struct ml_live_header {
    char marker[8];
    uint64_t decode_start_ns;
    uint64_t clip_start_ns;
    uint64_t clip_end_ns;
    uint64_t still_time_ns;
    uint64_t capture_wall_ns;
};

struct ml_live_packet {
    uint64_t pts_ns;
    uint64_t duration_ns;
    uint32_t flags;
    uint32_t size;
};

#endif
