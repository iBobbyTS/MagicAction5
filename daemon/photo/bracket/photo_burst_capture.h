#ifndef ML_PHOTO_BURST_CAPTURE_H
#define ML_PHOTO_BURST_CAPTURE_H

#include <stdint.h>

#define ML_PHOTO_BURST_DIR "/run/magicaction5-fps/"
#define ML_PHOTO_BURST_BOOT ML_PHOTO_BURST_DIR "computational-burst-profile"
#define ML_PHOTO_BURST_SHOT ML_PHOTO_BURST_DIR "computational-burst-shot"
#define ML_PHOTO_BURST_READY ML_PHOTO_BURST_DIR "computational-burst.pid"
#define ML_PHOTO_BURST_RECEIPT ML_PHOTO_BURST_DIR "computational-burst.receipt"
#define ML_PHOTO_BURST_PREVIEW "/run/magicaction5-photo/computational-preview"

void ml_photo_burst_begin(const void *params);
void ml_photo_burst_end(void);
void ml_photo_burst_note_preview(void *sample);
void ml_photo_burst_watch_meter(uint64_t nonce);
void ml_photo_burst_latch_meter(void);
int ml_photo_burst_lacks_highlight_exposure(const void *capture_metadata);

#endif
