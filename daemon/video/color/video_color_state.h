#ifndef MAGIC_VIDEO_COLOR_STATE_H
#define MAGIC_VIDEO_COLOR_STATE_H

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#define ML_LOG_RUNTIME "/run/magicaction5-dlog/"
#define ML_CLOG2_READY ML_LOG_RUNTIME "clog2-ready"
#define ML_PREVIEW_READY ML_LOG_RUNTIME "preview-ready"
#define ML_PREVIEW_REAR ML_LOG_RUNTIME "preview-rear"
#define ML_PREVIEW_FRONT ML_LOG_RUNTIME "preview-front"

enum {
    ML_COLOR_STOCK,
    ML_COLOR_DLOG,
    ML_COLOR_CLOG2,
};

enum {
    ML_PREVIEW_STOCK,
    ML_PREVIEW_FLAT,
    ML_PREVIEW_SDR,
};

/* video_color.py replaces this file atomically. The legacy two-element array
   starts with the stock color to restore; the three-element array names C-Log2. */
static inline int ml_active_video_color(void)
{
    static const char clog2_prefix[] = "[\"clog2\",";
    char prefix[sizeof(clog2_prefix) - 1];
    int fd = open(ML_LOG_RUNTIME "armed", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return ML_COLOR_STOCK;
    ssize_t size = read(fd, prefix, sizeof(prefix));
    close(fd);
    if (size != (ssize_t)sizeof(prefix))
        return ML_COLOR_STOCK;
    if (!memcmp(prefix, clog2_prefix, sizeof(prefix)))
        return ML_COLOR_CLOG2;
    if (!memcmp(prefix, "[0,", 3) || !memcmp(prefix, "[60,", 4) ||
        !memcmp(prefix, "[61,", 4) || !memcmp(prefix, "[63,", 4))
        return ML_COLOR_DLOG;
    return ML_COLOR_STOCK;
}

#endif
