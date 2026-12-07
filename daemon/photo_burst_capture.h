#ifndef ML_PHOTO_BURST_CAPTURE_H
#define ML_PHOTO_BURST_CAPTURE_H

#define ML_PHOTO_BURST_DIR "/run/magiclapse-fps/"
#define ML_PHOTO_BURST_BOOT ML_PHOTO_BURST_DIR "computational-burst-profile"
#define ML_PHOTO_BURST_SHOT ML_PHOTO_BURST_DIR "computational-burst-shot"
#define ML_PHOTO_BURST_READY ML_PHOTO_BURST_DIR "computational-burst.pid"
#define ML_PHOTO_BURST_RECEIPT ML_PHOTO_BURST_DIR "computational-burst.receipt"

void ml_photo_burst_begin(const void *params);
void ml_photo_burst_end(void);

#endif
