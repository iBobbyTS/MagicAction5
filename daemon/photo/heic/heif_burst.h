#ifndef ML_HEIF_BURST_H
#define ML_HEIF_BURST_H

#include <stdbool.h>
#include <stdint.h>

#include "heif_native_capture.h"

#define ML_HEIF_BURST_DIR ML_HEIF_NATIVE_DIR "burst"
#define ML_HEIF_BURST_PLAN ML_HEIF_BURST_DIR "/plan"
#define ML_HEIF_BURST_SUBMITTED ML_HEIF_BURST_DIR "/submitted"
#define ML_HEIF_BURST_ABORT ML_HEIF_BURST_DIR "/abort"
#define ML_HEIF_BURST_DONE ML_HEIF_BURST_DIR "/capture.done"
#define ML_HEIF_BURST_DMA_DRAINED ML_HEIF_BURST_DIR "/capture.drained"
#define ML_HEIF_BURST_HEADROOM ML_HEIF_NATIVE_DIR "burst.headroom"
#define ML_HEIF_BURST_MAX 30
#define ML_HEIF_BURST_RAW_DONE ML_HEIF_BURST_DIR "/raw.done"
#define ML_HEIF_BURST_NV21_DIR "/mnt/media_rw/emulated/.magicaction5-photo-spool/.nv21-burst-"
#define ML_HEIF_BURST_RAW_DIR "/mnt/media_rw/emulated/.magicaction5-photo-spool/.raw-burst-"

struct ml_heif_burst_plan {
    uint64_t wall_ns;
    uint32_t width, height, count, interval_ms, storage, reserved;
};

static inline bool ml_heif_burst_compact_nv21(const struct ml_heif_burst_plan *plan)
{
    if (plan->storage != 2)
        return false;
    if (plan->width <= 4000)
        return plan->count == 30;
    return plan->count >= 6 || (plan->count == 3 && access(ML_HEIF_RAW_OUTPUT, F_OK) != 0);
}

unsigned ml_heif_burst_memory_available(void);
bool ml_heif_burst_fits(const struct ml_heif_burst_plan *plan);
bool ml_heif_burst_wait_for_memory(const struct ml_heif_burst_plan *plan);
bool ml_heif_burst_plan_read(struct ml_heif_burst_plan *plan);
void ml_heif_burst_mark(const char *path);
void ml_heif_burst_receipt(const char *path, uint64_t wall, uint32_t count);
int ml_heif_direct_burst_admit(void *camera, bool live_suspended);
int ml_heif_burst_dispatch_begin(const void *params);
int ml_heif_burst_dispatch_end(int result);
int ml_heif_burst_stage(int source, const struct ml_heif_direct_frame *frame,
                        const struct ml_heif_burst_plan *plan, unsigned index,
                        uint32_t stride, uint32_t chroma_offset);

#endif
