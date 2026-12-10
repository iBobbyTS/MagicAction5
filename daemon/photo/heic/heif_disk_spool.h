#ifndef ML_HEIF_DISK_SPOOL_H
#define ML_HEIF_DISK_SPOOL_H

#include <stddef.h>

int ml_heif_disk_spool_init(void);
const char *ml_heif_disk_spool_write(int fd, const unsigned char *pixels,
    size_t width, size_t height, size_t stride, size_t chroma_offset,
    int (*memory_ready)(void));

#endif
