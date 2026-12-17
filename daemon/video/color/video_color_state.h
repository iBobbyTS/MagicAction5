#ifndef MAGIC_VIDEO_COLOR_STATE_H
#define MAGIC_VIDEO_COLOR_STATE_H

#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <time.h>

#define ML_LOG_RUNTIME "/run/magicaction5-video-log/"
#define ML_LOG_APPLIED ML_LOG_RUNTIME "main-isp"

/* Two independent confirmations from the main (never preview) ISP. The
 * profile occupies the low byte; a process restart discards this tmpfs file. */
static inline uint64_t ml_color_clock_ms(void)
{
    struct timespec t;
#ifdef CLOCK_BOOTTIME
    if (clock_gettime(CLOCK_BOOTTIME, &t))
#else
    if (clock_gettime(CLOCK_MONOTONIC, &t))
#endif
        return 0;
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static inline int ml_profile_confirmed(const uint64_t applied[2], unsigned profile, uint64_t now)
{
    for (unsigned i = 0; i < 2; ++i) {
        if (!profile || !applied[i] || (applied[i] & 255) != profile || now - (applied[i] >> 8) > 1000)
            return 0;
    }
    return 1;
}

#define ML_CLOG2_READY ML_LOG_RUNTIME "clog2-ready"
#define ML_PREVIEW_READY ML_LOG_RUNTIME "preview-ready"
#define ML_PREVIEW_COMMON ML_LOG_RUNTIME "preview-clog2-input"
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

/* Only the viewfinder can share an input. The display choice may differ
 * between screens while switching; neither screen may be off or stock. */
static inline int ml_preview_tuning(int color, int rear, int front, int common)
{
    if (!color || !rear || !front)
        return 0;
    if (common && rear == ML_PREVIEW_FLAT && front == ML_PREVIEW_FLAT)
        color = ML_COLOR_CLOG2;
    return (color - 1) * 2 + rear;
}

/* video_color.py atomically writes [profile, stock color, stock format]. */
static inline int ml_active_video_color(void)
{
    static const char dlog_prefix[] = "[\"dlog\",";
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
    if (!memcmp(prefix, dlog_prefix, sizeof(dlog_prefix) - 1))
        return ML_COLOR_DLOG;
    return ML_COLOR_STOCK;
}

#endif
