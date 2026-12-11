#ifndef ML_DNG_PREVIEW_H
#define ML_DNG_PREVIEW_H

#include <stddef.h>
#include <stdint.h>

struct MlDngPreview {
    unsigned char *jpeg; /* caller frees on success */
    size_t size;
    uint32_t width, height;
};

int ml_dng_read_preview(int fd, struct MlDngPreview *preview);
int ml_heic_read_preview(int fd, struct MlDngPreview *preview);
void ml_dng_wrap_loader(void **interface);

#endif
