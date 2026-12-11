#ifndef ML_HEIF_PREVIEW_H
#define ML_HEIF_PREVIEW_H

#include <stddef.h>
#include <stdint.h>

struct ml_heif_preview {
    uint32_t width, height, item;
    uint32_t primary_width, primary_height;
    uint64_t tiff_offset;
    uint32_t tiff_size;
    uint64_t offset;
    uint32_t size;
    uint16_t config_size;
    unsigned char config[2048];
};

/* Locate exactly one bounded, standalone hvc1 thumbnail of the primary image.
 * No thumbnail is -ENOENT. Never read or decode the primary image. */
int ml_heif_find_preview(int fd, struct ml_heif_preview *preview);
/* Build a decoder packet from the matched hvcC and item extent. Caller frees it. */
int ml_heif_preview_annexb(int fd, const struct ml_heif_preview *preview,
                          unsigned char **packet, size_t *size);

#endif
