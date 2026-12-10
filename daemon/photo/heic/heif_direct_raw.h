#ifndef ML_HEIF_DIRECT_RAW_H
#define ML_HEIF_DIRECT_RAW_H

#include "heif_direct_layout.h"

#define ML_HEIF_LARGE_DIRECT_RAW_MEMORY 1045000

int ml_heif_direct_raw_open(const struct ml_heif_direct_layout *layout);
int ml_heif_direct_raw_write(int fd, const unsigned char *pixels, size_t size,
                            const struct ml_heif_direct_layout *layout, uint64_t stamp);

#endif
